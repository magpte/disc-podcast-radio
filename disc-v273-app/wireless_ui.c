#include "wireless_ui.h"

#include "app.h"
#include "ui.h"
#include "wireless.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WL_MAX_ROWS 32

#define COL_BG          lv_color_hex(0x0E1117)
#define COL_PANEL       lv_color_hex(0x141822)
#define COL_CARD        lv_color_hex(0x1A202E)
#define COL_BORDER      lv_color_hex(0x2A3245)
#define COL_ACCENT      lv_color_hex(0xDCA352)
#define COL_ACCENT_DARK lv_color_hex(0x111319)
#define COL_GREEN       lv_color_hex(0x4ADE80)
#define COL_RED         lv_color_hex(0xF87171)
#define COL_TEXT        lv_color_hex(0xECEEF4)
#define COL_MUTED       lv_color_hex(0x8E97AD)

typedef struct {
    char address[18];
    char ssid_hex[65];
    char name[128];
    char security[32];
    lv_obj_t *subtitle;
} wl_entry_t;

static lv_obj_t *wl_screen;
static lv_obj_t *back_scr;
static lv_obj_t *title_lbl;
static lv_obj_t *toggle_btn;
static lv_obj_t *toggle_lbl;
static lv_obj_t *refresh_btn;
static lv_obj_t *list_box;
static lv_obj_t *bt_hint_lbl;
static lv_obj_t *spinner;
static lv_obj_t *status_lbl;

static lv_obj_t *pw_screen;
static lv_obj_t *pw_title;
static lv_obj_t *pw_field;
static lv_obj_t *pw_status;
static lv_obj_t *pw_kb;

static const lv_font_t *f14;
static const lv_font_t *f16;

static bool bt_mode;
static bool wifi_busy;
static bool bt_busy;
static char wifi_status_text[96] = "就绪";
static char bt_status_text[96] = "已关闭";
static char wifi_conn_bssid[18];
static char bt_conn_addr[18];

static wl_entry_t wifi_rows[WL_MAX_ROWS];
static unsigned int wifi_row_count;
static wl_entry_t bt_rows[WL_MAX_ROWS];
static unsigned int bt_row_count;
static wl_entry_t *pw_target;

static const char *const kb_lower[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    " ", "a", "s", "d", "f", "g", "h", "j", "k", "l", " ", "\n",
    " ", "ABC", "z", "x", "c", "v", "b", "n", "m", LV_SYMBOL_BACKSPACE, " ", "\n",
    " ", "1#", "-", "_", " ", ".", " ", ""
};
static const char *const kb_upper[] = {
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    " ", "A", "S", "D", "F", "G", "H", "J", "K", "L", " ", "\n",
    " ", "abc", "Z", "X", "C", "V", "B", "N", "M", LV_SYMBOL_BACKSPACE, " ", "\n",
    " ", "1#", "-", "_", " ", ".", " ", ""
};
#define KG(w) (LV_BTNMATRIX_CTRL_HIDDEN | (w))
static const lv_btnmatrix_ctrl_t kb_letter_w[] = {
    1,1,1,1,1,1,1,1,1,1,
    KG(1),2,2,2,2,2,2,2,2,2,KG(1),
    KG(2),4,2,2,2,2,2,2,2,3,KG(2),
    KG(4),4,2,2,8,2,KG(4)
};
static const char *const kb_sym[] = {
    "1","2","3","4","5","6","7","8","9","0","\n",
    "!","@","#","$","%","^","&","*","(",")","+","=","\n",
    "~","`","[","]","{","}","/","\\","|","<",">","?","\n",
    " ","abc",",",":",";","'","\""," ",LV_SYMBOL_BACKSPACE," ",""
};
static const lv_btnmatrix_ctrl_t kb_sym_w[] = {
    1,1,1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,1,1,1,1,1,
    KG(4),4,2,2,2,2,2,5,4,KG(4)
};

static lv_obj_t *make_btn(lv_obj_t *parent, const char *txt, lv_coord_t w, lv_coord_t h,
                          lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_bg_color(b, COL_CARD, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x161B26), LV_STATE_DISABLED);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, COL_BORDER, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_all(b, 2, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    if (f14)
        lv_obj_set_style_text_font(l, f14, 0);
    lv_obj_center(l);
    return b;
}

