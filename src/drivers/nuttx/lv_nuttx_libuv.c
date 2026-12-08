/**
 * @file lv_nuttx_libuv.c
 */

/*********************
 *      INCLUDES
 *********************/
#include "../../lvgl_public.h"

#if LV_USE_NUTTX
#include "../../lvgl_private.h"

#include <stddef.h>
#include <stdlib.h>

#if LV_USE_NUTTX_LIBUV
#include <uv.h>

/*********************
 *      DEFINES
 *********************/

/* Input devices polled in event mode: touchscreen, uinput touchscreen, mouse */
#define LV_NUTTX_UV_INPUT_NUM 3

/**********************
 *      TYPEDEFS
 **********************/

typedef struct {
    int fd;
    bool polling;
    lv_display_t * disp;
    uv_poll_t fb_poll;
    uv_poll_t vsync_poll;
    int32_t vsync_req_count;
    lv_timer_t * vsync_timer;
} lv_nuttx_uv_fb_ctx_t;

typedef struct {
    int fd;
    uv_poll_t input_poll;
    lv_indev_t * indev;
    const char * name;
} lv_nuttx_uv_input_ctx_t;

#if LV_USE_REMOTE_CTRL
typedef struct {
    uv_pipe_t server_pipe;
    lv_remote_ctrl_ctx_t * remote_ctrl_ctx;
} lv_nuttx_uv_control_ctx_t;
#endif

typedef struct {
    uv_timer_t uv_timer;
    lv_nuttx_uv_fb_ctx_t fb_ctx;
    lv_nuttx_uv_input_ctx_t input_ctx[LV_NUTTX_UV_INPUT_NUM];
#if LV_USE_REMOTE_CTRL
    lv_nuttx_uv_control_ctx_t control_ctx;
#endif
    int32_t ref_count;
} lv_nuttx_uv_ctx_t;

/**********************
 *  STATIC PROTOTYPES
 **********************/

static void lv_nuttx_uv_timer_cb(uv_timer_t * handle);
static int  lv_nuttx_uv_timer_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx);
static void lv_nuttx_uv_timer_deinit(lv_nuttx_uv_ctx_t * uv_ctx);

static void lv_nuttx_uv_do_vsync(void);
static void lv_nuttx_uv_vsync_timer_cb(lv_timer_t * t);
static void lv_nuttx_uv_vsync_poll_cb(uv_poll_t * handle, int status, int events);
static void lv_nuttx_uv_disp_poll_cb(uv_poll_t * handle, int status, int events);
static void lv_nuttx_uv_disp_refr_req_cb(lv_event_t * e);
static int  lv_nuttx_uv_fb_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx);
static void lv_nuttx_uv_fb_deinit(lv_nuttx_uv_ctx_t * uv_ctx);

static void lv_nuttx_uv_input_poll_cb(uv_poll_t * handle, int status, int events);
static int lv_nuttx_uv_input_start(uv_loop_t * loop, lv_nuttx_uv_ctx_t * uv_ctx, lv_nuttx_uv_input_ctx_t * input_ctx,
                                   lv_indev_t * indev, const char * name);
static int lv_nuttx_uv_input_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx);
static void lv_nuttx_uv_input_deinit(lv_nuttx_uv_ctx_t * uv_ctx);

static int lv_nuttx_uv_control_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx);
static void lv_nuttx_uv_control_deinit(lv_nuttx_uv_ctx_t * uv_ctx);

/**********************
 *  STATIC VARIABLES
 **********************/

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

