#include "discover_ui.h"

#include "app.h"
#include "backend.h"
#include "pinyin_ime.h"
#include "player.h"
#include "pod_discover.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DISC_PAGE_SIZE 6U
#define DISC_PV_EP_PAGE_SIZE 6U
#define DISC_MAX_CANDS 32U
#define DISC_CANDS_PER_PAGE 4U

/* Palette aligned with ui.c (Plan B Vinyl Dial) */
#define COL_BG          lv_color_hex(0x0E1117)
#define COL_PANEL       lv_color_hex(0x141822)
#define COL_CARD        lv_color_hex(0x1A202E)
#define COL_BORDER      lv_color_hex(0x2A3245)
#define COL_ACCENT      lv_color_hex(0xDCA352)
#define COL_ACCENT_DARK lv_color_hex(0x111319)
#define COL_BT_BLUE     lv_color_hex(0x5EA3FF)
#define COL_TEXT        lv_color_hex(0xECEEF4)
#define COL_MUTED       lv_color_hex(0x8E97AD)
#define COL_GREEN       lv_color_hex(0x4ADE80)
#define COL_RED         lv_color_hex(0xF87171)

static const lv_font_t *font_sm;
static const lv_font_t *font_md;
static const lv_font_t *font_lg;

/* Screens */
static lv_obj_t *scr_disc_home;
static lv_obj_t *scr_disc_search;
static lv_obj_t *scr_disc_results;
static lv_obj_t *scr_disc_preview;

static lv_obj_t *home_back_scr;
static lv_obj_t *results_back_scr;

/* Discovery home widgets */
static lv_obj_t *disc_home_list;

/* Search screen widgets */
static lv_obj_t *search_mode_btn;
static lv_obj_t *search_mode_lbl;
static lv_obj_t *search_ta;
static lv_obj_t *search_cand_bar;
static lv_obj_t *search_kb;
static lv_obj_t *search_hint_lbl;

static bool search_pinyin_mode = true;
static bool search_sym_mode;
static char pinyin_buf[36];
static pinyin_cand_t cur_cands[DISC_MAX_CANDS];
static unsigned int cur_cand_count;
static unsigned int cur_cand_page;

/* Results screen widgets */
static lv_obj_t *res_title_lbl;
static lv_obj_t *res_right_lbl;
static lv_obj_t *res_list;
static lv_obj_t *res_pager_bar;
static lv_obj_t *res_prev_btn;
static lv_obj_t *res_next_btn;
static lv_obj_t *res_page_lbl;

static pod_discover_list_t cur_list;
static unsigned int cur_res_page;
static char last_chart_genre[16];
static char last_chart_label[64];
static char last_search_query[160];

/* Preview screen widgets */
static lv_obj_t *pv_title_lbl;
static lv_obj_t *pv_sub_btn;
static lv_obj_t *pv_sub_lbl;
static lv_obj_t *pv_list;
static lv_obj_t *pv_pager_bar;
static lv_obj_t *pv_prev_btn;
static lv_obj_t *pv_next_btn;
static lv_obj_t *pv_page_lbl;

static pod_preview_t cur_pv;
static pod_discover_item_t last_pv_item;
static unsigned int cur_pv_page;
static char pending_unsub_url[512];

/* Poll tracking */
static unsigned int last_list_ver;
static unsigned int last_pv_ver;
static unsigned int last_ep_ver;

static const char *const k_hot_chips[] = {"故事", "科技", "历史", "商业", "BBC"};
#define HOT_CHIP_COUNT 5U

/* Circular trapezoid keyboard maps (no LV_SYMBOL_* because SourceHanSans lacks FontAwesome glyphs) */
#define KG(w) (LV_BTNMATRIX_CTRL_HIDDEN | (w))

static const char *const k_kb_alpha[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    " ", "a", "s", "d", "f", "g", "h", "j", "k", "l", " ", "\n",
    " ", "中/E", "z", "x", "c", "v", "b", "n", "m", "删", " ", "\n",
    " ", "123", "清", "空格", "搜索", " ", ""
};
static const lv_btnmatrix_ctrl_t k_kb_alpha_ctrl[] = {
    1,1,1,1,1,1,1,1,1,1,
    KG(1),2,2,2,2,2,2,2,2,2,KG(1),
    KG(2),4,2,2,2,2,2,2,2,4,KG(2),
    KG(3),4,3,6,5,KG(3)
};

static const char *const k_kb_sym[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    " ", "-", "_", ".", "&", "+", "/", ":", "'", "!", " ", "\n",
    " ", "abc", "(", ")", "#", "@", "?", ",", "删", " ", "\n",
    " ", "abc", "清", "空格", "搜索", " ", ""
};
static const lv_btnmatrix_ctrl_t k_kb_sym_ctrl[] = {
    1,1,1,1,1,1,1,1,1,1,
    KG(1),2,2,2,2,2,2,2,2,2,KG(1),
    KG(2),4,2,2,2,2,2,2,4,KG(2),
    KG(3),4,3,6,5,KG(3)
};

/* ======================== Helpers ======================== */

static void fmt_mmss(int sec, char *buf, size_t sz)
{
    if (sec < 0)
        sec = 0;
    int h = sec / 3600;
    int m = (sec % 3600) / 60;
    int s = sec % 60;
    if (h > 0)
        snprintf(buf, sz, "%d:%02d:%02d", h, m, s);
    else
        snprintf(buf, sz, "%02d:%02d", m, s);
}

static void style_scr(lv_obj_t *s)
{
    lv_obj_set_style_bg_color(s, COL_BG, 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(s, COL_TEXT, 0);
    lv_obj_clear_flag(s, LV_OBJ_FLAG_SCROLLABLE);
}

static void set_label_if_changed(lv_obj_t *lbl, const char *txt)
{
    if (!lbl || !txt)
        return;
    const char *cur = lv_label_get_text(lbl);
    if (cur && strcmp(cur, txt) == 0)
        return;
    lv_label_set_text(lbl, txt);
}

static void set_btn_enabled(lv_obj_t *btn, bool enabled)
{
    if (!btn)
        return;
    if (enabled)
        lv_obj_clear_state(btn, LV_STATE_DISABLED);
    else
        lv_obj_add_state(btn, LV_STATE_DISABLED);
}

static lv_obj_t *make_btn(lv_obj_t *parent, const char *txt, lv_coord_t w, lv_coord_t h,
                          lv_color_t bg, const lv_font_t *f, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x1B202E), LV_STATE_DISABLED);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_all(b, 2, 0);
    if (cb)
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    if (f)
        lv_obj_set_style_text_font(l, f, 0);
    lv_obj_center(l);
    return b;
}

static lv_obj_t *make_round_btn(lv_obj_t *parent, const char *txt, lv_coord_t d,
                                lv_color_t bg, lv_color_t border, const lv_font_t *f,
                                lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = make_btn(parent, txt, d, d, bg, f, cb, ud);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, border, 0);
    return b;
}

