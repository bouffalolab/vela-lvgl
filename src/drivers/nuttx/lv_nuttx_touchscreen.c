/**
 * @file lv_nuttx_touchscreen.c
 *
 */

/*********************
 *      INCLUDES
 *********************/

#include "../../lvgl_public.h"

#if LV_USE_NUTTX

#if LV_USE_NUTTX_TOUCHSCREEN

#include <sys/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include "../../lvgl_private.h"

#ifdef __NuttX__
    #include <debug.h>
    #include <nuttx/input/touchscreen.h>
#else
    #include "mock/nuttx_input_touchscreen.h"
#endif

/*********************
 *      DEFINES
 *********************/

/**********************
 *      TYPEDEFS
 **********************/

typedef struct {
    /* fd should be defined at the beginning */
    int fd;
    struct touch_sample_s last_sample;
    bool has_last_sample;
    lv_indev_state_t last_state;
    lv_indev_t * indev_drv;
    /* Samples are max_points points, sample_size bytes long */
    uint8_t max_points;
    size_t sample_size;
    struct touch_sample_s * sample_buf;
#if LV_USE_GESTURE_RECOGNITION
    struct touch_sample_s * multi_sample;
    lv_indev_touch_data_t * touches;   /* Points of a sample, then lost ones */
    lv_indev_touch_data_t * pressed;   /* Contacts pressed in the last sample */
    uint8_t pressed_cnt;
    lv_point_t last_point;
    lv_obj_t * gesture_target;         /* Gets the gestures of two fingers */
    bool multi_active;
#endif
} lv_nuttx_touchscreen_t;

/**********************
 *  STATIC PROTOTYPES
 **********************/
static void indev_set_cursor(lv_indev_t * indev, int32_t size);
static void touchscreen_read(lv_indev_t * drv, lv_indev_data_t * data);
static void touchscreen_delete_cb(lv_event_t * e);
static lv_indev_t * touchscreen_init(int fd);
#if LV_USE_GESTURE_RECOGNITION
    static bool touchscreen_multi_init(lv_nuttx_touchscreen_t * touchscreen);
    static void touchscreen_read_multi(lv_indev_t * drv, lv_indev_data_t * data);
#endif

/**********************
 *  STATIC VARIABLES
 **********************/

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