void * lv_nuttx_uv_init(lv_nuttx_uv_t * uv_info)
{
    LV_CHECK_ARG(uv_info != NULL, return NULL);
    lv_nuttx_uv_ctx_t * uv_ctx;
    int ret;

    uv_ctx = lv_malloc_zeroed(sizeof(lv_nuttx_uv_ctx_t));
    LV_ASSERT_MALLOC(uv_ctx);
    if(uv_ctx == NULL) return NULL;

    if((ret = lv_nuttx_uv_timer_init(uv_info, uv_ctx)) < 0) {
        LV_LOG_ERROR("lv_nuttx_uv_timer_init fail : %d", ret);
        goto err_out;
    }

    if((ret = lv_nuttx_uv_fb_init(uv_info, uv_ctx)) < 0) {
        LV_LOG_ERROR("lv_nuttx_uv_fb_init fail : %d", ret);
        goto err_out;
    }

    if((ret = lv_nuttx_uv_input_init(uv_info, uv_ctx)) < 0) {
        LV_LOG_ERROR("lv_nuttx_uv_input_init fail : %d", ret);
        goto err_out;
    }

    if((ret = lv_nuttx_uv_control_init(uv_info, uv_ctx)) < 0) {
        LV_LOG_ERROR("lv_nuttx_uv_control_init fail : %d", ret);
        goto err_out;
    }

    return uv_ctx;

err_out:
    lv_free(uv_ctx);
    return NULL;
}

void lv_nuttx_uv_deinit(void ** data)
{
    if(data == NULL) return;
    lv_nuttx_uv_ctx_t * uv_ctx = *data;

    if(uv_ctx == NULL) return;
    lv_nuttx_uv_control_deinit(uv_ctx);
    lv_nuttx_uv_input_deinit(uv_ctx);
    lv_nuttx_uv_fb_deinit(uv_ctx);
    lv_nuttx_uv_timer_deinit(uv_ctx);
    *data = NULL;
    LV_LOG_USER("Done");
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

static void lv_nuttx_uv_timer_cb(uv_timer_t * handle)
{
    uint32_t sleep_ms;

    sleep_ms = lv_timer_handler();

    if(sleep_ms == LV_NO_TIMER_READY) {
        uv_timer_stop(handle);
        return;
    }

    /* Prevent busy loops. */

    if(sleep_ms == 0) {
        sleep_ms = 1;
    }

    LV_LOG_TRACE("sleep_ms = %" LV_PRIu32, sleep_ms);
    uv_timer_start(handle, lv_nuttx_uv_timer_cb, sleep_ms, 0);
}

static void lv_nuttx_uv_timer_resume(void * data)
{
    uv_timer_t * timer = (uv_timer_t *)data;
    if(timer)
        uv_timer_start(timer, lv_nuttx_uv_timer_cb, 0, 0);
}

static int lv_nuttx_uv_timer_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx)
{
    uv_loop_t * loop = uv_info->loop;

    LV_ASSERT(uv_ctx != NULL);
    LV_ASSERT(loop != NULL);

    uv_ctx->uv_timer.data = uv_ctx;
    uv_timer_init(loop, &uv_ctx->uv_timer);
    uv_ctx->ref_count++;
    uv_timer_start(&uv_ctx->uv_timer, lv_nuttx_uv_timer_cb, 1, 1);

    lv_timer_handler_set_resume_cb(lv_nuttx_uv_timer_resume, &uv_ctx->uv_timer);
    return 0;
}

static void lv_nuttx_uv_deinit_cb(uv_handle_t * handle)
{
    lv_nuttx_uv_ctx_t * uv_ctx = handle->data;
    if(--uv_ctx->ref_count <= 0) {
        LV_LOG_USER("Done");
        lv_free(uv_ctx);
    }
}

static void lv_nuttx_uv_timer_deinit(lv_nuttx_uv_ctx_t * uv_ctx)
{
    lv_timer_handler_set_resume_cb(NULL, NULL);
    uv_close((uv_handle_t *)&uv_ctx->uv_timer, lv_nuttx_uv_deinit_cb);
    LV_LOG_USER("Done");
}

static void lv_nuttx_uv_do_vsync(void)
{
    lv_display_t * d;
    d = lv_display_get_next(NULL);
    while(d) {
        lv_display_send_vsync_event(d, NULL);
        d = lv_display_get_next(d);
    }
}