static lv_obj_t *make_list_box(lv_obj_t *scr, lv_coord_t y, lv_coord_t h)
{
    lv_obj_t *box = lv_obj_create(scr);
    lv_obj_set_size(box, 356, h);
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(box, 8, 0);
    lv_obj_set_style_pad_bottom(box, 44, 0);
    lv_obj_set_style_pad_hor(box, 0, 0);
    lv_obj_set_style_pad_row(box, 7, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(box, lv_color_white(), 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);
    ui_curved_list_attach(box);
    return box;
}

static void make_sub_header(lv_obj_t *scr, const char *title_txt, lv_event_cb_t back_cb,
                            const char *right_txt, lv_event_cb_t right_cb,
                            lv_obj_t **title_out, lv_obj_t **right_btn_out, lv_obj_t **right_lbl_out)
{
    lv_coord_t lh_md = lv_font_get_line_height(font_md);
    lv_obj_t *bk = make_round_btn(scr, LV_SYMBOL_LEFT, 40, COL_CARD, COL_BORDER,
                                  &lv_font_montserrat_20, back_cb, NULL);
    lv_obj_set_ext_click_area(bk, 6);
    lv_obj_align(bk, LV_ALIGN_TOP_MID, -80, 42);

    lv_obj_t *t = lv_label_create(scr);
    lv_obj_set_size(t, 108, lh_md + 2);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(t, font_md, 0);
    lv_obj_set_style_text_color(t, COL_TEXT, 0);
    lv_label_set_text(t, title_txt ? title_txt : "");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 50);
    if (title_out)
        *title_out = t;

    if (right_txt && right_cb) {
        lv_obj_t *rb = make_btn(scr, right_txt, 58, 36, COL_CARD, font_sm, right_cb, NULL);
        lv_obj_set_style_radius(rb, 18, 0);
        lv_obj_set_style_border_width(rb, 1, 0);
        lv_obj_set_style_border_color(rb, COL_BORDER, 0);
        lv_obj_align(rb, LV_ALIGN_TOP_MID, 80, 44);
        if (right_btn_out)
            *right_btn_out = rb;
        if (right_lbl_out)
            *right_lbl_out = lv_obj_get_child(rb, 0);
    } else {
        if (right_btn_out)
            *right_btn_out = NULL;
        if (right_lbl_out)
            *right_lbl_out = NULL;
    }
}

static lv_obj_t *make_pager_bar(lv_obj_t *scr, lv_event_cb_t prev_cb, lv_event_cb_t next_cb,
                                lv_obj_t **prev_out, lv_obj_t **lbl_out, lv_obj_t **next_out)
{
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(bar, 186, 34);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 294);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *pb = make_btn(bar, "上页", 58, 32, COL_CARD, font_sm, prev_cb, NULL);
    lv_obj_set_style_border_width(pb, 1, 0);
    lv_obj_set_style_border_color(pb, COL_BORDER, 0);
    lv_obj_set_ext_click_area(pb, 4);

    lv_obj_t *pl = lv_label_create(bar);
    lv_obj_set_width(pl, 58);
    lv_obj_set_style_text_align(pl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(pl, font_sm, 0);
    lv_obj_set_style_text_color(pl, COL_MUTED, 0);
    lv_label_set_text(pl, "1/1");

    lv_obj_t *nb = make_btn(bar, "下页", 58, 32, COL_CARD, font_sm, next_cb, NULL);
    lv_obj_set_style_border_width(nb, 1, 0);
    lv_obj_set_style_border_color(nb, COL_BORDER, 0);
    lv_obj_set_ext_click_area(nb, 4);

    if (prev_out) *prev_out = pb;
    if (lbl_out) *lbl_out = pl;
    if (next_out) *next_out = nb;
    return bar;
}

static void modal_gesture_cb(lv_event_t *e)
{
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    lv_event_stop_bubbling(e);
    lv_obj_t *m = lv_event_get_user_data(e);
    if (!m || lv_obj_has_flag(m, LV_OBJ_FLAG_USER_1))
        return;
    lv_obj_add_flag(m, LV_OBJ_FLAG_USER_1);
    lv_msgbox_close_async(m);
}

