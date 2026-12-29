#include "screen_control.h"

#include <stdio.h>
#include <string.h>

#include "app.h"
#include "disc_hw.h"
#include "lvgl/lvgl.h"
#include "ui.h"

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

unsigned int screen_control_get_wake_brightness(void)
{
    return wake_brightness;
}

void screen_control_sleep(void)
{
    if (screen_off)
        return;

    unsigned int percent;
    if (disc_hw_backlight_get(&percent) == 0 && percent > 0)
        wake_brightness = percent;

    ui_on_screen_sleep();

    int touch_result = disc_hw_touch_set_awake(0);
    if (touch_result != 0)
        app_logf("screen", "Touch sleep failed: %s", strerror(-touch_result));

    int result = disc_hw_screen_set(0);
    if (result != 0) {
        app_logf("screen", "Cannot turn screen off: %s", strerror(-result));
        if (touch_result == 0)
            (void)disc_hw_touch_set_awake(1);
        ui_on_screen_wake();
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
        app_logf("screen", "Cannot turn screen on: %s", strerror(-result));
        return;
    }
    screen_off = false;
    lv_disp_trig_activity(NULL);

    int touch_result = disc_hw_touch_set_awake(1);
    if (touch_result != 0)
        app_logf("screen", "Cannot wake touch: %s", strerror(-touch_result));

    ui_on_screen_wake();
}

void screen_control_toggle(void)
{
    if (screen_off)
        screen_control_wake();
    else
        screen_control_sleep();
}