/* Backup for a vsync that does not come in time. */
static void lv_nuttx_uv_vsync_timer_cb(lv_timer_t * t)
{
    LV_UNUSED(t);
    lv_nuttx_uv_do_vsync();
}

static void lv_nuttx_uv_vsync_poll_cb(uv_poll_t * handle, int status, int events)
{
    lv_nuttx_uv_fb_ctx_t * fb_ctx = &((lv_nuttx_uv_ctx_t *)(handle->data))->fb_ctx;

    LV_UNUSED(status);
    LV_UNUSED(events);

    /* Start the backup period over, or the timer sends a second event in the
     * same period as this one. */
    lv_timer_reset(fb_ctx->vsync_timer);
    lv_nuttx_uv_do_vsync();
}

static void lv_nuttx_uv_disp_poll_cb(uv_poll_t * handle, int status, int events)
{
    lv_nuttx_uv_fb_ctx_t * fb_ctx = &((lv_nuttx_uv_ctx_t *)(handle->data))->fb_ctx;

    LV_UNUSED(status);
    LV_UNUSED(events);
    uv_poll_stop(handle);

    /* Clear the flag first: a refresh request made while refreshing (e.g.
     * by a REFR_READY handler) must start a new poll, not be dropped. */
    fb_ctx->polling = false;
    lv_display_refr_timer(NULL);

    /* Requests made before the areas were drawn (layout update) need no
     * other refresh. */
    if(fb_ctx->polling && fb_ctx->disp->inv_p == 0) {
        uv_poll_stop(handle);
        fb_ctx->polling = false;
    }
}

static void lv_nuttx_uv_disp_refr_req_cb(lv_event_t * e)
{
    lv_nuttx_uv_fb_ctx_t * fb_ctx = lv_event_get_user_data(e);

    if(fb_ctx->polling) {
        return;
    }
    fb_ctx->polling = true;
    uv_poll_start(&fb_ctx->fb_poll, UV_WRITABLE, lv_nuttx_uv_disp_poll_cb);
}

static void lv_nuttx_uv_disp_vsync_request_cb(lv_event_t * e)
{
    lv_nuttx_uv_fb_ctx_t * fb_ctx = lv_event_get_user_data(e);
    void * param = lv_event_get_param(e);

    if(param) {
        if(fb_ctx->vsync_req_count == 0) {
            LV_LOG_INFO("enabled");
            uv_poll_start(&fb_ctx->vsync_poll, UV_PRIORITIZED, lv_nuttx_uv_vsync_poll_cb);

            /* The first backup event comes one period from now, not at once. */
            lv_timer_reset(fb_ctx->vsync_timer);
            lv_timer_resume(fb_ctx->vsync_timer);
        }
        fb_ctx->vsync_req_count++;
    }
    else {
        fb_ctx->vsync_req_count--;
        if(fb_ctx->vsync_req_count == 0) {
            LV_LOG_INFO("disabled");
            uv_poll_stop(&fb_ctx->vsync_poll);
            lv_timer_pause(fb_ctx->vsync_timer);
        }
    }
}

