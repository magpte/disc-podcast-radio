#include "screen_control.h"

#include <stdio.h>
#include <string.h>

#include "disc_hw.h"
#include "lvgl/lvgl.h"

#define SCREEN_DEFAULT_BRIGHTNESS 60

static bool screen_off;
static unsigned int wake_brightness = SCREEN_DEFAULT_BRIGHTNESS;

void screen_control_init(void)
{
    unsigned int percent;
    if (disc_hw_backlight_get(&percent) != 0)
        return;
    if (percent > 0)
        wake_brightness = percent;
    else
        screen_off = true;
}

bool screen_control_is_off(void)
{
    return screen_off;
}

void screen_control_sleep(void)
{
    if (screen_off)
        return;

    unsigned int percent;
    if (disc_hw_backlight_get(&percent) == 0 && percent > 0)
        wake_brightness = percent;

    int touch_result = disc_hw_touch_set_awake(0);
    if (touch_result != 0) {
        fprintf(stderr, "Cannot sleep touch: %s\n", strerror(-touch_result));
        return;
    }

    int result = disc_hw_screen_set(0);
    if (result != 0) {
        fprintf(stderr, "Cannot turn screen off: %s\n", strerror(-result));
        disc_hw_touch_set_awake(1);
        return;
    }
    screen_off = true;
}

void screen_control_wake(void)
{
    if (!screen_off)
        return;

    int result = disc_hw_screen_set(wake_brightness);
    if (result != 0) {
        fprintf(stderr, "Cannot turn screen on: %s\n", strerror(-result));
        return;
    }
    screen_off = false;
    lv_disp_trig_activity(NULL);

    int touch_result = disc_hw_touch_set_awake(1);
    if (touch_result != 0)
        fprintf(stderr, "Cannot wake touch: %s\n", strerror(-touch_result));
}

void screen_control_toggle(void)
{
    if (screen_off)
        screen_control_wake();
    else
        screen_control_sleep();
}