static bool valid_mac(const char *s)
{
    if (strlen(s) != 17)
        return false;
    for (int i = 0; i < 17; ++i) {
        if (i % 3 == 2 ? s[i] != ':' : !isxdigit((unsigned char)s[i]))
            return false;
    }
    return true;
}

static void decode_ssid(const char *raw, char *out, size_t out_sz, char *hex_out)
{
    static const char hx[] = "0123456789abcdef";
    size_t o = 0, h = 0;
    const char *p = raw;
    while (*p && o + 1 < out_sz && h + 2 < 65) {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\' && *p) {
            unsigned char esc = (unsigned char)*p++;
            if (esc == 'x' && isxdigit((unsigned char)p[0]) && isxdigit((unsigned char)p[1])) {
                char tmp[3] = {p[0], p[1], '\0'};
                c = (unsigned char)strtoul(tmp, NULL, 16);
                p += 2;
            } else if (esc == '\\' || esc == '"') {
                c = esc;
            } else if (esc == 't') {
                c = '\t';
            } else if (esc == 'n') {
                c = '\n';
            }
        }
        out[o++] = (c >= 0x20 || c >= 0x80) ? (char)c : '?';
        hex_out[h++] = hx[c >> 4];
        hex_out[h++] = hx[c & 0xF];
    }
    out[o] = '\0';
    hex_out[h] = '\0';
}