static int lv_nuttx_uv_fb_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx)
{
    uv_loop_t * loop = uv_info->loop;
    lv_display_t * disp = uv_info->disp;

    LV_ASSERT(uv_ctx != NULL);
    LV_ASSERT(disp != NULL);
    LV_ASSERT(loop != NULL);

    lv_nuttx_uv_fb_ctx_t * fb_ctx = &uv_ctx->fb_ctx;
    fb_ctx->disp = disp;
    fb_ctx->fd = *(int *)lv_display_get_driver_data(disp);

    if(fb_ctx->fd <= 0) {
        LV_LOG_USER("skip uv fb init.");
        return 0;
    }

    if(!lv_display_get_refr_timer(disp)) {
        LV_LOG_ERROR("disp refr_timer is NULL");
        return -EINVAL;
    }

    fb_ctx->vsync_timer = lv_timer_create(lv_nuttx_uv_vsync_timer_cb, LV_NUTTX_VSYNC_TIMER_PERIOD, NULL);
    if(fb_ctx->vsync_timer == NULL) {
        LV_LOG_ERROR("vsync timer create fail");
        return -ENOMEM;
    }
    lv_timer_pause(fb_ctx->vsync_timer);

    /* Remove default refr timer. */
    lv_display_delete_refr_timer(disp);

    fb_ctx->fb_poll.data = uv_ctx;
    uv_poll_init(loop, &fb_ctx->fb_poll, fb_ctx->fd);
    uv_ctx->ref_count++;
    uv_poll_start(&fb_ctx->fb_poll, UV_WRITABLE, lv_nuttx_uv_disp_poll_cb);

    fb_ctx->vsync_poll.data = uv_ctx;
    uv_poll_init(loop, &fb_ctx->vsync_poll, fb_ctx->fd);
    uv_ctx->ref_count++;
    lv_display_add_event_cb(disp, lv_nuttx_uv_disp_vsync_request_cb, LV_EVENT_VSYNC_REQUEST, fb_ctx);

    LV_LOG_USER("lvgl fb loop start OK");

    /* Register for the invalidate area event */
    lv_display_add_event_cb(disp, lv_nuttx_uv_disp_refr_req_cb, LV_EVENT_REFR_REQUEST, fb_ctx);

    return 0;
}

static void lv_nuttx_uv_fb_deinit(lv_nuttx_uv_ctx_t * uv_ctx)
{
    /* should remove event */
    lv_nuttx_uv_fb_ctx_t * fb_ctx = &uv_ctx->fb_ctx;
    if(fb_ctx->fd > 0) {
        lv_timer_delete(fb_ctx->vsync_timer);
        fb_ctx->vsync_timer = NULL;
        uv_close((uv_handle_t *)&fb_ctx->fb_poll, lv_nuttx_uv_deinit_cb);
        uv_close((uv_handle_t *)&fb_ctx->vsync_poll, lv_nuttx_uv_deinit_cb);
    }
    LV_LOG_USER("Done");
}

static void lv_nuttx_uv_input_poll_cb(uv_poll_t * handle, int status, int events)
{
    /* The handle is the input_poll member of the context it belongs to. */
    char * base = (char *)handle - offsetof(lv_nuttx_uv_input_ctx_t, input_poll);
    lv_nuttx_uv_input_ctx_t * input_ctx = (lv_nuttx_uv_input_ctx_t *)base;

    if(status < 0) {
        LV_LOG_WARN("%s poll error: %s ", input_ctx->name, uv_strerror(status));
        return;
    }

    if(events & UV_READABLE) {
        lv_indev_read(input_ctx->indev);
    }
}

static int lv_nuttx_uv_input_start(uv_loop_t * loop, lv_nuttx_uv_ctx_t * uv_ctx, lv_nuttx_uv_input_ctx_t * input_ctx,
                                   lv_indev_t * indev, const char * name)
{
    if(indev == NULL) {
        LV_LOG_USER("skip uv %s init.", name);
        return 0;
    }

    LV_ASSERT(uv_ctx != NULL);
    LV_ASSERT(loop != NULL);

    if(lv_indev_get_mode(indev) == LV_INDEV_MODE_EVENT) {
        LV_LOG_ERROR("%s device has been running in event-driven mode", name);
        return -EINVAL;
    }

    input_ctx->fd = *(int *)lv_indev_get_driver_data(indev);
    if(input_ctx->fd <= 0) {
        LV_LOG_ERROR("can't get valid %s fd", name);
        return 0;
    }

    input_ctx->indev = indev;
    input_ctx->name = name;
    lv_indev_set_mode(indev, LV_INDEV_MODE_EVENT);

    input_ctx->input_poll.data = uv_ctx;
    uv_poll_init(loop, &input_ctx->input_poll, input_ctx->fd);
    uv_ctx->ref_count++;
    uv_poll_start(&input_ctx->input_poll, UV_READABLE, lv_nuttx_uv_input_poll_cb);

    LV_LOG_USER("lvgl %s loop start OK", name);

    return 0;
}