static void style_modal(lv_obj_t *m)
{
    lv_obj_set_width(m, 256);
    lv_obj_set_style_bg_color(m, COL_CARD, 0);
    lv_obj_set_style_border_color(m, COL_ACCENT, 0);
    lv_obj_set_style_border_width(m, 1, 0);
    lv_obj_set_style_radius(m, 20, 0);
    lv_obj_set_style_text_color(m, COL_TEXT, 0);
    lv_obj_set_style_text_font(m, font_sm, 0);
    lv_obj_clear_flag(m, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_msgbox_get_title(m);
    if (title) {
        lv_obj_set_style_text_font(title, font_md, 0);
        lv_obj_set_style_text_color(title, COL_ACCENT, 0);
    }
    lv_obj_t *text = lv_msgbox_get_text(m);
    if (text) {
        lv_obj_set_style_text_font(text, font_sm, 0);
        lv_obj_set_style_text_color(text, COL_TEXT, 0);
    }
    lv_obj_t *btns = lv_msgbox_get_btns(m);
    if (btns) {
        lv_obj_set_width(btns, lv_pct(100));
        lv_obj_set_height(btns, 38);
        lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(btns, 0, 0);
        lv_obj_set_style_pad_all(btns, 0, 0);
        lv_obj_set_style_bg_color(btns, lv_color_hex(0x2D384F), LV_PART_ITEMS);
        lv_obj_set_style_text_color(btns, lv_color_white(), LV_PART_ITEMS);
        lv_obj_set_style_text_font(btns, font_sm, LV_PART_ITEMS);
        lv_obj_set_style_radius(btns, 16, LV_PART_ITEMS);
        lv_obj_set_style_border_width(btns, 0, LV_PART_ITEMS);
    }

    lv_obj_t *backdrop = lv_obj_get_parent(m);
    if (backdrop)
        lv_obj_add_event_cb(backdrop, modal_gesture_cb, LV_EVENT_GESTURE, m);
    else
        lv_obj_add_event_cb(m, modal_gesture_cb, LV_EVENT_GESTURE, m);
    lv_obj_center(m);
}

static void info_modal_cb(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_current_target(e);
    if (lv_msgbox_get_active_btn(m) == LV_BTNMATRIX_BTN_NONE)
        return;
    lv_msgbox_close_async(m);
}

static void show_info_modal(const char *title, const char *body)
{
    static const char *btns[] = {"确定", ""};
    lv_obj_t *m = lv_msgbox_create(NULL, title, body, btns, false);
    style_modal(m);
    lv_obj_add_event_cb(m, info_modal_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

/* Forward declarations */
static void render_results(void);
static void render_preview(void);
static void refresh_search_mode_ui(void);
static void refresh_cand_bar(void);

/* ======================== Navigation ======================== */

static void go_disc_back_to_feeds(lv_event_t *e)
{
    (void)e;
    pod_discover_cancel_all();
    if (home_back_scr)
        lv_scr_load(home_back_scr);
}

static void open_search_screen(lv_event_t *e)
{
    (void)e;
    refresh_search_mode_ui();
    refresh_cand_bar();
    lv_scr_load(scr_disc_search);
}

static void go_search_back(lv_event_t *e)
{
    (void)e;
    lv_scr_load(scr_disc_home);
    lv_obj_update_layout(disc_home_list);
    ui_curved_list_refresh(disc_home_list);
}

static void go_results_back(lv_event_t *e)
{
    (void)e;
    lv_obj_t *dst = results_back_scr ? results_back_scr : scr_disc_home;
    lv_scr_load(dst);
    if (dst == scr_disc_home) {
        lv_obj_update_layout(disc_home_list);
        ui_curved_list_refresh(disc_home_list);
    }
}

static void go_preview_back(lv_event_t *e)
{
    (void)e;
    pod_discover_cancel_preview();
    render_results();
    lv_scr_load(scr_disc_results);
    lv_obj_update_layout(res_list);
    ui_curved_list_refresh(res_list);
}

static void swipe_disc_home(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    go_disc_back_to_feeds(NULL);
}

static void swipe_disc_search(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    go_search_back(NULL);
}

static void swipe_disc_results(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    go_results_back(NULL);
}

static void swipe_disc_preview(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    go_preview_back(NULL);
}

/* ======================== Discovery Home ======================== */

static void chart_cat_clicked(lv_event_t *e)
{
    unsigned int idx = (unsigned int)(uintptr_t)lv_event_get_user_data(e);
    const pod_chart_cat_t *cat = pod_discover_get_chart_cat(idx);
    if (!cat)
        return;
    snprintf(last_chart_genre, sizeof(last_chart_genre), "%s", cat->genre_id);
    snprintf(last_chart_label, sizeof(last_chart_label), "%s", cat->name);
    results_back_scr = scr_disc_home;
    cur_res_page = 0;

    bool wifi_ok = false;
    app_get_wifi_state(NULL, &wifi_ok, NULL, 0, NULL, 0);
    if (!wifi_ok) {
        pod_discover_free_list(&cur_list);
        cur_list.state = POD_DISC_ERROR;
        cur_list.is_chart = true;
        snprintf(cur_list.label, sizeof(cur_list.label), "%s", cat->name);
        snprintf(cur_list.error_msg, sizeof(cur_list.error_msg), "Wi-Fi 未连接，请稍候重试");
        render_results();
        lv_scr_load(scr_disc_results);
        return;
    }

    pod_discover_request_chart(cat->genre_id, cat->name);
    pod_discover_free_list(&cur_list);
    pod_discover_copy_list(&cur_list);
    last_list_ver = pod_discover_list_version();
    render_results();
    lv_scr_load(scr_disc_results);
    lv_obj_update_layout(res_list);
    ui_curved_list_refresh(res_list);
}

static void build_disc_home(void)
{
    scr_disc_home = lv_obj_create(NULL);
    style_scr(scr_disc_home);
    lv_obj_add_event_cb(scr_disc_home, swipe_disc_home, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_disc_home, "发现播客", go_disc_back_to_feeds,
                    "搜索", open_search_screen, NULL, NULL, NULL);
    disc_home_list = make_list_box(scr_disc_home, 84, 264);

    /* Top amber-bordered search entry card */
    lv_obj_t *srow = lv_btn_create(disc_home_list);
    lv_obj_set_size(srow, 296, 48);
    lv_obj_set_style_bg_color(srow, lv_color_hex(0x231E17), 0);
    lv_obj_set_style_border_width(srow, 1, 0);
    lv_obj_set_style_border_color(srow, COL_ACCENT, 0);
    lv_obj_set_style_radius(srow, 18, 0);
    lv_obj_set_style_shadow_width(srow, 0, 0);
    lv_obj_set_style_pad_hor(srow, 14, 0);
    lv_obj_set_style_pad_column(srow, 8, 0);
    lv_obj_set_flex_flow(srow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(srow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(srow, open_search_screen, LV_EVENT_CLICKED, NULL);

    lv_obj_t *sico = lv_label_create(srow);
    lv_obj_add_flag(sico, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_label_set_text(sico, LV_SYMBOL_EDIT);
    lv_obj_set_style_text_font(sico, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(sico, COL_ACCENT, 0);

    lv_obj_t *stxt = lv_label_create(srow);
    lv_obj_add_flag(stxt, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_label_set_text(stxt, "拼音 / 英文搜索播客");
    lv_obj_set_style_text_font(stxt, font_md, 0);
    lv_obj_set_style_text_color(stxt, COL_ACCENT, 0);

    unsigned int n = pod_discover_chart_cat_count();
    for (unsigned int i = 0; i < n; ++i) {
        const pod_chart_cat_t *cat = pod_discover_get_chart_cat(i);
        lv_obj_t *row = lv_btn_create(disc_home_list);
        lv_obj_set_size(row, 296, 48);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 16, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, chart_cat_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *nm = lv_label_create(row);
        lv_obj_add_flag(nm, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_label_set_text(nm, cat->name);
        lv_obj_set_style_text_font(nm, font_md, 0);
        lv_obj_set_style_text_color(nm, COL_TEXT, 0);

        lv_obj_t *arr = lv_label_create(row);
        lv_obj_add_flag(arr, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_label_set_text(arr, LV_SYMBOL_RIGHT);
        lv_obj_set_style_text_font(arr, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(arr, COL_MUTED, 0);
    }
}

/* ======================== Search Screen (Pinyin + EN) ======================== */

static void refresh_search_mode_ui(void)
{
    if (!search_mode_btn || !search_mode_lbl)
        return;
    if (search_pinyin_mode) {
        lv_label_set_text(search_mode_lbl, "拼");
        lv_obj_set_style_bg_color(search_mode_btn, COL_ACCENT, 0);
        lv_obj_set_style_border_color(search_mode_btn, COL_ACCENT, 0);
        lv_obj_set_style_text_color(search_mode_lbl, COL_ACCENT_DARK, 0);
    } else {
        lv_label_set_text(search_mode_lbl, "EN");
        lv_obj_set_style_bg_color(search_mode_btn, lv_color_hex(0x1E3352), 0);
        lv_obj_set_style_border_color(search_mode_btn, COL_BT_BLUE, 0);
        lv_obj_set_style_text_color(search_mode_lbl, COL_BT_BLUE, 0);
    }

    bool wifi_ok = false;
    app_get_wifi_state(NULL, &wifi_ok, NULL, 0, NULL, 0);
    if (!wifi_ok) {
        set_label_if_changed(search_hint_lbl, "Wi-Fi 未连接");
        lv_obj_set_style_text_color(search_hint_lbl, COL_RED, 0);
    } else {
        set_label_if_changed(search_hint_lbl, search_pinyin_mode ? "拼音选词 · 点搜查找" : "英文数字直输");
        lv_obj_set_style_text_color(search_hint_lbl, COL_MUTED, 0);
    }
}

static void toggle_pinyin_mode(void)
{
    /* Flush any pending raw letters into search box before switching to EN */
    if (search_pinyin_mode && pinyin_buf[0] != '\0') {
        lv_textarea_add_text(search_ta, pinyin_buf);
        pinyin_buf[0] = '\0';
        cur_cand_count = 0;
        cur_cand_page = 0;
    }
    search_pinyin_mode = !search_pinyin_mode;
    refresh_search_mode_ui();
    refresh_cand_bar();
}

static void search_mode_btn_clicked(lv_event_t *e)
{
    (void)e;
    toggle_pinyin_mode();
}

static void do_submit_search(const char *override_query)
{
    char q[160];
    if (override_query && override_query[0]) {
        snprintf(q, sizeof(q), "%s", override_query);
        lv_textarea_set_text(search_ta, q);
        pinyin_buf[0] = '\0';
        cur_cand_count = 0;
        cur_cand_page = 0;
        refresh_cand_bar();
    } else {
        if (pinyin_buf[0] != '\0') {
            lv_textarea_add_text(search_ta, pinyin_buf);
            pinyin_buf[0] = '\0';
            cur_cand_count = 0;
            cur_cand_page = 0;
            refresh_cand_bar();
        }
        const char *txt = lv_textarea_get_text(search_ta);
        snprintf(q, sizeof(q), "%s", txt ? txt : "");
    }

    /* Trim leading/trailing spaces */
    size_t len = strlen(q);
    while (len > 0 && (unsigned char)q[len - 1] <= ' ')
        q[--len] = '\0';
    char *start = q;
    while (*start && (unsigned char)*start <= ' ')
        ++start;
    if (start != q)
        memmove(q, start, strlen(start) + 1);

    if (!q[0]) {
        set_label_if_changed(search_hint_lbl, "请输入关键词");
        lv_obj_set_style_text_color(search_hint_lbl, COL_ACCENT, 0);
        return;
    }

    bool wifi_ok = false;
    app_get_wifi_state(NULL, &wifi_ok, NULL, 0, NULL, 0);
    if (!wifi_ok) {
        set_label_if_changed(search_hint_lbl, "请先连接 Wi-Fi");
        lv_obj_set_style_text_color(search_hint_lbl, COL_RED, 0);
        return;
    }

    snprintf(last_search_query, sizeof(last_search_query), "%s", q);
    results_back_scr = scr_disc_search;
    cur_res_page = 0;

    pod_discover_request_search(q);
    pod_discover_free_list(&cur_list);
    pod_discover_copy_list(&cur_list);
    last_list_ver = pod_discover_list_version();
    render_results();
    lv_scr_load(scr_disc_results);
    lv_obj_update_layout(res_list);
    ui_curved_list_refresh(res_list);
}

static void search_submit_clicked(lv_event_t *e)
{
    (void)e;
    do_submit_search(NULL);
}

static void search_ta_ready(lv_event_t *e)
{
    (void)e;
    do_submit_search(NULL);
}

static void hot_chip_clicked(lv_event_t *e)
{
    unsigned int idx = (unsigned int)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= HOT_CHIP_COUNT)
        return;
    do_submit_search(k_hot_chips[idx]);
}

static void cand_clicked(lv_event_t *e)
{
    unsigned int idx = (unsigned int)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= cur_cand_count)
        return;
    char text[24];
    uint8_t consumed = cur_cands[idx].consumed;
    snprintf(text, sizeof(text), "%s", cur_cands[idx].text);

    lv_textarea_add_text(search_ta, text);
    size_t plen = strlen(pinyin_buf);
    if (consumed >= plen) {
        pinyin_buf[0] = '\0';
    } else {
        memmove(pinyin_buf, pinyin_buf + consumed, plen - consumed + 1);
    }
    cur_cand_page = 0;
    cur_cand_count = pinyin_buf[0] ? pinyin_ime_lookup(pinyin_buf, cur_cands, DISC_MAX_CANDS) : 0;
    refresh_cand_bar();
}

static void cand_page_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    unsigned int pages = cur_cand_count ? (cur_cand_count + DISC_CANDS_PER_PAGE - 1U) / DISC_CANDS_PER_PAGE : 1U;
    if (delta < 0 && cur_cand_page > 0) {
        --cur_cand_page;
        refresh_cand_bar();
    } else if (delta > 0 && cur_cand_page + 1U < pages) {
        ++cur_cand_page;
        refresh_cand_bar();
    }
}

static void refresh_cand_bar(void)
{
    if (!search_cand_bar)
        return;
    lv_obj_clean(search_cand_bar);

    if (search_pinyin_mode && pinyin_buf[0] != '\0') {
        lv_obj_t *py_lbl = lv_label_create(search_cand_bar);
        lv_obj_set_size(py_lbl, 60, 22);
        lv_label_set_long_mode(py_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(py_lbl, font_sm, 0);
        lv_obj_set_style_text_color(py_lbl, COL_ACCENT, 0);
        lv_obj_set_style_text_align(py_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(py_lbl, pinyin_buf);

        if (cur_cand_count == 0) {
            lv_obj_t *none = lv_label_create(search_cand_bar);
            lv_label_set_text(none, "无匹配");
            lv_obj_set_style_text_font(none, font_sm, 0);
            lv_obj_set_style_text_color(none, COL_MUTED, 0);
            return;
        }

        unsigned int pages = (cur_cand_count + DISC_CANDS_PER_PAGE - 1U) / DISC_CANDS_PER_PAGE;
        if (cur_cand_page >= pages)
            cur_cand_page = pages - 1U;
        unsigned int start = cur_cand_page * DISC_CANDS_PER_PAGE;
        unsigned int end = start + DISC_CANDS_PER_PAGE;
        if (end > cur_cand_count)
            end = cur_cand_count;

        if (pages > 1U) {
            lv_obj_t *pb = make_btn(search_cand_bar, LV_SYMBOL_LEFT, 24, 26, COL_CARD,
                                    &lv_font_montserrat_14, cand_page_delta, (void *)(intptr_t)(-1));
            lv_obj_clear_flag(pb, LV_OBJ_FLAG_GESTURE_BUBBLE);
            set_btn_enabled(pb, cur_cand_page > 0U);
        }

        for (unsigned int i = start; i < end; ++i) {
            lv_obj_t *cb = lv_btn_create(search_cand_bar);
            lv_obj_clear_flag(cb, LV_OBJ_FLAG_GESTURE_BUBBLE);
            lv_obj_set_size(cb, LV_SIZE_CONTENT, 26);
            lv_obj_set_style_min_width(cb, 32, 0);
            lv_obj_set_style_radius(cb, 10, 0);
            lv_obj_set_style_bg_color(cb, (i == 0) ? lv_color_hex(0x2F261A) : COL_CARD, 0);
            lv_obj_set_style_border_width(cb, 1, 0);
            lv_obj_set_style_border_color(cb, (i == 0) ? COL_ACCENT : COL_BORDER, 0);
            lv_obj_set_style_shadow_width(cb, 0, 0);
            lv_obj_set_style_pad_hor(cb, 7, 0);
            lv_obj_set_style_pad_ver(cb, 0, 0);
            lv_obj_add_event_cb(cb, cand_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

            lv_obj_t *cl = lv_label_create(cb);
            lv_obj_add_flag(cl, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_label_set_text(cl, cur_cands[i].text);
            lv_obj_set_style_text_font(cl, font_sm, 0);
            lv_obj_set_style_text_color(cl, (i == 0) ? COL_ACCENT : COL_TEXT, 0);
            lv_obj_center(cl);
        }

        if (pages > 1U) {
            lv_obj_t *nb = make_btn(search_cand_bar, LV_SYMBOL_RIGHT, 24, 26, COL_CARD,
                                    &lv_font_montserrat_14, cand_page_delta, (void *)(intptr_t)1);
            lv_obj_clear_flag(nb, LV_OBJ_FLAG_GESTURE_BUBBLE);
            set_btn_enabled(nb, cur_cand_page + 1U < pages);
        }
        return;
    }

    /* Quick hot search chips when no active pinyin composition */
    for (unsigned int i = 0; i < HOT_CHIP_COUNT; ++i) {
        lv_obj_t *hb = lv_btn_create(search_cand_bar);
        lv_obj_clear_flag(hb, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_set_size(hb, LV_SIZE_CONTENT, 26);
        lv_obj_set_style_radius(hb, 13, 0);
        lv_obj_set_style_bg_color(hb, COL_CARD, 0);
        lv_obj_set_style_border_width(hb, 1, 0);
        lv_obj_set_style_border_color(hb, COL_BORDER, 0);
        lv_obj_set_style_shadow_width(hb, 0, 0);
        lv_obj_set_style_pad_hor(hb, 10, 0);
        lv_obj_set_style_pad_ver(hb, 0, 0);
        lv_obj_add_event_cb(hb, hot_chip_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *hl = lv_label_create(hb);
        lv_obj_add_flag(hl, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_label_set_text(hl, k_hot_chips[i]);
        lv_obj_set_style_text_font(hl, font_sm, 0);
        lv_obj_set_style_text_color(hl, COL_TEXT, 0);
        lv_obj_center(hl);
    }
}

static void apply_kb_map(bool sym)
{
    search_sym_mode = sym;
    if (sym) {
        lv_btnmatrix_set_map(search_kb, (const char **)k_kb_sym);
        lv_btnmatrix_set_ctrl_map(search_kb, k_kb_sym_ctrl);
    } else {
        lv_btnmatrix_set_map(search_kb, (const char **)k_kb_alpha);
        lv_btnmatrix_set_ctrl_map(search_kb, k_kb_alpha_ctrl);
    }
}

static void search_kb_event(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    uint16_t id = lv_btnmatrix_get_selected_btn(obj);
    if (id == LV_BTNMATRIX_BTN_NONE)
        return;
    const char *txt = lv_btnmatrix_get_btn_text(obj, id);
    if (!txt || !txt[0] || strcmp(txt, " ") == 0)
        return;

    if (strcmp(txt, "中/E") == 0) {
        toggle_pinyin_mode();
        return;
    }
    if (strcmp(txt, "123") == 0) {
        if (pinyin_buf[0] != '\0') {
            lv_textarea_add_text(search_ta, pinyin_buf);
            pinyin_buf[0] = '\0';
            cur_cand_count = 0;
            cur_cand_page = 0;
            refresh_cand_bar();
        }
        apply_kb_map(true);
        return;
    }
    if (strcmp(txt, "abc") == 0) {
        apply_kb_map(false);
        return;
    }
    if (strcmp(txt, "搜索") == 0) {
        do_submit_search(NULL);
        return;
    }
    if (strcmp(txt, "清") == 0) {
        pinyin_buf[0] = '\0';
        cur_cand_count = 0;
        cur_cand_page = 0;
        lv_textarea_set_text(search_ta, "");
        refresh_cand_bar();
        return;
    }
    if (strcmp(txt, "删") == 0) {
        size_t plen = strlen(pinyin_buf);
        if (plen > 0) {
            pinyin_buf[plen - 1] = '\0';
            cur_cand_page = 0;
            cur_cand_count = pinyin_buf[0] ? pinyin_ime_lookup(pinyin_buf, cur_cands, DISC_MAX_CANDS) : 0;
            refresh_cand_bar();
        } else {
            lv_textarea_del_char(search_ta);
        }
        return;
    }
    if (strcmp(txt, "空格") == 0) {
        if (search_pinyin_mode && cur_cand_count > 0) {
            /* Space commits top candidate, like desktop Pinyin IME */
            char first_txt[24];
            uint8_t consumed = cur_cands[0].consumed;
            snprintf(first_txt, sizeof(first_txt), "%s", cur_cands[0].text);
            lv_textarea_add_text(search_ta, first_txt);
            size_t plen = strlen(pinyin_buf);
            if (consumed >= plen)
                pinyin_buf[0] = '\0';
            else
                memmove(pinyin_buf, pinyin_buf + consumed, plen - consumed + 1);
            cur_cand_page = 0;
            cur_cand_count = pinyin_buf[0] ? pinyin_ime_lookup(pinyin_buf, cur_cands, DISC_MAX_CANDS) : 0;
            refresh_cand_bar();
        } else {
            lv_textarea_add_char(search_ta, ' ');
        }
        return;
    }

    /* Single ASCII letter / digit / symbol */
    if (strlen(txt) == 1) {
        char ch = txt[0];
        if (search_pinyin_mode && !search_sym_mode && ch >= 'a' && ch <= 'z') {
            size_t plen = strlen(pinyin_buf);
            if (plen + 1 < sizeof(pinyin_buf) - 1) {
                pinyin_buf[plen] = ch;
                pinyin_buf[plen + 1] = '\0';
                cur_cand_page = 0;
                cur_cand_count = pinyin_ime_lookup(pinyin_buf, cur_cands, DISC_MAX_CANDS);
                refresh_cand_bar();
            }
        } else {
            if (pinyin_buf[0] != '\0') {
                lv_textarea_add_text(search_ta, pinyin_buf);
                pinyin_buf[0] = '\0';
                cur_cand_count = 0;
                cur_cand_page = 0;
                refresh_cand_bar();
            }
            lv_textarea_add_char(search_ta, (uint32_t)(unsigned char)ch);
        }
    }
}

static void build_disc_search(void)
{
    scr_disc_search = lv_obj_create(NULL);
    style_scr(scr_disc_search);
    lv_obj_add_event_cb(scr_disc_search, swipe_disc_search, LV_EVENT_GESTURE, NULL);

    lv_obj_t *bk = make_round_btn(scr_disc_search, LV_SYMBOL_LEFT, 36, COL_CARD, COL_BORDER,
                                  &lv_font_montserrat_14, go_search_back, NULL);
    lv_obj_set_ext_click_area(bk, 6);
    lv_obj_align(bk, LV_ALIGN_TOP_MID, -82, 36);

    lv_obj_t *t = lv_label_create(scr_disc_search);
    lv_label_set_text(t, "搜索播客");
    lv_obj_set_style_text_font(t, font_md, 0);
    lv_obj_set_style_text_color(t, COL_TEXT, 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 44);

    search_mode_btn = make_btn(scr_disc_search, "拼", 44, 30, COL_ACCENT, font_sm,
                               search_mode_btn_clicked, NULL);
    lv_obj_set_style_radius(search_mode_btn, 15, 0);
    lv_obj_set_style_border_width(search_mode_btn, 1, 0);
    lv_obj_set_style_border_color(search_mode_btn, COL_ACCENT, 0);
    search_mode_lbl = lv_obj_get_child(search_mode_btn, 0);
    lv_obj_align(search_mode_btn, LV_ALIGN_TOP_MID, 78, 39);

    /* Input row */
    lv_obj_t *in_row = lv_obj_create(scr_disc_search);
    lv_obj_clear_flag(in_row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_size(in_row, 260, 34);
    lv_obj_align(in_row, LV_ALIGN_TOP_MID, 0, 74);
    lv_obj_set_style_bg_opa(in_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(in_row, 0, 0);
    lv_obj_set_style_pad_all(in_row, 0, 0);
    lv_obj_set_style_pad_column(in_row, 6, 0);
    lv_obj_set_flex_flow(in_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(in_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    search_ta = lv_textarea_create(in_row);
    lv_obj_set_size(search_ta, 204, 32);
    lv_textarea_set_one_line(search_ta, true);
    lv_textarea_set_max_length(search_ta, 48);
    lv_textarea_set_placeholder_text(search_ta, "输入关键词");
    lv_obj_set_style_radius(search_ta, 16, 0);
    lv_obj_set_style_bg_color(search_ta, COL_PANEL, 0);
    lv_obj_set_style_border_width(search_ta, 1, 0);
    lv_obj_set_style_border_color(search_ta, COL_BORDER, 0);
    lv_obj_set_style_text_color(search_ta, COL_TEXT, 0);
    lv_obj_set_style_text_font(search_ta, font_sm, 0);
    lv_obj_set_style_text_font(search_ta, font_sm, LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_pad_hor(search_ta, 12, 0);
    lv_obj_set_style_pad_ver(search_ta, 5, 0);
    lv_obj_clear_flag(search_ta, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(search_ta, search_ta_ready, LV_EVENT_READY, NULL);

    lv_obj_t *go_b = make_btn(in_row, "搜", 48, 32, COL_ACCENT, font_sm, search_submit_clicked, NULL);
    lv_obj_set_style_text_color(lv_obj_get_child(go_b, 0), COL_ACCENT_DARK, 0);

    /* Candidate / hot-chip bar */
    search_cand_bar = lv_obj_create(scr_disc_search);
    lv_obj_clear_flag(search_cand_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_size(search_cand_bar, 304, 30);
    lv_obj_align(search_cand_bar, LV_ALIGN_TOP_MID, 0, 112);
    lv_obj_set_style_bg_opa(search_cand_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(search_cand_bar, 0, 0);
    lv_obj_set_style_pad_all(search_cand_bar, 0, 0);
    lv_obj_set_style_pad_column(search_cand_bar, 4, 0);
    lv_obj_set_flex_flow(search_cand_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(search_cand_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* Circular trapezoid btnmatrix keyboard */
    search_kb = lv_btnmatrix_create(scr_disc_search);
    lv_obj_set_size(search_kb, 304, 146);
    lv_obj_align(search_kb, LV_ALIGN_TOP_MID, 0, 146);
    lv_obj_clear_flag(search_kb, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_opa(search_kb, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(search_kb, 0, 0);
    lv_obj_set_style_pad_all(search_kb, 2, 0);
    lv_obj_set_style_pad_row(search_kb, 4, 0);
    lv_obj_set_style_pad_column(search_kb, 3, 0);
    lv_obj_set_style_bg_color(search_kb, lv_color_hex(0x222A3D), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(search_kb, COL_ACCENT, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(search_kb, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_text_color(search_kb, COL_ACCENT_DARK, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_font(search_kb, font_sm, LV_PART_ITEMS);
    lv_obj_set_style_radius(search_kb, 8, LV_PART_ITEMS);
    lv_obj_set_style_border_width(search_kb, 0, LV_PART_ITEMS);
    apply_kb_map(false);
    lv_obj_add_event_cb(search_kb, search_kb_event, LV_EVENT_VALUE_CHANGED, NULL);

    search_hint_lbl = lv_label_create(scr_disc_search);
    lv_obj_set_size(search_hint_lbl, 200, 20);
    lv_label_set_long_mode(search_hint_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(search_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(search_hint_lbl, font_sm, 0);
    lv_obj_set_style_text_color(search_hint_lbl, COL_MUTED, 0);
    lv_obj_align(search_hint_lbl, LV_ALIGN_TOP_MID, 0, 298);
    refresh_search_mode_ui();
    refresh_cand_bar();
}

/* ======================== Results Screen ======================== */

static void res_right_clicked(lv_event_t *e)
{
    (void)e;
    if (cur_list.is_chart) {
        open_search_screen(NULL);
    } else if (last_search_query[0]) {
        cur_res_page = 0;
        pod_discover_request_search(last_search_query);
    }
}

static void res_retry_clicked(lv_event_t *e)
{
    (void)e;
    bool wifi_ok = false;
    app_get_wifi_state(NULL, &wifi_ok, NULL, 0, NULL, 0);
    if (!wifi_ok) {
        cur_list.state = POD_DISC_ERROR;
        snprintf(cur_list.error_msg, sizeof(cur_list.error_msg), "Wi-Fi 未连接，请稍候重试");
        render_results();
        return;
    }
    cur_res_page = 0;
    if (cur_list.is_chart)
        pod_discover_request_chart(last_chart_genre, last_chart_label);
    else if (last_search_query[0])
        pod_discover_request_search(last_search_query);
}

static void res_prev_page(lv_event_t *e)
{
    (void)e;
    if (cur_res_page > 0) {
        --cur_res_page;
        render_results();
    }
}

static void res_next_page(lv_event_t *e)
{
    (void)e;
    unsigned int total_pages = cur_list.count ? (cur_list.count + DISC_PAGE_SIZE - 1U) / DISC_PAGE_SIZE : 1U;
    if (cur_res_page + 1U < total_pages) {
        ++cur_res_page;
        render_results();
    }
}

static void res_item_clicked(lv_event_t *e)
{
    unsigned int idx = (unsigned int)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= cur_list.count || !cur_list.items)
        return;
    last_pv_item = cur_list.items[idx];
    cur_pv_page = 0;
    pod_discover_request_preview(&last_pv_item);
    pod_discover_free_preview(&cur_pv);
    pod_discover_copy_preview(&cur_pv);
    last_pv_ver = pod_discover_preview_version();
    render_preview();
    lv_scr_load(scr_disc_preview);
    lv_obj_update_layout(pv_list);
    ui_curved_list_refresh(pv_list);
}

static void render_results(void)
{
    if (!res_list)
        return;
    lv_obj_clean(res_list);
    lv_obj_scroll_to_y(res_list, 0, LV_ANIM_OFF);

    set_label_if_changed(res_title_lbl, cur_list.label[0] ? cur_list.label : "发现结果");
    set_label_if_changed(res_right_lbl, cur_list.is_chart ? "搜索" : "刷新");

    if (cur_list.state == POD_DISC_LOADING) {
        lv_obj_add_flag(res_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(res_list, 264);
        lv_obj_t *l = lv_label_create(res_list);
        lv_label_set_text(l, "正在联网加载...");
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_ACCENT, 0);
        return;
    }

    if (cur_list.state == POD_DISC_ERROR) {
        lv_obj_add_flag(res_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(res_list, 264);
        lv_obj_t *l = lv_label_create(res_list);
        lv_label_set_text(l, cur_list.error_msg[0] ? cur_list.error_msg : "加载失败");
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_RED, 0);
        lv_obj_t *rb = make_btn(res_list, "重试", 96, 36, COL_ACCENT, font_sm, res_retry_clicked, NULL);
        lv_obj_set_style_text_color(lv_obj_get_child(rb, 0), COL_ACCENT_DARK, 0);
        return;
    }

    if (cur_list.count == 0 || !cur_list.items) {
        lv_obj_add_flag(res_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(res_list, 264);
        lv_obj_t *l = lv_label_create(res_list);
        lv_label_set_text(l, "未找到相关播客");
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        return;
    }

    unsigned int total_pages = (cur_list.count + DISC_PAGE_SIZE - 1U) / DISC_PAGE_SIZE;
    if (cur_res_page >= total_pages)
        cur_res_page = total_pages - 1U;
    unsigned int start = cur_res_page * DISC_PAGE_SIZE;
    unsigned int end = start + DISC_PAGE_SIZE;
    if (end > cur_list.count)
        end = cur_list.count;

    if (total_pages > 1U) {
        lv_obj_set_height(res_list, 206);
        lv_obj_set_style_pad_bottom(res_list, 10, 0);
        lv_obj_clear_flag(res_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(res_page_lbl, "%u/%u", cur_res_page + 1U, total_pages);
        set_btn_enabled(res_prev_btn, cur_res_page > 0U);
        set_btn_enabled(res_next_btn, cur_res_page + 1U < total_pages);
    } else {
        lv_obj_add_flag(res_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(res_list, 264);
        lv_obj_set_style_pad_bottom(res_list, 44, 0);
    }

    lv_coord_t lh_md = lv_font_get_line_height(font_md);
    lv_coord_t lh_sm = lv_font_get_line_height(font_sm);

    for (unsigned int i = start; i < end; ++i) {
        const pod_discover_item_t *it = &cur_list.items[i];
        bool subscribed = backend_has_podcast(it->feed_url, it->title);

        lv_obj_t *row = lv_btn_create(res_list);
        lv_obj_set_size(row, 296, 56);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, subscribed ? lv_color_hex(0x2B593F) : COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_ver(row, 5, 0);
        lv_obj_set_style_pad_row(row, 2, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_add_event_cb(row, res_item_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *top = lv_obj_create(row);
        lv_obj_clear_flag(top, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(top, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_size(top, lv_pct(100), lh_md + 2);
        lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(top, 0, 0);
        lv_obj_set_style_pad_all(top, 0, 0);
        lv_obj_set_style_pad_column(top, 6, 0);
        lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        if (cur_list.is_chart) {
            lv_obj_t *rk = lv_label_create(top);
            lv_obj_add_flag(rk, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_label_set_text_fmt(rk, "#%u", i + 1U);
            lv_obj_set_style_text_font(rk, font_sm, 0);
            lv_obj_set_style_text_color(rk, (i < 3U) ? COL_ACCENT : COL_MUTED, 0);
        }

        lv_obj_t *tl = lv_label_create(top);
        lv_obj_add_flag(tl, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_flex_grow(tl, 1);
        lv_obj_set_height(tl, lh_md + 2);
        lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(tl, font_md, 0);
        lv_obj_set_style_text_color(tl, COL_TEXT, 0);
        lv_label_set_text(tl, it->title);

        if (subscribed) {
            lv_obj_t *sb = lv_label_create(top);
            lv_obj_add_flag(sb, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_label_set_text(sb, "已订");
            lv_obj_set_style_text_font(sb, font_sm, 0);
            lv_obj_set_style_text_color(sb, COL_GREEN, 0);
        } else {
            lv_obj_t *ar = lv_label_create(top);
            lv_obj_add_flag(ar, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_label_set_text(ar, LV_SYMBOL_RIGHT);
            lv_obj_set_style_text_font(ar, &lv_font_montserrat_14, 0);
            lv_obj_set_style_text_color(ar, COL_MUTED, 0);
        }

        char meta_buf[128];
        if (it->author[0] && it->genre[0])
            snprintf(meta_buf, sizeof(meta_buf), "%s · %s", it->author, it->genre);
        else if (it->author[0])
            snprintf(meta_buf, sizeof(meta_buf), "%s", it->author);
        else if (it->genre[0])
            snprintf(meta_buf, sizeof(meta_buf), "%s", it->genre);
        else
            snprintf(meta_buf, sizeof(meta_buf), "点击预览单集");

        lv_obj_t *ml = lv_label_create(row);
        lv_obj_add_flag(ml, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_size(ml, lv_pct(100), lh_sm + 2);
        lv_label_set_long_mode(ml, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(ml, font_sm, 0);
        lv_obj_set_style_text_color(ml, COL_MUTED, 0);
        lv_label_set_text(ml, meta_buf);
    }

    lv_obj_update_layout(res_list);
    ui_curved_list_refresh(res_list);
}

static void build_disc_results(void)
{
    scr_disc_results = lv_obj_create(NULL);
    style_scr(scr_disc_results);
    lv_obj_add_event_cb(scr_disc_results, swipe_disc_results, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_disc_results, "发现结果", go_results_back,
                    "搜索", res_right_clicked, &res_title_lbl, NULL, &res_right_lbl);
    res_list = make_list_box(scr_disc_results, 84, 206);
    res_pager_bar = make_pager_bar(scr_disc_results, res_prev_page, res_next_page,
                                   &res_prev_btn, &res_page_lbl, &res_next_btn);
}

/* ======================== Preview Screen ======================== */

static void confirm_unsub_cb(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_current_target(e);
    uint16_t sel = lv_msgbox_get_active_btn(m);
    if (sel == LV_BTNMATRIX_BTN_NONE)
        return;
    lv_msgbox_close_async(m);
    if (sel == 1 && pending_unsub_url[0]) {
        (void)backend_request_unsubscribe_podcast(pending_unsub_url);
        pending_unsub_url[0] = '\0';
        last_ep_ver = backend_episodes_version();
        render_preview();
    }
}

static void pv_sub_clicked(lv_event_t *e)
{
    (void)e;
    if (!cur_pv.meta.feed_url[0])
        return;

    if (backend_has_podcast(cur_pv.meta.feed_url, cur_pv.meta.title)) {
        snprintf(pending_unsub_url, sizeof(pending_unsub_url), "%s", cur_pv.meta.feed_url);
        static const char *btns[] = {"取消", "退订", ""};
        lv_obj_t *m = lv_msgbox_create(NULL, "取消订阅", cur_pv.meta.title, btns, false);
        style_modal(m);
        lv_obj_add_event_cb(m, confirm_unsub_cb, LV_EVENT_VALUE_CHANGED, NULL);
        return;
    }

    if (backend_feed_count() >= MAX_POD_FEEDS) {
        show_info_modal("订阅已满", "最多支持订阅 64 个播客，请先退订部分节目");
        return;
    }

    char id_copy[64];
    snprintf(id_copy, sizeof(id_copy), "%s", cur_pv.meta.itunes_id);
    bool ok = backend_request_subscribe_podcast(id_copy, cur_pv.meta.title, cur_pv.meta.feed_url,
                                                cur_pv.eps, cur_pv.ep_count);
    last_ep_ver = backend_episodes_version();
    if (ok) {
        render_preview();
        show_info_modal("已订阅", cur_pv.meta.title);
    } else {
        show_info_modal("订阅失败", "无法写入订阅列表，请稍后重试");
    }
}

static void pv_retry_clicked(lv_event_t *e)
{
    (void)e;
    cur_pv_page = 0;
    pod_discover_request_preview(&last_pv_item);
}

static void pv_prev_page(lv_event_t *e)
{
    (void)e;
    if (cur_pv_page > 0) {
        --cur_pv_page;
        render_preview();
    }
}

static void pv_next_page(lv_event_t *e)
{
    (void)e;
    unsigned int total_pages = cur_pv.ep_count ? (cur_pv.ep_count + DISC_PV_EP_PAGE_SIZE - 1U) / DISC_PV_EP_PAGE_SIZE : 1U;
    if (cur_pv_page + 1U < total_pages) {
        ++cur_pv_page;
        render_preview();
    }
}

static void pv_ep_clicked(lv_event_t *e)
{
    unsigned int idx = (unsigned int)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= cur_pv.ep_count || !cur_pv.eps)
        return;
    char title[160];
    char url[512];
    char feed[96];
    snprintf(title, sizeof(title), "%s", cur_pv.eps[idx].title);
    snprintf(url, sizeof(url), "%s", cur_pv.eps[idx].url);
    snprintf(feed, sizeof(feed), "%s", cur_pv.meta.title[0] ? cur_pv.meta.title : "播客预览");

    player_set_connecting_hint("podcast", title, feed);
    backend_request_play("podcast", title, url, feed);
    ui_open_nowplaying_from(scr_disc_preview);
}

static void refresh_pv_sub_btn(void)
{
    if (!pv_sub_btn || !pv_sub_lbl)
        return;
    if (!cur_pv.meta.feed_url[0]) {
        set_btn_enabled(pv_sub_btn, false);
        set_label_if_changed(pv_sub_lbl, "加载中");
        lv_obj_set_style_bg_color(pv_sub_btn, COL_CARD, 0);
        lv_obj_set_style_border_color(pv_sub_btn, COL_BORDER, 0);
        lv_obj_set_style_text_color(pv_sub_lbl, COL_MUTED, 0);
    } else if (backend_has_podcast(cur_pv.meta.feed_url, cur_pv.meta.title)) {
        set_btn_enabled(pv_sub_btn, true);
        set_label_if_changed(pv_sub_lbl, "已订阅");
        lv_obj_set_style_bg_color(pv_sub_btn, lv_color_hex(0x162A22), 0);
        lv_obj_set_style_border_color(pv_sub_btn, COL_GREEN, 0);
        lv_obj_set_style_text_color(pv_sub_lbl, COL_GREEN, 0);
    } else {
        set_btn_enabled(pv_sub_btn, true);
        set_label_if_changed(pv_sub_lbl, "+订阅");
        lv_obj_set_style_bg_color(pv_sub_btn, COL_ACCENT, 0);
        lv_obj_set_style_border_color(pv_sub_btn, COL_ACCENT, 0);
        lv_obj_set_style_text_color(pv_sub_lbl, COL_ACCENT_DARK, 0);
    }
}

static void render_preview(void)
{
    if (!pv_list)
        return;
    lv_obj_clean(pv_list);
    lv_obj_scroll_to_y(pv_list, 0, LV_ANIM_OFF);

    set_label_if_changed(pv_title_lbl, cur_pv.meta.title[0] ? cur_pv.meta.title : "播客预览");
    refresh_pv_sub_btn();

    if (cur_pv.state == POD_DISC_LOADING) {
        lv_obj_add_flag(pv_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(pv_list, 264);
        lv_obj_t *l = lv_label_create(pv_list);
        lv_label_set_text(l, "正在解析单集列表...");
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_ACCENT, 0);
        return;
    }

    if (cur_pv.state == POD_DISC_ERROR) {
        lv_obj_add_flag(pv_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(pv_list, 264);
        lv_obj_t *l = lv_label_create(pv_list);
        lv_label_set_text(l, cur_pv.error_msg[0] ? cur_pv.error_msg : "预览失败");
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_RED, 0);
        lv_obj_t *rb = make_btn(pv_list, "重试", 96, 36, COL_ACCENT, font_sm, pv_retry_clicked, NULL);
        lv_obj_set_style_text_color(lv_obj_get_child(rb, 0), COL_ACCENT_DARK, 0);
        return;
    }

    if (cur_pv.ep_count == 0 || !cur_pv.eps) {
        lv_obj_add_flag(pv_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(pv_list, 264);
        lv_obj_t *l = lv_label_create(pv_list);
        lv_label_set_text(l, "暂无可播单集");
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        return;
    }

    unsigned int total_pages = (cur_pv.ep_count + DISC_PV_EP_PAGE_SIZE - 1U) / DISC_PV_EP_PAGE_SIZE;
    if (cur_pv_page >= total_pages)
        cur_pv_page = total_pages - 1U;
    unsigned int start = cur_pv_page * DISC_PV_EP_PAGE_SIZE;
    unsigned int end = start + DISC_PV_EP_PAGE_SIZE;
    if (end > cur_pv.ep_count)
        end = cur_pv.ep_count;

    if (total_pages > 1U) {
        lv_obj_set_height(pv_list, 206);
        lv_obj_set_style_pad_bottom(pv_list, 10, 0);
        lv_obj_clear_flag(pv_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(pv_page_lbl, "%u/%u", cur_pv_page + 1U, total_pages);
        set_btn_enabled(pv_prev_btn, cur_pv_page > 0U);
        set_btn_enabled(pv_next_btn, cur_pv_page + 1U < total_pages);
    } else {
        lv_obj_add_flag(pv_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(pv_list, 264);
        lv_obj_set_style_pad_bottom(pv_list, 44, 0);
    }

    lv_coord_t lh_sm = lv_font_get_line_height(font_sm);
    lv_coord_t title_h = 2 * lh_sm + 2;

    for (unsigned int i = start; i < end; ++i) {
        const pod_ep_t *ep = &cur_pv.eps[i];
        lv_obj_t *row = lv_btn_create(pv_list);
        lv_obj_set_size(row, 296, title_h + 12);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 12, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_style_pad_column(row, 8, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, pv_ep_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *tl = lv_label_create(row);
        lv_obj_add_flag(tl, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_flex_grow(tl, 1);
        lv_obj_set_height(tl, title_h);
        lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(tl, font_sm, 0);
        lv_obj_set_style_text_line_space(tl, 1, 0);
        lv_obj_set_style_text_color(tl, COL_TEXT, 0);
        lv_label_set_text(tl, ep->title);

        if (ep->duration_sec > 0) {
            char dbuf[16];
            fmt_mmss(ep->duration_sec, dbuf, sizeof(dbuf));
            lv_obj_t *dl = lv_label_create(row);
            lv_obj_add_flag(dl, LV_OBJ_FLAG_EVENT_BUBBLE);
            lv_label_set_text(dl, dbuf);
            lv_obj_set_style_text_font(dl, font_sm, 0);
            lv_obj_set_style_text_color(dl, COL_MUTED, 0);
        }
    }

    lv_obj_update_layout(pv_list);
    ui_curved_list_refresh(pv_list);
}

static void build_disc_preview(void)
{
    scr_disc_preview = lv_obj_create(NULL);
    style_scr(scr_disc_preview);
    lv_obj_add_event_cb(scr_disc_preview, swipe_disc_preview, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_disc_preview, "播客预览", go_preview_back,
                    "+订阅", pv_sub_clicked, &pv_title_lbl, &pv_sub_btn, &pv_sub_lbl);
    pv_list = make_list_box(scr_disc_preview, 84, 206);
    pv_pager_bar = make_pager_bar(scr_disc_preview, pv_prev_page, pv_next_page,
                                  &pv_prev_btn, &pv_page_lbl, &pv_next_btn);
}

/* ======================== Public API ======================== */

void discover_ui_init(const lv_font_t *f_sm, const lv_font_t *f_md, const lv_font_t *f_lg)
{
    font_sm = f_sm ? f_sm : &lv_font_montserrat_14;
    font_md = f_md ? f_md : &lv_font_montserrat_14;
    font_lg = f_lg ? f_lg : &lv_font_montserrat_20;

    build_disc_home();
    build_disc_search();
    build_disc_results();
    build_disc_preview();

    last_list_ver = pod_discover_list_version();
    last_pv_ver = pod_discover_preview_version();
    last_ep_ver = backend_episodes_version();
}

void discover_ui_open(lv_obj_t *back_screen)
{
    home_back_scr = back_screen;
    results_back_scr = scr_disc_home;
    lv_scr_load(scr_disc_home);
    lv_obj_update_layout(disc_home_list);
    ui_curved_list_refresh(disc_home_list);
}

void discover_ui_poll(void)
{
    lv_obj_t *act = lv_scr_act();
    unsigned int lver = pod_discover_list_version();
    unsigned int pver = pod_discover_preview_version();
    unsigned int ever = backend_episodes_version();

    bool list_changed = (lver != last_list_ver);
    bool pv_changed = (pver != last_pv_ver);
    bool ep_changed = (ever != last_ep_ver);

    if (list_changed) {
        last_list_ver = lver;
        pod_discover_free_list(&cur_list);
        pod_discover_copy_list(&cur_list);
        if (act == scr_disc_results)
            render_results();
    } else if (ep_changed && act == scr_disc_results) {
        render_results();
    }

    if (pv_changed) {
        last_pv_ver = pver;
        pod_discover_free_preview(&cur_pv);
        pod_discover_copy_preview(&cur_pv);
        if (act == scr_disc_preview)
            render_preview();
    } else if (ep_changed && act == scr_disc_preview) {
        refresh_pv_sub_btn();
    }

    if (ep_changed)
        last_ep_ver = ever;

    if (act == scr_disc_search) {
        static bool last_wifi;
        bool wifi_ok = false;
        app_get_wifi_state(NULL, &wifi_ok, NULL, 0, NULL, 0);
        if (wifi_ok != last_wifi) {
            last_wifi = wifi_ok;
            refresh_search_mode_ui();
        }
    }
}

void discover_ui_destroy(void)
{
    pod_discover_free_list(&cur_list);
    pod_discover_free_preview(&cur_pv);
}