static void refresh_controls(void)
{
    if (!wl_screen)
        return;
    bool running = bt_mode ? wireless_bt_running() : wireless_wifi_running();
    bool busy = bt_mode ? bt_busy : wifi_busy;
    lv_label_set_text(title_lbl, bt_mode ? "蓝牙耳机" : "Wi-Fi");
    lv_label_set_text(toggle_lbl, running ? "关闭" : "开启");
    lv_label_set_text(status_lbl, bt_mode ? bt_status_text : wifi_status_text);

    if (running) {
        lv_obj_set_style_bg_color(toggle_btn, bt_mode ? lv_color_hex(0x2563EB) : lv_color_hex(0x1D3A30), 0);
        lv_obj_set_style_border_color(toggle_btn, bt_mode ? lv_color_hex(0x5EA3FF) : lv_color_hex(0x2E5D49), 0);
    } else {
        lv_obj_set_style_bg_color(toggle_btn, COL_CARD, 0);
        lv_obj_set_style_border_color(toggle_btn, COL_BORDER, 0);
    }

    if (bt_mode) {
        lv_obj_add_flag(refresh_btn, LV_OBJ_FLAG_HIDDEN);
        if (bt_hint_lbl)
            lv_obj_clear_flag(bt_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(refresh_btn, LV_OBJ_FLAG_HIDDEN);
        if (bt_hint_lbl)
            lv_obj_add_flag(bt_hint_lbl, LV_OBJ_FLAG_HIDDEN);
        if (running && !busy)
            lv_obj_clear_state(refresh_btn, LV_STATE_DISABLED);
        else
            lv_obj_add_state(refresh_btn, LV_STATE_DISABLED);
    }

    if (busy)
        lv_obj_clear_flag(spinner, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(spinner, LV_OBJ_FLAG_HIDDEN);
}

static void entry_clicked(lv_event_t *e)
{
    wl_entry_t *en = lv_event_get_user_data(e);
    bool busy = bt_mode ? bt_busy : wifi_busy;
    if (!en || busy)
        return;
    if (bt_mode) {
        char cmd[128];
        if (strcmp(bt_conn_addr, en->address) == 0) {
            snprintf(cmd, sizeof(cmd), "disconnect\t%s\t\t\n", en->address);
            snprintf(bt_status_text, sizeof(bt_status_text), "正在断开...");
        } else {
            snprintf(cmd, sizeof(cmd), "connect\t%s\t%s\n", en->address, en->name);
            snprintf(bt_status_text, sizeof(bt_status_text), "正在连接...");
        }
        if (wireless_send_bt(cmd))
            bt_busy = true;
    } else {
        char cmd[180];
        if (strcmp(wifi_conn_bssid, en->address) == 0) {
            snprintf(cmd, sizeof(cmd), "disconnect\t%s\t\t\n", en->address);
            snprintf(wifi_status_text, sizeof(wifi_status_text), "正在断开...");
            if (wireless_send_wifi(cmd))
                wifi_busy = true;
        } else if (strcmp(en->security, "开放") == 0) {
            snprintf(cmd, sizeof(cmd), "connect\t%s\t%s\t\n", en->address, en->ssid_hex);
            snprintf(wifi_status_text, sizeof(wifi_status_text), "正在连接...");
            if (wireless_send_wifi(cmd))
                wifi_busy = true;
        } else if (strcmp(en->security, "WPA/WPA2") == 0) {
            pw_target = en;
            lv_label_set_text(pw_title, en->name);
            lv_label_set_text(pw_status, "");
            lv_textarea_set_text(pw_field, "");
            lv_keyboard_set_mode(pw_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
            lv_scr_load(pw_screen);
            return;
        } else {
            snprintf(wifi_status_text, sizeof(wifi_status_text), "暂不支持该加密方式");
        }
    }
    refresh_controls();
}

static void render_rows(void)
{
    if (!list_box)
        return;
    lv_obj_clean(list_box);
    wl_entry_t *rows = bt_mode ? bt_rows : wifi_rows;
    unsigned int count = bt_mode ? bt_row_count : wifi_row_count;
    const char *conn = bt_mode ? bt_conn_addr : wifi_conn_bssid;
    if (count == 0) {
        lv_obj_t *empty = lv_label_create(list_box);
        lv_obj_set_width(empty, 240);
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        if (bt_mode) {
            if (!wireless_bt_running())
                lv_label_set_text(empty, "蓝牙已关闭\n点击右上角「开启」连接已配对耳机\n新设备请先在原厂系统设置中配对");
            else if (bt_busy)
                lv_label_set_text(empty, "正在加载已配对蓝牙设备...");
            else
                lv_label_set_text(empty, "暂无已配对蓝牙设备\n请先在原厂系统设置中完成配对");
        } else {
            lv_label_set_text(empty, "暂无网络，请点击扫描网络");
        }
        if (f14)
            lv_obj_set_style_text_font(empty, f14, 0);
        lv_obj_set_style_text_color(empty, COL_MUTED, 0);
        return;
    }
    for (unsigned int i = 0; i < count; ++i) {
        wl_entry_t *en = &rows[i];
        bool is_conn = (strcmp(conn, en->address) == 0);
        lv_obj_t *row = lv_btn_create(list_box);
        lv_obj_set_size(row, 296, 52);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_style_pad_row(row, 1, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_bg_color(row, is_conn ? lv_color_hex(0x1D3A30) : COL_CARD, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, is_conn ? lv_color_hex(0x2E5D49) : COL_BORDER, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_add_event_cb(row, entry_clicked, LV_EVENT_CLICKED, en);

        lv_obj_t *n = lv_label_create(row);
        lv_obj_set_size(n, lv_pct(100), 22);
        lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
        if (f16)
            lv_obj_set_style_text_font(n, f16, 0);
        lv_obj_set_style_text_color(n, COL_TEXT, 0);
        lv_label_set_text(n, en->name);

        en->subtitle = lv_label_create(row);
        lv_obj_set_size(en->subtitle, lv_pct(100), 18);
        lv_label_set_long_mode(en->subtitle, LV_LABEL_LONG_DOT);
        if (f14)
            lv_obj_set_style_text_font(en->subtitle, f14, 0);
        lv_obj_set_style_text_color(en->subtitle, is_conn ? COL_GREEN : COL_ACCENT, 0);
        if (is_conn)
            lv_label_set_text(en->subtitle, "已连接 / 点击断开");
        else
            lv_label_set_text(en->subtitle, en->security);
    }
    lv_obj_update_layout(list_box);
    ui_curved_list_refresh(list_box);
}

static void on_back(lv_event_t *e)
{
    (void)e;
    if (back_scr)
        lv_scr_load(back_scr);
}

static void on_wl_gesture(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    on_back(NULL);
}

static void on_pw_gesture(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    lv_textarea_set_text(pw_field, "");
    lv_scr_load(wl_screen);
    refresh_controls();
}

static void on_toggle(lv_event_t *e)
{
    (void)e;
    if (bt_mode) {
        if (wireless_bt_running()) {
            wireless_stop_bt();
            bt_busy = false;
            bt_row_count = 0;
            bt_conn_addr[0] = '\0';
            snprintf(bt_status_text, sizeof(bt_status_text), "已关闭");
        } else {
            bt_busy = true;
            bt_row_count = 0;
            snprintf(bt_status_text, sizeof(bt_status_text), "正在启动蓝牙...");
            if (wireless_start_bt() != 0) {
                bt_busy = false;
                snprintf(bt_status_text, sizeof(bt_status_text), "启动蓝牙失败");
            }
        }
    } else {
        if (wireless_wifi_running()) {
            wireless_stop_wifi();
            wifi_busy = false;
            wifi_row_count = 0;
            wifi_conn_bssid[0] = '\0';
            snprintf(wifi_status_text, sizeof(wifi_status_text), "已关闭");
        } else {
            wifi_busy = true;
            wifi_row_count = 0;
            snprintf(wifi_status_text, sizeof(wifi_status_text), "正在启动 Wi-Fi...");
            if (wireless_start_wifi() != 0) {
                wifi_busy = false;
                snprintf(wifi_status_text, sizeof(wifi_status_text), "启动 Wi-Fi失败");
            }
        }
    }
    render_rows();
    refresh_controls();
}

static void on_scan(lv_event_t *e)
{
    (void)e;
    if (bt_mode) {
        if (bt_busy || !wireless_bt_running())
            return;
        if (wireless_send_bt("scan\t\t\t\n")) {
            bt_busy = true;
            bt_row_count = 0;
            snprintf(bt_status_text, sizeof(bt_status_text), "正在加载已配对蓝牙...");
        }
    } else {
        if (wifi_busy || !wireless_wifi_running())
            return;
        if (wireless_send_wifi("scan\t\t\t\n")) {
            wifi_busy = true;
            wifi_row_count = 0;
            snprintf(wifi_status_text, sizeof(wifi_status_text), "正在扫描 Wi-Fi...");
        }
    }
    render_rows();
    refresh_controls();
}

static void pw_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY && pw_target) {
        const char *pw = lv_textarea_get_text(pw_field);
        size_t len = strlen(pw);
        if (len < 8 || len > 64) {
            lv_label_set_text(pw_status, "密码需为 8-63 位");
            return;
        }
        char cmd[220];
        snprintf(cmd, sizeof(cmd), "connect\t%s\t%s\t%s\n", pw_target->address, pw_target->ssid_hex, pw);
        if (wireless_send_wifi(cmd)) {
            wifi_busy = true;
            snprintf(wifi_status_text, sizeof(wifi_status_text), "正在连接 %s...", pw_target->name);
        }
        memset(cmd, 0, sizeof(cmd));
    }
    lv_textarea_set_text(pw_field, "");
    lv_scr_load(wl_screen);
    refresh_controls();
}

static void pw_connect_click(lv_event_t *e)
{
    (void)e;
    lv_event_send(pw_field, LV_EVENT_READY, NULL);
}

void wireless_ui_create(const lv_font_t *font14, const lv_font_t *font16)
{
    f14 = font14;
    f16 = font16;

    wl_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(wl_screen, COL_BG, 0);
    lv_obj_set_style_bg_opa(wl_screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(wl_screen, COL_TEXT, 0);
    lv_obj_clear_flag(wl_screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(wl_screen, on_wl_gesture, LV_EVENT_GESTURE, NULL);

    /* Unified safe circular header (y = 38..78) */
    lv_obj_t *back_btn = make_btn(wl_screen, LV_SYMBOL_LEFT, 40, 40, on_back, NULL);
    lv_obj_set_style_radius(back_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(back_btn, 0), &lv_font_montserrat_20, 0);
    lv_obj_set_ext_click_area(back_btn, 6);
    lv_obj_align(back_btn, LV_ALIGN_TOP_MID, -78, 38);

    spinner = lv_spinner_create(wl_screen, 1000, 60);
    lv_obj_set_size(spinner, 16, 16);
    lv_obj_set_style_arc_width(spinner, 2, LV_PART_MAIN);
    lv_obj_set_style_arc_width(spinner, 2, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spinner, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_align(spinner, LV_ALIGN_TOP_MID, -48, 50);
    lv_obj_add_flag(spinner, LV_OBJ_FLAG_HIDDEN);

    title_lbl = lv_label_create(wl_screen);
    lv_obj_set_size(title_lbl, 86, 22);
    lv_obj_set_style_text_align(title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    if (f16)
        lv_obj_set_style_text_font(title_lbl, f16, 0);
    lv_obj_set_style_text_color(title_lbl, COL_TEXT, 0);
    lv_obj_align(title_lbl, LV_ALIGN_TOP_MID, 0, 48);

    toggle_btn = make_btn(wl_screen, "关闭", 48, 36, on_toggle, NULL);
    lv_obj_set_style_radius(toggle_btn, 18, 0);
    toggle_lbl = lv_obj_get_child(toggle_btn, 0);
    lv_obj_align(toggle_btn, LV_ALIGN_TOP_MID, 76, 40);

    /* Secondary slot (y = 80..104): BT hint pill OR centered Wi-Fi scan pill */
    bt_hint_lbl = lv_label_create(wl_screen);
    lv_obj_set_size(bt_hint_lbl, 216, 22);
    lv_label_set_long_mode(bt_hint_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(bt_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(bt_hint_lbl, COL_ACCENT, 0);
    lv_obj_set_style_bg_color(bt_hint_lbl, lv_color_hex(0x262017), 0);
    lv_obj_set_style_bg_opa(bt_hint_lbl, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bt_hint_lbl, 11, 0);
    lv_obj_set_style_pad_top(bt_hint_lbl, 2, 0);
    if (f14)
        lv_obj_set_style_text_font(bt_hint_lbl, f14, 0);
    lv_label_set_text(bt_hint_lbl, "新设备请先在原厂设置配对");
    lv_obj_align(bt_hint_lbl, LV_ALIGN_TOP_MID, 0, 82);

    refresh_btn = make_btn(wl_screen, "扫描网络", 96, 26, on_scan, NULL);
    lv_obj_set_style_radius(refresh_btn, 13, 0);
    lv_obj_align(refresh_btn, LV_ALIGN_TOP_MID, 0, 80);

    /* Transparent borderless curved-scroll device list */
    list_box = lv_obj_create(wl_screen);
    lv_obj_set_size(list_box, 356, 196);
    lv_obj_align(list_box, LV_ALIGN_TOP_MID, 0, 110);
    lv_obj_set_flex_flow(list_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(list_box, 4, 0);
    lv_obj_set_style_pad_bottom(list_box, 36, 0);
    lv_obj_set_style_pad_hor(list_box, 0, 0);
    lv_obj_set_style_pad_row(list_box, 7, 0);
    lv_obj_set_style_bg_opa(list_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(list_box, lv_color_white(), 0);
    lv_obj_set_style_border_width(list_box, 0, 0);
    lv_obj_set_scroll_dir(list_box, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_box, LV_SCROLLBAR_MODE_OFF);
    ui_curved_list_attach(list_box);

    status_lbl = lv_label_create(wl_screen);
    lv_obj_set_size(status_lbl, 176, 20);
    lv_label_set_long_mode(status_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_lbl, COL_MUTED, 0);
    if (f14)
        lv_obj_set_style_text_font(status_lbl, f14, 0);
    lv_obj_align(status_lbl, LV_ALIGN_BOTTOM_MID, 0, -24);

    /* Password screen with circular trapezoid floating keyboard */
    pw_screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(pw_screen, COL_BG, 0);
    lv_obj_set_style_bg_opa(pw_screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(pw_screen, COL_TEXT, 0);
    lv_obj_clear_flag(pw_screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(pw_screen, on_pw_gesture, LV_EVENT_GESTURE, NULL);

    pw_title = lv_label_create(pw_screen);
    lv_obj_set_size(pw_title, 180, 20);
    lv_label_set_long_mode(pw_title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(pw_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(pw_title, COL_ACCENT, 0);
    if (f14)
        lv_obj_set_style_text_font(pw_title, f14, 0);
    lv_obj_align(pw_title, LV_ALIGN_TOP_MID, 0, 42);

    pw_field = lv_textarea_create(pw_screen);
    lv_obj_set_size(pw_field, 228, 34);
    lv_textarea_set_one_line(pw_field, true);
    lv_textarea_set_max_length(pw_field, 64);
    lv_textarea_set_placeholder_text(pw_field, "Password");
    lv_obj_set_style_radius(pw_field, 17, 0);
    lv_obj_set_style_bg_color(pw_field, COL_PANEL, 0);
    lv_obj_set_style_border_width(pw_field, 1, 0);
    lv_obj_set_style_border_color(pw_field, COL_BORDER, 0);
    lv_obj_set_style_text_color(pw_field, COL_TEXT, 0);
    lv_obj_set_style_pad_hor(pw_field, 12, 0);
    lv_obj_set_style_pad_ver(pw_field, 6, 0);
    lv_obj_align(pw_field, LV_ALIGN_TOP_MID, 0, 66);
    lv_obj_add_event_cb(pw_field, pw_event, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(pw_field, pw_event, LV_EVENT_CANCEL, NULL);

    pw_status = lv_label_create(pw_screen);
    if (f14)
        lv_obj_set_style_text_font(pw_status, f14, 0);
    lv_obj_set_style_text_color(pw_status, COL_RED, 0);
    lv_obj_align(pw_status, LV_ALIGN_TOP_MID, 0, 102);

    pw_kb = lv_keyboard_create(pw_screen);
    lv_obj_set_size(pw_kb, 300, 148);
    lv_obj_align(pw_kb, LV_ALIGN_TOP_MID, 0, 118);
    lv_obj_set_style_bg_opa(pw_kb, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pw_kb, 0, 0);
    lv_obj_set_style_pad_all(pw_kb, 2, 0);
    lv_obj_set_style_pad_row(pw_kb, 4, 0);
    lv_obj_set_style_pad_column(pw_kb, 3, 0);
    lv_obj_set_style_bg_color(pw_kb, lv_color_hex(0x222A3D), LV_PART_ITEMS);
    lv_obj_set_style_text_color(pw_kb, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_radius(pw_kb, 8, LV_PART_ITEMS);
    lv_obj_set_style_border_width(pw_kb, 0, LV_PART_ITEMS);
    lv_keyboard_set_map(pw_kb, LV_KEYBOARD_MODE_TEXT_LOWER, (const char **)kb_lower, kb_letter_w);
    lv_keyboard_set_map(pw_kb, LV_KEYBOARD_MODE_TEXT_UPPER, (const char **)kb_upper, kb_letter_w);
    lv_keyboard_set_map(pw_kb, LV_KEYBOARD_MODE_SPECIAL, (const char **)kb_sym, kb_sym_w);
    lv_keyboard_set_textarea(pw_kb, pw_field);

    lv_obj_t *connect_b = make_btn(pw_screen, "连接", 78, 34, pw_connect_click, NULL);
    lv_obj_set_style_bg_color(connect_b, COL_ACCENT, 0);
    lv_obj_set_style_border_width(connect_b, 0, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(connect_b, 0), COL_ACCENT_DARK, 0);
    lv_obj_align(connect_b, LV_ALIGN_TOP_MID, -46, 278);

    lv_obj_t *cancel_b = make_btn(pw_screen, "取消", 78, 34, pw_event, NULL);
    lv_obj_set_style_bg_color(cancel_b, lv_color_hex(0x263046), 0);
    lv_obj_set_style_border_width(cancel_b, 0, 0);
    lv_obj_align(cancel_b, LV_ALIGN_TOP_MID, 46, 278);
}

static void load_bt_last_status(void)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/bt_last.conf", app.data_dir);
    FILE *fp = fopen(path, "r");
    if (!fp) {
        snprintf(bt_status_text, sizeof(bt_status_text), "已关闭 · 点击开启蓝牙");
        return;
    }
    char line[192] = {0};
    if (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n'))
            line[--len] = '\0';
        char *tab = strchr(line, '\t');
        const char *label = (tab && tab[1]) ? (tab + 1) : line;
        if (label[0])
            snprintf(bt_status_text, sizeof(bt_status_text), "记住: %.48s", label);
        else
            snprintf(bt_status_text, sizeof(bt_status_text), "已关闭 · 点击开启蓝牙");
    } else {
        snprintf(bt_status_text, sizeof(bt_status_text), "已关闭 · 点击开启蓝牙");
    }
    fclose(fp);
}

void wireless_ui_open(lv_obj_t *back_screen, bool bluetooth)
{
    back_scr = back_screen;
    bt_mode = bluetooth;
    if (bluetooth && !wireless_bt_running())
        load_bt_last_status();
    render_rows();
    refresh_controls();
    lv_scr_load(wl_screen);
    lv_obj_update_layout(list_box);
    ui_curved_list_refresh(list_box);
}

void wireless_ui_on_event(bool is_bt, const char *tag, const char *rest)
{
    wl_entry_t *rows = is_bt ? bt_rows : wifi_rows;
    unsigned int *count = is_bt ? &bt_row_count : &wifi_row_count;
    char *conn = is_bt ? bt_conn_addr : wifi_conn_bssid;
    char *st_txt = is_bt ? bt_status_text : wifi_status_text;
    bool *busy = is_bt ? &bt_busy : &wifi_busy;

    if (strcmp(tag, "READY") == 0) {
        *busy = false;
        snprintf(st_txt, 96, is_bt ? "点击已配对设备连接" : "Wi-Fi 就绪");
    } else if (strcmp(tag, "BUSY") == 0) {
        *busy = (rest[0] != '\0' && rest[0] != '0');
    } else if (strcmp(tag, "STATUS") == 0) {
        snprintf(st_txt, 96, "%s", rest);
    } else if (strcmp(tag, "LINK") == 0) {
        snprintf(conn, 18, "%s", rest);
    } else if (strcmp(tag, "DONE") == 0) {
        *busy = false;
    } else if (strcmp(tag, "EXITED") == 0) {
        *busy = false;
        conn[0] = '\0';
        snprintf(st_txt, 96, "已关闭");
    } else if (strcmp(tag, "ROW") == 0) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s", rest);
        char *f1 = buf;
        char *t1 = strchr(f1, '\t');
        if (!t1)
            return;
        *t1 = '\0';
        char *f2 = t1 + 1;
        char *t2 = strchr(f2, '\t');
        if (!t2)
            return;
        *t2 = '\0';
        char *f3 = t2 + 1;
        if (!valid_mac(f1) || !f3[0])
            return;
        wl_entry_t *en = NULL;
        for (unsigned int i = 0; i < *count; ++i) {
            if (strcmp(rows[i].address, f1) == 0) {
                en = &rows[i];
                break;
            }
        }
        if (!en) {
            if (*count >= WL_MAX_ROWS)
                return;
            en = &rows[(*count)++];
            memset(en, 0, sizeof(*en));
            snprintf(en->address, sizeof(en->address), "%s", f1);
        }
        if (is_bt) {
            snprintf(en->name, sizeof(en->name), "%s", f3);
            snprintf(en->security, sizeof(en->security), "%s", "已配对 · 点击连接");
        } else {
            decode_ssid(f3, en->name, sizeof(en->name), en->ssid_hex);
            if (strstr(f2, "EAP"))
                snprintf(en->security, sizeof(en->security), "企业网(不支持)");
            else if (strstr(f2, "PSK") || strstr(f2, "WPA"))
                snprintf(en->security, sizeof(en->security), "WPA/WPA2");
            else if (strstr(f2, "WEP") || strstr(f2, "SAE"))
                snprintf(en->security, sizeof(en->security), "不支持的加密");
            else
                snprintf(en->security, sizeof(en->security), "开放");
        }
    }

    if (wl_screen && lv_scr_act() == wl_screen && bt_mode == is_bt) {
        if (strcmp(tag, "ROW") == 0 || strcmp(tag, "LINK") == 0 ||
            strcmp(tag, "BUSY") == 0 || strcmp(tag, "DONE") == 0 || strcmp(tag, "EXITED") == 0)
            render_rows();
        refresh_controls();
    }
}

void wireless_ui_destroy(void)
{
    if (pw_screen) {
        lv_obj_del(pw_screen);
        pw_screen = NULL;
    }
    if (wl_screen) {
        lv_obj_del(wl_screen);
        wl_screen = NULL;
    }
}