static int lv_nuttx_uv_input_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx)
{
    lv_indev_t * indevs[LV_NUTTX_UV_INPUT_NUM] = { uv_info->indev, uv_info->uindev, uv_info->mouse_indev };
    static const char * const names[LV_NUTTX_UV_INPUT_NUM] = { "input", "uinput", "mouse" };
    int ret;

    for(int i = 0; i < LV_NUTTX_UV_INPUT_NUM; i++) {
        ret = lv_nuttx_uv_input_start(uv_info->loop, uv_ctx, &uv_ctx->input_ctx[i], indevs[i], names[i]);
        if(ret < 0) {
            return ret;
        }
    }

    return 0;
}

static void lv_nuttx_uv_input_deinit(lv_nuttx_uv_ctx_t * uv_ctx)
{
    for(int i = 0; i < LV_NUTTX_UV_INPUT_NUM; i++) {
        lv_nuttx_uv_input_ctx_t * input_ctx = &uv_ctx->input_ctx[i];
        if(input_ctx->fd > 0) {
            uv_close((uv_handle_t *)&input_ctx->input_poll, lv_nuttx_uv_deinit_cb);
        }
    }
    LV_LOG_USER("Done");
}

#if LV_USE_REMOTE_CTRL

static void lv_nuttx_uv_control_client_deinit_cb(uv_handle_t * client)
{
    /* Release the uv ctx reference taken at accept, this may free the uv ctx */
    lv_nuttx_uv_deinit_cb(client);
    lv_free(client);
}

static void lv_nuttx_uv_control_client_alloc_cb(uv_handle_t * client, size_t size, uv_buf_t * buf)
{
    LV_UNUSED(client);

    buf->base = lv_malloc(size);
    buf->len = buf->base ? size : 0;
}

static void lv_nuttx_uv_control_client_read_cb(uv_stream_t * client, ssize_t nread, const uv_buf_t * buf)
{
    if(nread == sizeof(lv_remote_ctrl_args_t)) {
        lv_nuttx_uv_ctx_t * uv_ctx = uv_handle_get_data((uv_handle_t *)client);
        const lv_remote_ctrl_args_t * args = (const lv_remote_ctrl_args_t *)buf->base;

        /* The client may outlive lv_nuttx_uv_deinit(), drop its commands then */
        if(uv_ctx->control_ctx.remote_ctrl_ctx) {
            lv_remote_ctrl_execute(uv_ctx->control_ctx.remote_ctrl_ctx, args);
        }
    }
    else if(nread < 0) {
        if(nread != UV_EOF) {
            LV_LOG_ERROR("uv_read failed: %s", uv_strerror((int)nread));
        }
        uv_close((uv_handle_t *)client, lv_nuttx_uv_control_client_deinit_cb);
    }
    else if(nread > 0) {
        LV_LOG_WARN("unexpected data received: %zd", nread);
    }

    lv_free(buf->base);
}

