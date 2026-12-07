/**
 * The redraw area overlay, which can be switched at run time
 */
#if LV_BUILD_TEST

#include "refr/lv_test_refr.h"

void setUp(void)
{
    refr_ctx_reset();
    refr_disp_create(64, 64, LV_COLOR_FORMAT_XRGB8888, LV_DISPLAY_RENDER_MODE_DIRECT, 1, 64);
    refr_screen_set_color(REFR_COLOR_BLACK);
    refr_frame();
}

void tearDown(void)
{
    lv_refr_enable_debug_mode(LV_USE_REFR_DEBUG);
    refr_disp_delete();
}

/* Count the pixels of the screen that are not black */
static uint32_t screen_painted_px_count(void)
{
    uint32_t cnt = 0;
    for(int32_t y = 0; y < 64; y++) {
        for(int32_t x = 0; x < 64; x++) {
            if(refr_screen_px(x, y) != REFR_COLOR_BLACK) cnt++;
        }
    }
    return cnt;
}

void test_refr_debug_mode_draws_overlay_when_enabled(void)
{
    lv_refr_enable_debug_mode(true);
    lv_rand_set_seed(1);
    lv_obj_invalidate(refr_screen());
    refr_frame();

    TEST_ASSERT_GREATER_THAN_UINT32(0, screen_painted_px_count());
}

void test_refr_debug_mode_draws_nothing_when_disabled(void)
{
    lv_refr_enable_debug_mode(false);
    lv_obj_invalidate(refr_screen());
    refr_frame();

    TEST_ASSERT_EQUAL_UINT32(0, screen_painted_px_count());
}

void test_refr_debug_mode_can_be_switched_back_off(void)
{
    lv_refr_enable_debug_mode(true);
    lv_rand_set_seed(1);
    lv_obj_invalidate(refr_screen());
    refr_frame();
    TEST_ASSERT_GREATER_THAN_UINT32(0, screen_painted_px_count());

    /* The screen is redrawn over what the overlay painted */
    lv_refr_enable_debug_mode(false);
    refr_screen_set_color(REFR_COLOR_BLACK);
    refr_frame();
    TEST_ASSERT_EQUAL_UINT32(0, screen_painted_px_count());
}

#endif