lv_indev_t * lv_nuttx_touchscreen_create(const char * dev_path)
{
    lv_indev_t * indev;
    int fd;

    LV_CHECK_ARG(dev_path != NULL, return NULL);
    LV_LOG_USER("touchscreen %s opening", dev_path);
    fd = open(dev_path, O_RDONLY | O_NONBLOCK);
    if(fd < 0) {
        perror("Error: cannot open touchscreen device");
        return NULL;
    }

    LV_LOG_USER("touchscreen %s open success", dev_path);

    indev = touchscreen_init(fd);

    if(indev == NULL) {
        close(fd);
    }

    indev_set_cursor(indev, LV_NUTTX_TOUCHSCREEN_CURSOR_SIZE);

    return indev;
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

static void indev_set_cursor(lv_indev_t * indev, int32_t size)
{
    lv_obj_t * cursor_obj = lv_indev_get_cursor(indev);
    if(size <= 0) {
        if(cursor_obj) {
            lv_obj_delete(cursor_obj);
            lv_indev_set_cursor(indev, NULL);
        }
    }
    else {
        if(cursor_obj == NULL) {
            cursor_obj = lv_obj_create(lv_layer_sys());
            lv_obj_remove_style_all(cursor_obj);
            lv_obj_set_style_radius(cursor_obj, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(cursor_obj, LV_OPA_50, 0);
            lv_obj_set_style_bg_color(cursor_obj, lv_color_black(), 0);
            lv_obj_set_style_border_width(cursor_obj, 2, 0);
            lv_obj_set_style_border_color(cursor_obj, lv_palette_main(LV_PALETTE_GREY), 0);
        }
        lv_obj_set_size(cursor_obj, size, size);
        lv_obj_set_style_translate_x(cursor_obj, -size / 2, 0);
        lv_obj_set_style_translate_y(cursor_obj, -size / 2, 0);
        lv_indev_set_cursor(indev, cursor_obj);
    }
}

static void conv_touch_sample(lv_indev_t * drv,
                              lv_indev_data_t * data,
                              struct touch_sample_s * sample)
{
    lv_nuttx_touchscreen_t * touchscreen = drv->driver_data;
    uint8_t touch_flags = sample->point[0].flags;

    if(touch_flags & (TOUCH_DOWN | TOUCH_MOVE)) {
        lv_display_t * disp = lv_indev_get_display(drv);
        int32_t hor_max = lv_display_get_horizontal_resolution(disp) - 1;
        int32_t ver_max = lv_display_get_vertical_resolution(disp) - 1;

        data->point.x = LV_CLAMP(0, sample->point[0].x, hor_max);
        data->point.y = LV_CLAMP(0, sample->point[0].y, ver_max);
        touchscreen->last_state = LV_INDEV_STATE_PRESSED;
    }
    else if(touch_flags & TOUCH_UP) {
        touchscreen->last_state = LV_INDEV_STATE_RELEASED;
    }
}

static bool touchscreen_read_sample(lv_nuttx_touchscreen_t * touchscreen,
                                    struct touch_sample_s * sample)
{
    /* Read one whole sample even though only its first point is used: the
     * NuttX upper half returns as many bytes as asked for, so a shorter read
     * would split the samples of a multi-point device. Such a device must
     * write every sample with TSIOC_GETMAXPOINTS points; a shorter sample
     * is dropped.
     */
    int nbytes = read(touchscreen->fd, touchscreen->sample_buf, touchscreen->sample_size);

    if(nbytes != (int)touchscreen->sample_size) {
        return false;
    }

    lv_memcpy(sample, touchscreen->sample_buf, sizeof(struct touch_sample_s));
    return true;
}

static void touchscreen_read(lv_indev_t * drv, lv_indev_data_t * data)
{
    lv_nuttx_touchscreen_t * touchscreen = drv->driver_data;
    struct touch_sample_s sample;

    /*
     * Note: Since it is necessary to avoid multi-processing click events
     * caused by redundant continue_reading, a two-unit sample sliding window
     * algorithm is used here. continue_reading is only activated when there
     * are two points in the window.
     */

    /* If has last sample, use it first */
    if(touchscreen->has_last_sample) {
        conv_touch_sample(drv, data, &touchscreen->last_sample);
    }
    else {
        /* Read first sample */
        if(!touchscreen_read_sample(touchscreen, &sample)) {
            /* No sample available, return last state */
            data->state = touchscreen->last_state;
            return;
        }

        conv_touch_sample(drv, data, &sample);
    }

    /* Try to read next sample */
    if(touchscreen_read_sample(touchscreen, &sample)) {
        /* Save last sample and let lvgl continue reading */
        touchscreen->last_sample = sample;
        touchscreen->has_last_sample = true;
        data->continue_reading = true;
    }
    else {
        /* No more sample available, clear last sample flag */
        touchscreen->has_last_sample = false;
    }

    data->state = touchscreen->last_state;
}

#if LV_USE_GESTURE_RECOGNITION

static bool touchscreen_read_multi_sample(lv_nuttx_touchscreen_t * touchscreen,
                                          struct touch_sample_s * sample)
{
    ssize_t nbytes = read(touchscreen->fd, sample, touchscreen->sample_size);

    if(nbytes <= 0) {
        return false;
    }

    /* The NuttX upper half reads whatever length is asked for, so a device
     * whose samples are shorter than its maximum would split them across
     * reads. Drop anything that is not exactly one sample.
     */

    if(sample->npoints < 1 || sample->npoints > touchscreen->max_points ||
       (size_t)nbytes != SIZEOF_TOUCH_SAMPLE_S(sample->npoints)) {
        LV_LOG_WARN("dropped a touch read of %d bytes (%d points)",
                    (int)nbytes, (int)sample->npoints);
        return false;
    }

    return true;
}

static lv_obj_t * touchscreen_search_obj(lv_indev_t * drv, lv_point_t * point)
{
    lv_display_t * disp = lv_indev_get_display(drv);
    lv_obj_t * obj = lv_indev_search_obj(lv_display_get_layer_top(disp), point);

    return obj ? obj : lv_indev_search_obj(lv_display_get_screen_active(disp), point);
}

static void touchscreen_target_delete_cb(lv_event_t * e)
{
    lv_nuttx_touchscreen_t * touchscreen = lv_event_get_user_data(e);

    touchscreen->gesture_target = NULL;
}

/* Follow the deletion of the widget that gets the gestures */
static void touchscreen_set_gesture_target(lv_nuttx_touchscreen_t * touchscreen, lv_obj_t * obj)
{
    if(touchscreen->gesture_target != NULL) {
        lv_obj_remove_event_cb_with_user_data(touchscreen->gesture_target, touchscreen_target_delete_cb, touchscreen);
    }

    touchscreen->gesture_target = obj;
    if(obj != NULL) {
        lv_obj_add_event_cb(obj, touchscreen_target_delete_cb, LV_EVENT_DELETE, touchscreen);
    }
}

/* Let the widget pressed by the pointer go as when the finger slides off it:
 * PRESS_LOST ends a drag (e.g. a slider), and nothing is released or clicked.
 */
static void touchscreen_cancel_press(lv_indev_t * drv)
{
    if(drv->pointer.act_obj != NULL) {
        lv_obj_send_event(drv->pointer.act_obj, LV_EVENT_PRESS_LOST, drv);
    }

    lv_indev_reset(drv, NULL);
}

/* Return false if the sample must be converted again on the next read */
static bool conv_multi_touch_sample(lv_indev_t * drv,
                                    lv_indev_data_t * data,
                                    const struct touch_sample_s * sample)
{
    lv_nuttx_touchscreen_t * touchscreen = drv->driver_data;
    lv_display_t * disp = lv_indev_get_display(drv);
    int32_t hor_max = lv_display_get_horizontal_resolution(disp) - 1;
    int32_t ver_max = lv_display_get_vertical_resolution(disp) - 1;
    lv_indev_touch_data_t * first_down = NULL;
    uint16_t touch_cnt = 0;
    uint16_t down_cnt = 0;
    bool new_group;
    int32_t i;
    int32_t j;

    for(i = 0; i < sample->npoints; i++) {
        const struct touch_point_s * point = &sample->point[i];
        lv_indev_touch_data_t * touch;

        if((point->flags & (TOUCH_ID_VALID | TOUCH_POS_VALID)) != (TOUCH_ID_VALID | TOUCH_POS_VALID) ||
           (point->flags & (TOUCH_DOWN | TOUCH_MOVE | TOUCH_UP)) == 0) {
            continue;
        }

        touch = &touchscreen->touches[touch_cnt++];
        touch->id = point->id;
        touch->point.x = LV_CLAMP(0, point->x, hor_max);
        touch->point.y = LV_CLAMP(0, point->y, ver_max);
        touch->timestamp = lv_tick_get();
        touch->state = (point->flags & TOUCH_UP) ? LV_INDEV_STATE_RELEASED : LV_INDEV_STATE_PRESSED;
        if(touch->state == LV_INDEV_STATE_PRESSED && down_cnt++ == 0) {
            first_down = touch;
        }
    }

    if(touch_cnt == 0) {
        return true;
    }

    /* The device lists every current contact in each sample (devices that
     * report only the changed contacts are not supported here), so a contact
     * pressed in the last sample and missing here lost its TOUCH_UP with a
     * sample that the device buffer dropped while it was not read. Release
     * it, or it would keep a slot in the recognizers.
     *
     * If no contact pressed here was pressed in the last sample, all the
     * fingers were lifted and new ones put down, in this sample or in the
     * dropped ones. Then only release the old fingers on this read, so that
     * their gesture ends on its widget, and convert this sample again on the
     * next read. A widget pressed by an old finger whose UP is not here is
     * let go without a click; a read UP releases it as usual.
     */

    new_group = down_cnt > 0 && touchscreen->pressed_cnt > 0;
    for(i = 0; i < touch_cnt && new_group; i++) {
        for(j = 0; j < touchscreen->pressed_cnt; j++) {
            if(touchscreen->touches[i].state == LV_INDEV_STATE_PRESSED &&
               touchscreen->touches[i].id == touchscreen->pressed[j].id) {
                new_group = false;
            }
        }
    }

    if(new_group) {
        for(i = 0; i < touchscreen->pressed_cnt; i++) {
            for(j = 0; j < touch_cnt && touchscreen->touches[j].id != touchscreen->pressed[i].id; j++);
            if(j == touch_cnt) {
                touchscreen_cancel_press(drv);
                break;
            }
        }

        touch_cnt = 0;
        down_cnt = 0;
    }

    for(i = 0; i < touchscreen->pressed_cnt; i++) {
        for(j = 0; j < touch_cnt && touchscreen->touches[j].id != touchscreen->pressed[i].id; j++);
        if(j == touch_cnt) {
            touchscreen->touches[touch_cnt] = touchscreen->pressed[i];
            touchscreen->touches[touch_cnt].state = LV_INDEV_STATE_RELEASED;
            touchscreen->touches[touch_cnt].timestamp = lv_tick_get();
            touch_cnt++;
        }
    }

    touchscreen->pressed_cnt = 0;
    for(i = 0; i < touch_cnt; i++) {
        if(touchscreen->touches[i].state == LV_INDEV_STATE_PRESSED) {
            touchscreen->pressed[touchscreen->pressed_cnt++] = touchscreen->touches[i];
        }
    }

    /* One finger moves the pointer as on a single-point device. From the
     * second finger until all fingers are lifted, the fingers only make
     * gestures: LVGL sees no press, the widget pressed by the first finger
     * is let go without a click, and the gestures go to that widget. It is
     * chosen before it gets PRESS_LOST: if it is deleted then, the gestures
     * go nowhere.
     */

    if(!touchscreen->multi_active) {
        touchscreen_set_gesture_target(touchscreen, NULL);
    }

    if(down_cnt >= 2 && !touchscreen->multi_active) {
        touchscreen->multi_active = true;
        touchscreen_set_gesture_target(touchscreen, drv->pointer.act_obj != NULL ? drv->pointer.act_obj :
                                       touchscreen_search_obj(drv, &first_down->point));
        touchscreen_cancel_press(drv);
    }
    else if(down_cnt == 1 && !touchscreen->multi_active) {
        touchscreen->last_point = first_down->point;
    }

    lv_indev_gesture_recognizers_update(drv, touchscreen->touches, touch_cnt);
    lv_indev_gesture_recognizers_set_data(drv, data);

    if(touchscreen->multi_active) {
        touchscreen->last_state = LV_INDEV_STATE_RELEASED;
        if(down_cnt == 0) {
            touchscreen->multi_active = false;
        }
    }
    else {
        touchscreen->last_state = down_cnt > 0 ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    }

    return !new_group;
}

static void touchscreen_gesture_cb(lv_event_t * e)
{
    lv_nuttx_touchscreen_t * touchscreen = lv_event_get_user_data(e);

    if(touchscreen->gesture_target != NULL) {
        lv_obj_send_event(touchscreen->gesture_target, LV_EVENT_GESTURE, lv_event_get_param(e));
    }
}

static void touchscreen_read_multi(lv_indev_t * drv, lv_indev_data_t * data)
{
    lv_nuttx_touchscreen_t * touchscreen = drv->driver_data;
    struct touch_sample_s * sample = touchscreen->multi_sample;

    /* As in touchscreen_read(), LVGL reads again only when the next sample
     * is already read; a sample that is not converted yet is kept too.
     *
     * In event mode LVGL ignores continue_reading and reads only when the
     * device becomes readable, so a sample read ahead would wait for the next
     * touch. Do not read ahead then: the device stays readable while samples
     * are left, which makes LVGL read again.
     */

    if(touchscreen->has_last_sample || touchscreen_read_multi_sample(touchscreen, sample)) {
        touchscreen->has_last_sample = !conv_multi_touch_sample(drv, data, sample) ||
                                       (lv_indev_get_mode(drv) != LV_INDEV_MODE_EVENT &&
                                        touchscreen_read_multi_sample(touchscreen, sample));
        data->continue_reading = touchscreen->has_last_sample;
    }

    data->point = touchscreen->last_point;
    data->state = touchscreen->last_state;
}

static bool touchscreen_multi_init(lv_nuttx_touchscreen_t * touchscreen)
{
    if(touchscreen->max_points <= 1) {
        return false;
    }

    touchscreen->multi_sample = lv_malloc_zeroed(touchscreen->sample_size);
    touchscreen->touches = lv_malloc_zeroed(2 * touchscreen->max_points * sizeof(lv_indev_touch_data_t));
    touchscreen->pressed = lv_malloc_zeroed(touchscreen->max_points * sizeof(lv_indev_touch_data_t));
    if(touchscreen->multi_sample == NULL || touchscreen->touches == NULL || touchscreen->pressed == NULL) {
        LV_LOG_ERROR("multi-touch buffers malloc failed");
        return false;
    }

    return true;
}

static void touchscreen_multi_free(lv_nuttx_touchscreen_t * touchscreen)
{
    touchscreen_set_gesture_target(touchscreen, NULL);
    lv_free(touchscreen->multi_sample);
    lv_free(touchscreen->touches);
    lv_free(touchscreen->pressed);
    touchscreen->multi_sample = NULL;
    touchscreen->touches = NULL;
    touchscreen->pressed = NULL;
}

#endif /*LV_USE_GESTURE_RECOGNITION*/

static void touchscreen_delete_cb(lv_event_t * e)
{
    lv_indev_t * indev = (lv_indev_t *) lv_event_get_user_data(e);
    lv_nuttx_touchscreen_t * touchscreen = lv_indev_get_driver_data(indev);
    if(touchscreen) {
        lv_indev_set_driver_data(indev, NULL);
        lv_indev_set_read_cb(indev, NULL);
        indev_set_cursor(indev, -1);
        if(touchscreen->fd >= 0) {
            close(touchscreen->fd);
            touchscreen->fd = -1;
        }
        lv_free(touchscreen->sample_buf);
#if LV_USE_GESTURE_RECOGNITION
        touchscreen_multi_free(touchscreen);
#endif
        lv_free(touchscreen);
        LV_LOG_USER("done");
    }
}

static lv_indev_t * touchscreen_init(int fd)
{
    lv_nuttx_touchscreen_t * touchscreen;
    lv_indev_t * indev = NULL;

    touchscreen = lv_malloc_zeroed(sizeof(lv_nuttx_touchscreen_t));
    if(touchscreen == NULL) {
        LV_LOG_ERROR("touchscreen_s malloc failed");
        return NULL;
    }

    touchscreen->fd = fd;

    /* The device writes samples of its maximum number of points */
    if(ioctl(fd, TSIOC_GETMAXPOINTS, (unsigned long)((uintptr_t)&touchscreen->max_points)) < 0 ||
       touchscreen->max_points == 0) {
        touchscreen->max_points = 1;
    }

    touchscreen->sample_size = SIZEOF_TOUCH_SAMPLE_S(touchscreen->max_points);
    touchscreen->sample_buf = lv_malloc(touchscreen->sample_size);
    if(touchscreen->sample_buf == NULL) {
        LV_LOG_ERROR("touchscreen sample malloc failed");
        lv_free(touchscreen);
        return NULL;
    }

    LV_LOG_USER("touchscreen reports up to %d points", (int)touchscreen->max_points);

    touchscreen->last_state = LV_INDEV_STATE_RELEASED;
    touchscreen->indev_drv = indev = lv_indev_create();

    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, touchscreen_read);
#if LV_USE_GESTURE_RECOGNITION
    if(touchscreen_multi_init(touchscreen)) {
        lv_indev_set_read_cb(indev, touchscreen_read_multi);
        lv_indev_add_event_cb(indev, touchscreen_gesture_cb, LV_EVENT_GESTURE, touchscreen);
    }
    else {
        touchscreen_multi_free(touchscreen);
    }
#endif
    lv_indev_set_driver_data(indev, touchscreen);
    lv_indev_add_event_cb(indev, touchscreen_delete_cb, LV_EVENT_DELETE, indev);
    return indev;
}

#endif /*LV_USE_NUTTX_TOUCHSCREEN*/

#endif /* LV_USE_NUTTX*/