static void lv_nuttx_uv_control_server_accept_cb(uv_stream_t * server, int status)
{
    lv_nuttx_uv_ctx_t * uv_ctx = uv_handle_get_data((uv_handle_t *)server);
    int ret;

    if(status < 0) {
        LV_LOG_ERROR("uv_listen failed: %s", uv_strerror(status));
        return;
    }

    uv_pipe_t * client = lv_malloc(sizeof(uv_pipe_t));
    LV_ASSERT_MALLOC(client);
    if(client == NULL) return;

    if((ret = uv_pipe_init(server->loop, client, 0)) < 0) {
        LV_LOG_ERROR("uv_pipe_init failed: %s", uv_strerror(ret));
        lv_free(client);
        return;
    }

    uv_handle_set_data((uv_handle_t *)client, uv_ctx);
    uv_ctx->ref_count++;

    if((ret = uv_accept(server, (uv_stream_t *)client)) < 0) {
        LV_LOG_ERROR("uv_accept failed: %s", uv_strerror(ret));
        uv_close((uv_handle_t *)client, lv_nuttx_uv_control_client_deinit_cb);
        return;
    }

    uv_read_start((uv_stream_t *)client, lv_nuttx_uv_control_client_alloc_cb, lv_nuttx_uv_control_client_read_cb);
}

static int lv_nuttx_uv_control_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx)
{
    lv_nuttx_uv_control_ctx_t * control_ctx = &uv_ctx->control_ctx;
    uv_pipe_t * server = &control_ctx->server_pipe;
    int ret;

    LV_ASSERT(uv_info->loop != NULL);

    /* The control pipe is optional, a failure here must not stop the UI. */
    control_ctx->remote_ctrl_ctx = lv_remote_ctrl_create();
    if(control_ctx->remote_ctrl_ctx == NULL) {
        LV_LOG_ERROR("lv_remote_ctrl_create failed");
        return 0;
    }

    if((ret = uv_pipe_init(uv_info->loop, server, 0)) < 0) {
        LV_LOG_ERROR("uv_pipe_init failed: %s", uv_strerror(ret));
        goto err_out;
    }

    uv_handle_set_data((uv_handle_t *)server, uv_ctx);
    uv_ctx->ref_count++;

    if((ret = uv_pipe_bind(server, LV_NUTTX_CONTROL_PIPE_NAME)) < 0) {
        LV_LOG_ERROR("uv_pipe_bind failed: %s", uv_strerror(ret));
        uv_close((uv_handle_t *)server, lv_nuttx_uv_deinit_cb);
        goto err_out;
    }

    if((ret = uv_listen((uv_stream_t *)server, 8, lv_nuttx_uv_control_server_accept_cb)) < 0) {
        LV_LOG_ERROR("uv_listen failed: %s", uv_strerror(ret));
        uv_close((uv_handle_t *)server, lv_nuttx_uv_deinit_cb);
        goto err_out;
    }

    LV_LOG_USER("lvgl control server start OK");
    return 0;

err_out:
    lv_remote_ctrl_destroy(control_ctx->remote_ctrl_ctx);
    control_ctx->remote_ctrl_ctx = NULL;
    return 0;
}

static void lv_nuttx_uv_control_deinit(lv_nuttx_uv_ctx_t * uv_ctx)
{
    lv_nuttx_uv_control_ctx_t * control_ctx = &uv_ctx->control_ctx;

    /* Not set when the init failed, the server pipe is already closed then. */
    if(control_ctx->remote_ctrl_ctx == NULL) return;

    lv_remote_ctrl_destroy(control_ctx->remote_ctrl_ctx);
    control_ctx->remote_ctrl_ctx = NULL;
    uv_close((uv_handle_t *)&control_ctx->server_pipe, lv_nuttx_uv_deinit_cb);
    LV_LOG_USER("Done");
}

#else

static int lv_nuttx_uv_control_init(lv_nuttx_uv_t * uv_info, lv_nuttx_uv_ctx_t * uv_ctx)
{
    LV_UNUSED(uv_info);
    LV_UNUSED(uv_ctx);
    return 0;
}

static void lv_nuttx_uv_control_deinit(lv_nuttx_uv_ctx_t * uv_ctx)
{
    LV_UNUSED(uv_ctx);
}

#endif /*LV_USE_REMOTE_CTRL*/

#endif /*LV_USE_NUTTX_LIBUV*/

#endif /*LV_USE_NUTTX*/
