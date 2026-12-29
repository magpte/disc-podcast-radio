#include "key_input.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "app.h"
#include "disc_hw.h"
#include "lvgl/lvgl.h"
#include "player.h"
#include "screen_control.h"
#include "ui.h"

#define X2000_KEY_POWER_DOUBLE 259U
#define X2000_KEY_POWER_LONG   264U
#define X2000_KEY_POWER_SHORT  265U
#define POWER_TOGGLE_DEBOUNCE_MS 250U

static int key_fd = -1;
static uint32_t last_power_toggle_ms;

static uint32_t mono_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000ULL + (uint64_t)now.tv_nsec / 1000000ULL);
}

static void adjust_volume(int delta)
{
    int next = (int)app_get_volume() + delta;
    if (next < 0)
        next = 0;
    if (next > (int)APP_VOLUME_MAX)
        next = (int)APP_VOLUME_MAX;
    if (app_set_volume((unsigned int)next) != 0) {
        fprintf(stderr, "Cannot set volume\n");
    }
    if (!screen_control_is_off())
        ui_show_volume_popup();
}

bool key_input_open(void)
{
    key_fd = disc_hw_keys_open();
    return key_fd >= 0;
}

int key_input_get_fd(void)
{
    return key_fd;
}

void key_input_close(void)
{
    if (key_fd < 0)
        return;
    close(key_fd);
    key_fd = -1;
}

void key_input_poll(void)
{
    if (key_fd < 0)
        return;

    for (unsigned int count = 0; count < 32; ++count) {
        unsigned int code;
        int value;
        int result = disc_hw_keys_read(key_fd, &code, &value);
        if (result != 1) {
            if (result != -EAGAIN && result != -EINTR)
                key_input_close();
            break;
        }
        if (value != 1 && value != 2)
            continue;
        if (!screen_control_is_off())
            lv_disp_trig_activity(NULL);
        disc_hw_key key = disc_hw_key_from_code(code);
        switch (key) {
        case DISC_HW_KEY_POWER:
            if (value == 1) {
                if (code == X2000_KEY_POWER_LONG) {
                    app_logf_sync("keys", "Power key long-press (code=%u) -> direct poweroff", code);
                    app.poweroff_requested = true;
                    app_request_exit();
                    return;
                } else {
                    uint32_t now = mono_ms();
                    if (last_power_toggle_ms == 0U ||
                        (uint32_t)(now - last_power_toggle_ms) >= POWER_TOGGLE_DEBOUNCE_MS) {
                        last_power_toggle_ms = now;
                        screen_control_toggle();
                    }
                }
            }
            break;
        case DISC_HW_KEY_PLAY:
            if (value == 1)
                player_toggle_pause();
            break;
        case DISC_HW_KEY_VOLUME_UP:
            adjust_volume(APP_VOLUME_STEP);
            break;
        case DISC_HW_KEY_VOLUME_DOWN:
            adjust_volume(-APP_VOLUME_STEP);
            break;
        default:
            break;
        }
    }
}
