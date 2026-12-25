#include "status_bar.h"

#include <stdio.h>
#include <time.h>

#include "app.h"
#include "disc_hw.h"
#include "lvgl/lvgl.h"

#define BATTERY_DIR "/sys/class/power_supply/cw221X-bat"
#define STATUS_UPDATE_MS 2000

static lv_obj_t *bar_pill;
static lv_obj_t *wifi_icon;
static lv_obj_t *bt_icon;
static lv_obj_t *bat_label;
static uint32_t last_update_ms;
static bool initialized;

static uint32_t mono_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static int read_battery_capacity(void)
{
    FILE *fp = fopen(BATTERY_DIR "/capacity", "r");
    if (!fp)
        return -1;
    int cap = -1;
    if (fscanf(fp, "%d", &cap) != 1)
        cap = -1;
    fclose(fp);
    if (cap < 0)
        return -1;
    if (cap > 100)
        cap = 100;
    return cap;
}

void status_bar_create(void)
{
    bar_pill = lv_obj_create(lv_layer_top());
    lv_obj_clear_flag(bar_pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(bar_pill, LV_SIZE_CONTENT, 20);
    lv_obj_align(bar_pill, LV_ALIGN_TOP_MID, 0, 23);
    lv_obj_set_flex_flow(bar_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(bar_pill, 9, 0);
    lv_obj_set_style_pad_ver(bar_pill, 0, 0);
    lv_obj_set_style_pad_column(bar_pill, 5, 0);
    lv_obj_set_style_radius(bar_pill, 10, 0);
    lv_obj_set_style_bg_color(bar_pill, lv_color_hex(0x0E1117), 0);
    lv_obj_set_style_bg_opa(bar_pill, LV_OPA_70, 0);
    lv_obj_set_style_border_width(bar_pill, 0, 0);
    lv_obj_set_style_text_font(bar_pill, &lv_font_montserrat_14, 0);

    wifi_icon = lv_label_create(bar_pill);
    lv_label_set_text(wifi_icon, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(wifi_icon, lv_color_hex(0x555E72), 0);

    bt_icon = lv_label_create(bar_pill);
    lv_label_set_text(bt_icon, LV_SYMBOL_BLUETOOTH);
    lv_obj_set_style_text_color(bt_icon, lv_color_hex(0x5EA3FF), 0);
    lv_obj_add_flag(bt_icon, LV_OBJ_FLAG_HIDDEN);

    bat_label = lv_label_create(bar_pill);
    lv_label_set_text(bat_label, "--%");
    lv_obj_set_style_text_color(bat_label, lv_color_hex(0xE8EAF0), 0);

    initialized = false;
    status_bar_update();
}

void status_bar_update(void)
{
    if (!bar_pill)
        return;
    uint32_t now = mono_ms();
    if (initialized && (uint32_t)(now - last_update_ms) < STATUS_UPDATE_MS)
        return;
    initialized = true;
    last_update_ms = now;

    bool wifi_ready = false, wifi_conn = false;
    app_get_wifi_state(&wifi_ready, &wifi_conn, NULL, 0, NULL, 0);
    lv_obj_set_style_text_color(wifi_icon,
        wifi_conn ? lv_color_hex(0x4ADE80) : lv_color_hex(0x555E72), 0);

    bool bt_en = false, bt_ready = false, bt_conn = false;
    app_get_bt_state(&bt_en, &bt_ready, &bt_conn, NULL, 0, NULL, 0);
    if (bt_conn)
        lv_obj_clear_flag(bt_icon, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(bt_icon, LV_OBJ_FLAG_HIDDEN);

    int cap = read_battery_capacity();
    int current = 0;
    bool charging = disc_hw_battery_current_raw(&current) == 0 && current > 0;
    if (cap < 0) {
        lv_label_set_text(bat_label, "--%");
        lv_obj_set_style_text_color(bat_label, lv_color_hex(0xA0A7B8), 0);
    } else if (charging) {
        lv_label_set_text_fmt(bat_label, LV_SYMBOL_CHARGE "%d%%", cap);
        lv_obj_set_style_text_color(bat_label, lv_color_hex(0x4ADE80), 0);
    } else {
        lv_label_set_text_fmt(bat_label, "%d%%", cap);
        lv_obj_set_style_text_color(bat_label,
            cap <= 15 ? lv_color_hex(0xF87171) : lv_color_hex(0xE8EAF0), 0);
    }
}
