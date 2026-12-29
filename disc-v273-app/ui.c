#include "ui.h"

#include "app.h"
#include "backend.h"
#include "disc_hw.h"
#include "discover_ui.h"
#include "dsee_stage.h"
#include "player.h"
#include "status_bar.h"
#include "version.h"
#include "wireless.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FONT_PATH "/usr/project/config/fonts/SourceHanSans-Regular.ttc"
#define VOLUME_POPUP_MS 1800U
#define VOL_ARC_TIMEOUT_MS 3500U
#define CURVED_SAFE_R 172U
#define EP_PAGE_SIZE 6U
#define FEED_PAGE_SIZE 6U
#define PL_PAGE_SIZE 6U
#define RST_PAGE_SIZE 8U
#define DL_PAGE_SIZE 6U

static const lv_font_t *font_sm;
static const lv_font_t *font_md;
static const lv_font_t *font_lg;
static lv_ft_info_t ft_sm, ft_md, ft_lg;
static bool ft_sm_ok, ft_md_ok, ft_lg_ok;

/* Colors - Plan B Vinyl Dial (Amber Gold) */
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

/* 16x16 anti-aliased alpha-8 heart icons (recolored per state) */
static const uint8_t k_heart_filled_map[16 * 16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x18, 0x83, 0xB7, 0x8B, 0x20, 0x20, 0x8B, 0xB7, 0x83, 0x18, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x24, 0xE7, 0xFF, 0xFF, 0xFF, 0xEF, 0xEF, 0xFF, 0xFF, 0xFF, 0xE7, 0x24, 0x00, 0x00,
    0x00, 0x00, 0xB7, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xB7, 0x00, 0x00,
    0x00, 0x10, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x10, 0x00,
    0x00, 0x20, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x00,
    0x00, 0x0C, 0xFB, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFB, 0x0C, 0x00,
    0x00, 0x00, 0xAB, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xAB, 0x00, 0x00,
    0x00, 0x00, 0x18, 0xDF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xDF, 0x18, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x28, 0xEB, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xEB, 0x28, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x3C, 0xF3, 0xFF, 0xFF, 0xFF, 0xFF, 0xF3, 0x3C, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x54, 0xFB, 0xFF, 0xFF, 0xFB, 0x54, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6C, 0xFF, 0xFF, 0x6C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x87, 0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t k_heart_outline_map[16 * 16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x18, 0x83, 0xB7, 0x8B, 0x20, 0x20, 0x8B, 0xB7, 0x83, 0x18, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x24, 0xE7, 0xFF, 0xFF, 0xFF, 0xEF, 0xEF, 0xFF, 0xFF, 0xFF, 0xE7, 0x24, 0x00, 0x00,
    0x00, 0x00, 0xB7, 0xFF, 0xDF, 0x87, 0xD3, 0xFF, 0xFF, 0xD3, 0x87, 0xDF, 0xFF, 0xB7, 0x00, 0x00,
    0x00, 0x10, 0xFF, 0xF7, 0x1C, 0x00, 0x0C, 0x8F, 0x8F, 0x0C, 0x00, 0x1C, 0xF7, 0xFF, 0x10, 0x00,
    0x00, 0x20, 0xFF, 0xDF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xDF, 0xFF, 0x20, 0x00,
    0x00, 0x0C, 0xFB, 0xFB, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24, 0xFB, 0xFB, 0x0C, 0x00,
    0x00, 0x00, 0xAB, 0xFF, 0xD7, 0x18, 0x00, 0x00, 0x00, 0x00, 0x18, 0xD7, 0xFF, 0xAB, 0x00, 0x00,
    0x00, 0x00, 0x18, 0xDF, 0xFF, 0xC3, 0x0C, 0x00, 0x00, 0x0C, 0xC3, 0xFF, 0xDF, 0x18, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x28, 0xEB, 0xFF, 0xAF, 0x04, 0x04, 0xAF, 0xFF, 0xEB, 0x28, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x3C, 0xF3, 0xFF, 0x97, 0x97, 0xFF, 0xF3, 0x3C, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x54, 0xFB, 0xFF, 0xFF, 0xFB, 0x54, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6C, 0xFF, 0xFF, 0x6C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x87, 0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const lv_img_dsc_t k_heart_filled_img = {
    .header.cf = LV_IMG_CF_ALPHA_8BIT,
    .header.always_zero = 0,
    .header.reserved = 0,
    .header.w = 16,
    .header.h = 16,
    .data_size = sizeof(k_heart_filled_map),
    .data = k_heart_filled_map,
};

static const lv_img_dsc_t k_heart_outline_img = {
    .header.cf = LV_IMG_CF_ALPHA_8BIT,
    .header.always_zero = 0,
    .header.reserved = 0,
    .header.w = 16,
    .header.h = 16,
    .data_size = sizeof(k_heart_outline_map),
    .data = k_heart_outline_map,
};

/* Screens */
static lv_obj_t *scr_home;
static lv_obj_t *scr_np;
static lv_obj_t *scr_feeds;
static lv_obj_t *scr_eps;
static lv_obj_t *scr_playlist;
static lv_obj_t *scr_rcats;
static lv_obj_t *scr_rstations;
static lv_obj_t *scr_downloads;
static lv_obj_t *scr_dl_status;
static lv_obj_t *scr_settings;
static lv_obj_t *scr_poweroff;

/* Poweroff animation widgets */
static lv_obj_t *po_arc;
static lv_obj_t *po_icon_bg;
static lv_obj_t *po_title_lbl;
static lv_obj_t *po_sub_lbl;

/* Home widgets */
static lv_obj_t *home_disc_dot;
static lv_obj_t *home_np_title;
static lv_obj_t *home_np_sub;
static lv_obj_t *home_play_lbl;
static lv_obj_t *home_dl_badge;
static lv_obj_t *home_bt_btn;
static lv_obj_t *home_bt_lbl;

/* Now playing widgets */
static lv_obj_t *np_arc;
static lv_obj_t *np_badge_pill;
static lv_obj_t *np_badge_lbl;
static lv_obj_t *np_title_clip;
static lv_obj_t *np_title_lbl;
static lv_obj_t *np_meta_row;
static lv_obj_t *np_sub_lbl;
static lv_obj_t *np_meta_sep;
static lv_obj_t *np_state_lbl;
static lv_obj_t *np_play_lbl;
static lv_obj_t *np_rew_btn;
static lv_obj_t *np_fwd_btn;
static lv_obj_t *np_vol_btn;
static lv_obj_t *np_vol_ico;
static lv_obj_t *np_vol_lbl;
static lv_obj_t *np_time_lbl;
static bool arc_dragging;
static bool arc_value_changed;
static bool np_vol_arc_mode;
static uint32_t np_vol_arc_at;
static int np_arc_dur_cache;
static bool np_arc_scaled;
static char last_np_title[192];

/* Vertical scroll tracking for feeds & episodes */
static lv_obj_t *feed_clips[FEED_PAGE_SIZE];
static lv_obj_t *feed_lbls[FEED_PAGE_SIZE];
static unsigned int feed_vscroll_count;
static lv_obj_t *ep_clips[EP_PAGE_SIZE];
static lv_obj_t *ep_lbls[EP_PAGE_SIZE];
static unsigned int ep_vscroll_count;
static lv_obj_t *pl_clips[PL_PAGE_SIZE];
static lv_obj_t *pl_lbls[PL_PAGE_SIZE];
static unsigned int pl_vscroll_count;
static lv_obj_t *vscroll_dirty_list;
static uint32_t vscroll_dirty_at;
static bool vscroll_dirty;

/* List widgets */
static lv_obj_t *feeds_title_lbl;
static lv_obj_t *feeds_list;
static lv_obj_t *feeds_pager_bar;
static lv_obj_t *feeds_prev_btn;
static lv_obj_t *feeds_next_btn;
static lv_obj_t *feeds_page_lbl;
static lv_obj_t *eps_title_lbl;
static lv_obj_t *eps_list;
static lv_obj_t *eps_batch_lbl;
static lv_obj_t *eps_pager_bar;
static lv_obj_t *eps_prev_btn;
static lv_obj_t *eps_next_btn;
static lv_obj_t *eps_page_lbl;
static lv_obj_t *eps_batch_bar;
static lv_obj_t *eps_batch_prev_btn;
static lv_obj_t *eps_batch_next_btn;
static lv_obj_t *pl_title_lbl;
static lv_obj_t *pl_clear_lbl;
static lv_obj_t *playlist_list;
static lv_obj_t *pl_pager_bar;
static lv_obj_t *pl_prev_btn;
static lv_obj_t *pl_next_btn;
static lv_obj_t *pl_page_lbl;
static lv_obj_t *rcats_list;
static lv_obj_t *rst_title_lbl;
static lv_obj_t *rst_list;
static lv_obj_t *rst_pager_bar;
static lv_obj_t *rst_prev_btn;
static lv_obj_t *rst_next_btn;
static lv_obj_t *rst_page_lbl;
static lv_obj_t *dl_list;
static lv_obj_t *dl_pager_bar;
static lv_obj_t *dl_prev_btn;
static lv_obj_t *dl_next_btn;
static lv_obj_t *dl_page_lbl;
static lv_obj_t *dlst_summary_lbl;
static lv_obj_t *dlst_pause_all_lbl;
static lv_obj_t *dlst_bar;
static lv_obj_t *dlst_cur_lbl;
static lv_obj_t *dlst_list;

/* Settings widgets */
static lv_obj_t *set_list;
static lv_obj_t *set_vol_name_lbl;
static lv_obj_t *set_vol_slider;
static lv_obj_t *set_vol_lbl;
static lv_obj_t *set_bri_lbl;
static lv_obj_t *set_sleep_lbl;
static lv_obj_t *set_bt_codec_lbl;
static lv_obj_t *set_dsee_lbl;
static lv_obj_t *set_dsee_up_lbl;
static lv_obj_t *set_dl_limit_lbl;
static unsigned int cur_brightness = 60;
static const int auto_sleep_presets[] = {30, 60, 0};
static const unsigned int auto_sleep_preset_count = (unsigned int)(sizeof(auto_sleep_presets) / sizeof(auto_sleep_presets[0]));
static bool bt_restart_pending;
static const int dl_limit_presets[] = {256, 512, 1024, 1536, 2048, 3072, 4096, 0};
static const unsigned int dl_limit_preset_count = (unsigned int)(sizeof(dl_limit_presets) / sizeof(dl_limit_presets[0]));
static bool vol_sync_pending;

/* Global Ring Volume HUD */
static lv_obj_t *vol_popup;
static lv_obj_t *vol_popup_arc;
static lv_obj_t *vol_popup_mode;
static lv_obj_t *vol_popup_val;
static uint32_t vol_popup_at;
static bool vol_popup_dragging;

/* Navigation state */
static unsigned int cur_feed_idx;
static unsigned int cur_feed_page;
static bool feed_long_pressed;
static bool feed_dragging;
static bool feed_drag_moved;
static unsigned int feed_drag_orig_idx;
static unsigned int feed_drag_cur_idx;
static lv_obj_t *feed_drag_row;
static lv_coord_t feed_drag_start_y;
static uint32_t feed_drag_last_scroll_ms;
static int feed_drag_page_drop;
static char pending_unsub_feed_url[512];
static unsigned int cur_ep_page;
static unsigned int cur_pl_page;
static bool batch_mode;
static bool batch_sel[MAX_POD_EPS];
static unsigned int cur_rcat_idx;
static unsigned int cur_rst_page;
static unsigned int cur_dl_page;
static unsigned int last_ep_ver;
static unsigned int last_playlist_ver;
static bool last_pl_active;
static unsigned int last_pl_cur_idx;
static unsigned int last_radio_ver;
static unsigned int last_dl_ver;
static unsigned int last_dlst_ver;
static uint32_t last_ui_tick;
static lv_obj_t *np_return_scr;
static bool in_curved_refresh;

/* Direct Home Bluetooth state */
static bool bt_busy;
static char bt_toast_text[96];
static uint32_t bt_toast_until_ms;
static uint32_t bt_last_toggle_ms;

static offline_item_t pending_del_item;
static dl_task_t pending_del_task;

static uint32_t mono_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static uint32_t isqrt32(uint32_t n)
{
    uint32_t x = n;
    uint32_t c = 0;
    uint32_t d = 1U << 30;
    while (d > n)
        d >>= 2;
    while (d != 0) {
        if (x >= c + d) {
            x -= c + d;
            c = (c >> 1) + d;
        } else {
            c >>= 1;
        }
        d >>= 2;
    }
    return c;
}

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

static void vscroll_anim_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, (lv_coord_t)v);
}

static void setup_vscroll_label(lv_obj_t *clip, lv_obj_t *lbl,
                                lv_align_t static_align, lv_align_t top_align)
{
    if (!clip || !lbl)
        return;
    lv_anim_del(lbl, vscroll_anim_cb);

    lv_obj_t *scr = lv_obj_get_screen(clip);
    if (scr)
        lv_obj_update_layout(scr);
    else
        lv_obj_update_layout(clip);

    lv_coord_t cw = lv_obj_get_width(clip);
    lv_coord_t ch = lv_obj_get_height(clip);
    if (cw < 32 || ch < 12)
        return;

    lv_obj_set_width(lbl, cw);
    lv_obj_set_height(lbl, LV_SIZE_CONTENT);
    lv_obj_update_layout(clip);

    const lv_font_t *fnt = lv_obj_get_style_text_font(lbl, LV_PART_MAIN);
    lv_coord_t lh = fnt ? lv_font_get_line_height(fnt) : 16;
    lv_coord_t min_overflow = lh / 3;
    if (min_overflow < 6)
        min_overflow = 6;

    lv_coord_t th = lv_obj_get_height(lbl);
    if (th <= ch + min_overflow) {
        lv_obj_align(lbl, static_align, 0, 0);
        return;
    }

    int32_t overflow = (int32_t)(th - ch);
    uint32_t dur = (uint32_t)(overflow * 55);
    if (dur < 1000U)
        dur = 1000U;

    lv_obj_align(lbl, top_align, 0, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, lbl);
    lv_anim_set_exec_cb(&a, vscroll_anim_cb);
    lv_anim_set_values(&a, 0, -overflow);
    lv_anim_set_delay(&a, 1800);
    lv_anim_set_time(&a, dur);
    lv_anim_set_playback_delay(&a, 1400);
    lv_anim_set_playback_time(&a, 400);
    lv_anim_set_repeat_delay(&a, 1800);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

static void vscroll_stop_all(lv_obj_t *list)
{
    lv_obj_t **lbls = NULL;
    unsigned int count = 0;
    if (list == feeds_list) {
        lbls = feed_lbls;
        count = feed_vscroll_count;
    } else if (list == eps_list) {
        lbls = ep_lbls;
        count = ep_vscroll_count;
    } else if (list == playlist_list) {
        lbls = pl_lbls;
        count = pl_vscroll_count;
    } else {
        return;
    }
    for (unsigned int i = 0; i < count; ++i) {
        if (lbls[i])
            lv_anim_del(lbls[i], vscroll_anim_cb);
    }
}

static void stop_all_vscrolls(void)
{
    vscroll_stop_all(feeds_list);
    vscroll_stop_all(eps_list);
    vscroll_stop_all(playlist_list);
    if (np_title_lbl)
        lv_anim_del(np_title_lbl, vscroll_anim_cb);
    vscroll_dirty = false;
    vscroll_dirty_list = NULL;
}

static void list_vscroll_refresh(lv_obj_t *list)
{
    lv_obj_t **clips = NULL;
    lv_obj_t **lbls = NULL;
    unsigned int count = 0;
    if (list == feeds_list) {
        clips = feed_clips;
        lbls = feed_lbls;
        count = feed_vscroll_count;
    } else if (list == eps_list) {
        clips = ep_clips;
        lbls = ep_lbls;
        count = ep_vscroll_count;
    } else if (list == playlist_list) {
        clips = pl_clips;
        lbls = pl_lbls;
        count = pl_vscroll_count;
    } else {
        return;
    }
    if (count == 0)
        return;

    lv_obj_update_layout(list);
    lv_area_t la;
    lv_obj_get_coords(list, &la);
    for (unsigned int i = 0; i < count; ++i) {
        lv_obj_t *clip = clips[i];
        lv_obj_t *lbl = lbls[i];
        if (!clip || !lbl)
            continue;
        lv_area_t ca;
        lv_obj_get_coords(clip, &ca);
        if (ca.y1 < la.y1 - 4 || ca.y2 > la.y2 + 4) {
            lv_anim_del(lbl, vscroll_anim_cb);
            continue;
        }
        setup_vscroll_label(clip, lbl, LV_ALIGN_LEFT_MID, LV_ALIGN_TOP_LEFT);
    }
}

static void list_vscroll_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *list = lv_event_get_current_target(e);
    if (code == LV_EVENT_SCROLL_BEGIN) {
        vscroll_stop_all(list);
    } else if (code == LV_EVENT_SCROLL) {
        vscroll_dirty = true;
        vscroll_dirty_list = list;
        vscroll_dirty_at = mono_ms();
    } else if (code == LV_EVENT_SCROLL_END) {
        if (vscroll_dirty_list == list) {
            vscroll_dirty = false;
            vscroll_dirty_list = NULL;
        }
        list_vscroll_refresh(list);
    }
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

void ui_curved_list_refresh(lv_obj_t *list)
{
    if (!list || in_curved_refresh)
        return;
    in_curved_refresh = true;
    uint32_t cnt = lv_obj_get_child_cnt(list);
    uint32_t r2 = CURVED_SAFE_R * CURVED_SAFE_R;
    for (uint32_t i = 0; i < cnt; ++i) {
        lv_obj_t *child = lv_obj_get_child(list, (int32_t)i);
        if (!child || lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN))
            continue;
        lv_area_t ca;
        lv_obj_get_coords(child, &ca);
        if (ca.y2 < 30 || ca.y1 > 345)
            continue;
        int32_t cy = ((int32_t)ca.y1 + (int32_t)ca.y2) / 2;
        int32_t dy = cy - 180;
        if (dy < 0)
            dy = -dy;
        int32_t eff_dy = dy + 16;
        if (eff_dy > 164)
            eff_dy = 164;
        uint32_t dy2 = (uint32_t)(eff_dy * eff_dy);
        int32_t target_w = (int32_t)(2U * isqrt32(r2 - dy2)) - 18;
        if (target_w > 296)
            target_w = 296;
        target_w &= ~7;
        if (target_w < 192)
            target_w = 192;
        lv_coord_t cur_w = lv_obj_get_width(child);
        int32_t diff = cur_w > target_w ? (cur_w - target_w) : (target_w - cur_w);
        if (diff >= 8)
            lv_obj_set_width(child, (lv_coord_t)target_w);

        lv_opa_t opa = LV_OPA_COVER;
        if (dy > 82) {
            int32_t drop = ((dy - 82) * (255 - 115)) / 83;
            int32_t v = 255 - drop;
            if (v < 115)
                v = 115;
            opa = (lv_opa_t)v;
        }
        if (lv_obj_get_style_opa(child, 0) != opa)
            lv_obj_set_style_opa(child, opa, 0);
    }
    in_curved_refresh = false;
}

static void curved_list_scroll_cb(lv_event_t *e)
{
    lv_obj_t *list = lv_event_get_current_target(e);
    ui_curved_list_refresh(list);
}

void ui_curved_list_attach(lv_obj_t *list)
{
    if (!list)
        return;
    lv_obj_add_event_cb(list, curved_list_scroll_cb, LV_EVENT_SCROLL, NULL);
}

static lv_obj_t *make_list_box(lv_obj_t *scr, lv_coord_t y, lv_coord_t h)
{
    lv_obj_t *box = lv_obj_create(scr);
    lv_obj_set_size(box, 356, h);
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(box, 8, 0);
    lv_obj_set_style_pad_bottom(box, 52, 0);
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
                            lv_obj_t **title_out, lv_obj_t **right_lbl_out)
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
        lv_obj_t *rb = make_btn(scr, right_txt, 54, 38, COL_CARD, font_sm, right_cb, NULL);
        lv_obj_set_style_radius(rb, 19, 0);
        lv_obj_set_style_border_width(rb, 1, 0);
        lv_obj_set_style_border_color(rb, COL_BORDER, 0);
        lv_obj_align(rb, LV_ALIGN_TOP_MID, 80, 43);
        if (right_lbl_out)
            *right_lbl_out = lv_obj_get_child(rb, 0);
    } else if (right_lbl_out) {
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

static void set_btn_enabled(lv_obj_t *btn, bool enabled)
{
    if (!btn)
        return;
    if (enabled)
        lv_obj_clear_state(btn, LV_STATE_DISABLED);
    else
        lv_obj_add_state(btn, LV_STATE_DISABLED);
}

static void load_fonts(void)
{
    if (access(FONT_PATH, R_OK) == 0) {
        ft_sm = (lv_ft_info_t){.name = FONT_PATH, .weight = 16, .style = FT_FONT_STYLE_NORMAL};
        ft_md = (lv_ft_info_t){.name = FONT_PATH, .weight = 18, .style = FT_FONT_STYLE_NORMAL};
        ft_lg = (lv_ft_info_t){.name = FONT_PATH, .weight = 22, .style = FT_FONT_STYLE_NORMAL};
        ft_sm_ok = lv_ft_font_init(&ft_sm);
        ft_md_ok = lv_ft_font_init(&ft_md);
        ft_lg_ok = lv_ft_font_init(&ft_lg);
    }
    font_sm = ft_sm_ok ? ft_sm.font : &lv_font_montserrat_14;
    font_md = ft_md_ok ? ft_md.font : &lv_font_montserrat_14;
    font_lg = ft_lg_ok ? ft_lg.font : &lv_font_montserrat_20;
}

static void info_modal_cb(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_current_target(e);
    if (lv_msgbox_get_active_btn(m) == LV_BTNMATRIX_BTN_NONE)
        return;
    lv_msgbox_close_async(m);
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

static void show_info_modal(const char *title, const char *body)
{
    static const char *btns[] = {"确定", ""};
    lv_obj_t *m = lv_msgbox_create(NULL, title, body, btns, false);
    style_modal(m);
    lv_obj_add_event_cb(m, info_modal_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

static void read_fw_version(char *buf, size_t sz)
{
    snprintf(buf, sz, "未知");
    FILE *fp = fopen("/etc/product_version/version.in", "r");
    if (!fp)
        return;
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "MAIN_OS_VER=", 12) == 0) {
            char *v = line + 12;
            size_t n = strlen(v);
            while (n > 0 && (v[n - 1] == '\r' || v[n - 1] == '\n'))
                v[--n] = '\0';
            snprintf(buf, sz, "V%s", v);
            break;
        }
    }
    fclose(fp);
}

/* Forward declarations */
static void render_feeds(void);
static void render_eps_ex(bool keep_scroll);
static void render_eps(void);
static void render_playlist_ex(bool keep_scroll);
static void render_playlist(void);
static void render_rcats(void);
static void render_rstations(void);
static void render_downloads(void);
static void render_dl_status(void);
static void update_nowplaying(void);
static void update_home(void);
static void update_settings_labels(void);

static int16_t sec_to_np_arc(int sec)
{
    if (np_arc_dur_cache <= 0)
        return 0;
    if (sec < 0)
        sec = 0;
    if (sec > np_arc_dur_cache)
        sec = np_arc_dur_cache;
    if (np_arc_scaled)
        return (int16_t)(((int64_t)sec * 1000) / np_arc_dur_cache);
    return (int16_t)sec;
}

static int np_arc_to_sec(int16_t arc_v)
{
    if (arc_v <= 0 || np_arc_dur_cache <= 0)
        return 0;
    if (np_arc_scaled)
        return (int)(((int64_t)arc_v * np_arc_dur_cache) / 1000);
    return (int)arc_v;
}

static void open_nowplaying(lv_obj_t *from)
{
    stop_all_vscrolls();
    if (from && from != scr_np)
        np_return_scr = from;
    np_vol_arc_mode = false;
    arc_dragging = false;
    arc_value_changed = false;
    last_np_title[0] = '\0';
    lv_scr_load(scr_np);
    lv_obj_update_layout(scr_np);
    update_nowplaying();
}

void ui_open_nowplaying_from(lv_obj_t *from)
{
    open_nowplaying(from);
}

/* --- Global Ring Volume HUD --- */
static void vol_popup_bg_clicked(lv_event_t *e)
{
    if (lv_event_get_target(e) != vol_popup)
        return;
    lv_obj_add_flag(vol_popup, LV_OBJ_FLAG_HIDDEN);
    vol_popup_dragging = false;
    if (vol_sync_pending) {
        vol_sync_pending = false;
        app_sync_system_volume();
    }
}

static void sync_vol_widgets(unsigned int v)
{
    bool is_bt = app_volume_is_bluetooth();
    lv_color_t col = is_bt ? COL_BT_BLUE : COL_ACCENT;

    if (vol_popup_mode) {
        set_label_if_changed(vol_popup_mode, is_bt ? "蓝牙音量" : "有线音量");
        lv_obj_set_style_text_color(vol_popup_mode, col, 0);
    }
    if (vol_popup_val)
        lv_label_set_text_fmt(vol_popup_val, "%u", v);
    if (vol_popup_arc) {
        lv_obj_set_style_arc_color(vol_popup_arc, col, LV_PART_INDICATOR);
        lv_obj_set_style_border_color(vol_popup_arc, col, LV_PART_KNOB);
        if (!vol_popup_dragging)
            lv_arc_set_value(vol_popup_arc, (int16_t)v);
    }
    if (set_vol_lbl)
        lv_label_set_text_fmt(set_vol_lbl, "%u / %u", v, APP_VOLUME_MAX);
    if (set_vol_slider && !lv_obj_has_state(set_vol_slider, LV_STATE_PRESSED))
        lv_slider_set_value(set_vol_slider, (int32_t)v, LV_ANIM_OFF);
    if (np_vol_lbl) {
        if (np_vol_arc_mode)
            lv_label_set_text_fmt(np_vol_lbl, "外环调音 %u", v);
        else
            lv_label_set_text_fmt(np_vol_lbl, "%u", v);
    }
    if (np_vol_arc_mode && np_time_lbl)
        lv_label_set_text_fmt(np_time_lbl, "%s音量 %u / %u", is_bt ? "蓝牙" : "有线", v, APP_VOLUME_MAX);
    if (np_vol_arc_mode && np_arc && !arc_dragging)
        lv_arc_set_value(np_arc, (int16_t)v);
}

static void vol_popup_arc_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        vol_popup_dragging = true;
        vol_popup_at = mono_ms();
    } else if (code == LV_EVENT_VALUE_CHANGED) {
        int16_t v = lv_arc_get_value(vol_popup_arc);
        if (v < 0)
            v = 0;
        if (v > (int16_t)APP_VOLUME_MAX)
            v = (int16_t)APP_VOLUME_MAX;
        app_set_volume((unsigned int)v);
        vol_sync_pending = true;
        vol_popup_at = mono_ms();
        sync_vol_widgets((unsigned int)v);
        if (vol_popup_val)
            lv_label_set_text_fmt(vol_popup_val, "%u", (unsigned int)v);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        vol_popup_dragging = false;
        vol_popup_at = mono_ms();
        vol_sync_pending = false;
        app_sync_system_volume();
    }
}

static void vol_popup_step(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int next = (int)app_get_volume() + delta;
    if (next < 0)
        next = 0;
    if (next > (int)APP_VOLUME_MAX)
        next = (int)APP_VOLUME_MAX;
    app_set_volume((unsigned int)next);
    vol_sync_pending = true;
    vol_popup_at = mono_ms();
    sync_vol_widgets((unsigned int)next);
}

static void vol_btn_release_cb(lv_event_t *e)
{
    (void)e;
    vol_sync_pending = false;
    app_sync_system_volume();
}

static void create_vol_popup(void)
{
    vol_popup = lv_obj_create(lv_layer_top());
    lv_obj_clear_flag(vol_popup, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_flag(vol_popup, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(vol_popup, 360, 360);
    lv_obj_center(vol_popup);
    lv_obj_set_style_radius(vol_popup, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(vol_popup, lv_color_hex(0x080A10), 0);
    lv_obj_set_style_bg_opa(vol_popup, LV_OPA_70, 0);
    lv_obj_set_style_border_width(vol_popup, 0, 0);
    lv_obj_set_style_pad_all(vol_popup, 0, 0);
    lv_obj_add_event_cb(vol_popup, vol_popup_bg_clicked, LV_EVENT_CLICKED, NULL);

    vol_popup_arc = lv_arc_create(vol_popup);
    lv_obj_set_size(vol_popup_arc, 350, 350);
    lv_obj_center(vol_popup_arc);
    lv_arc_set_rotation(vol_popup_arc, 135);
    lv_arc_set_bg_angles(vol_popup_arc, 0, 270);
    lv_arc_set_range(vol_popup_arc, 0, (int16_t)APP_VOLUME_MAX);
    lv_arc_set_change_rate(vol_popup_arc, 1800);
    lv_obj_add_flag(vol_popup_arc, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_clear_flag(vol_popup_arc, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_ext_click_area(vol_popup_arc, 10);
    lv_obj_set_style_arc_width(vol_popup_arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(vol_popup_arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(vol_popup_arc, lv_color_hex(0x1E2536), LV_PART_MAIN);
    lv_obj_set_style_arc_color(vol_popup_arc, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(vol_popup_arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(vol_popup_arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(vol_popup_arc, lv_color_hex(0xFFF3D6), LV_PART_KNOB);
    lv_obj_set_style_border_width(vol_popup_arc, 2, LV_PART_KNOB);
    lv_obj_set_style_border_color(vol_popup_arc, COL_ACCENT, LV_PART_KNOB);
    lv_obj_set_style_pad_all(vol_popup_arc, 3, LV_PART_KNOB);
    lv_obj_add_event_cb(vol_popup_arc, vol_popup_arc_event, LV_EVENT_ALL, NULL);

    lv_obj_t *disk = lv_obj_create(vol_popup);
    lv_obj_clear_flag(disk, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(disk, 188, 188);
    lv_obj_center(disk);
    lv_obj_set_style_radius(disk, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(disk, lv_color_hex(0x161B26), 0);
    lv_obj_set_style_bg_opa(disk, LV_OPA_90, 0);
    lv_obj_set_style_border_width(disk, 1, 0);
    lv_obj_set_style_border_color(disk, lv_color_hex(0x2F384D), 0);
    lv_obj_set_style_pad_all(disk, 10, 0);
    lv_obj_set_style_pad_row(disk, 4, 0);
    lv_obj_set_flex_flow(disk, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(disk, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    vol_popup_mode = lv_label_create(disk);
    lv_obj_set_style_text_font(vol_popup_mode, font_sm, 0);
    lv_obj_set_style_text_color(vol_popup_mode, COL_ACCENT, 0);

    vol_popup_val = lv_label_create(disk);
    lv_obj_set_style_text_font(vol_popup_val, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(vol_popup_val, COL_TEXT, 0);

    lv_obj_t *hint = lv_label_create(disk);
    lv_label_set_text(hint, "滑动外环调节");
    lv_obj_set_style_text_font(hint, font_sm, 0);
    lv_obj_set_style_text_color(hint, COL_MUTED, 0);

    lv_obj_t *srow = lv_obj_create(disk);
    lv_obj_clear_flag(srow, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(srow, LV_SIZE_CONTENT, 32);
    lv_obj_set_style_bg_opa(srow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(srow, 0, 0);
    lv_obj_set_style_pad_all(srow, 0, 0);
    lv_obj_set_style_pad_column(srow, 14, 0);
    lv_obj_set_flex_flow(srow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(srow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *bm = make_btn(srow, "-", 40, 30, lv_color_hex(0x263046), font_md,
                            vol_popup_step, (void *)(intptr_t)(-APP_VOLUME_STEP));
    lv_obj_add_event_cb(bm, vol_popup_step, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)(-APP_VOLUME_STEP));
    lv_obj_add_event_cb(bm, vol_btn_release_cb, LV_EVENT_RELEASED, NULL);

    lv_obj_t *bp = make_btn(srow, "+", 40, 30, lv_color_hex(0x263046), font_md,
                            vol_popup_step, (void *)(intptr_t)APP_VOLUME_STEP);
    lv_obj_add_event_cb(bp, vol_popup_step, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)APP_VOLUME_STEP);
    lv_obj_add_event_cb(bp, vol_btn_release_cb, LV_EVENT_RELEASED, NULL);

    lv_obj_add_flag(vol_popup, LV_OBJ_FLAG_HIDDEN);
}

static void show_volume_popup_ex(bool mark_sync)
{
    if (!vol_popup)
        return;
    unsigned int v = app_get_volume();
    sync_vol_widgets(v);
    if (vol_popup_arc)
        lv_arc_set_value(vol_popup_arc, (int16_t)v);
    lv_obj_clear_flag(vol_popup, LV_OBJ_FLAG_HIDDEN);
    vol_popup_at = mono_ms();
    if (mark_sync)
        vol_sync_pending = true;
    update_nowplaying();
    update_settings_labels();
}

void ui_show_volume_popup(void)
{
    show_volume_popup_ex(true);
}

void ui_audio_ready_changed(void)
{
    update_home();
    update_nowplaying();
}

static void set_bt_toast(const char *msg, uint32_t duration_ms)
{
    if (!msg || !msg[0]) {
        bt_toast_text[0] = '\0';
        bt_toast_until_ms = 0;
        return;
    }
    snprintf(bt_toast_text, sizeof(bt_toast_text), "%s", msg);
    bt_toast_until_ms = mono_ms() + duration_ms;
}

void ui_on_wireless_event(bool is_bt, const char *tag, const char *rest)
{
    if (!is_bt || !tag)
        return;
    if (!rest)
        rest = "";

    if (strcmp(tag, "READY") == 0) {
        bt_busy = true;
        set_bt_toast("蓝牙就绪，连接已配对设备...", 6000U);
    } else if (strcmp(tag, "BUSY") == 0) {
        bt_busy = (rest[0] != '\0' && rest[0] != '0');
    } else if (strcmp(tag, "STATUS") == 0) {
        if (rest[0])
            set_bt_toast(rest, 4500U);
    } else if (strcmp(tag, "LINK") == 0) {
        bt_busy = false;
        if (rest[0])
            set_bt_toast("蓝牙已连接", 3500U);
    } else if (strcmp(tag, "DONE") == 0) {
        bt_busy = false;
    } else if (strcmp(tag, "EXITED") == 0) {
        bt_busy = false;
    }

    if (scr_home && lv_scr_act() == scr_home)
        update_home();
}

static void feed_drag_reset_visuals(void)
{
    feed_dragging = false;
    feed_drag_moved = false;
    feed_drag_row = NULL;
    feed_drag_page_drop = 0;
    if (feeds_list)
        lv_obj_add_flag(feeds_list, LV_OBJ_FLAG_SCROLLABLE);
    if (feeds_title_lbl) {
        set_label_if_changed(feeds_title_lbl, "播客订阅");
        lv_obj_set_style_text_color(feeds_title_lbl, COL_TEXT, 0);
    }
    if (feeds_prev_btn) {
        lv_obj_set_style_border_width(feeds_prev_btn, 1, 0);
        lv_obj_set_style_border_color(feeds_prev_btn, COL_BORDER, 0);
    }
    if (feeds_next_btn) {
        lv_obj_set_style_border_width(feeds_next_btn, 1, 0);
        lv_obj_set_style_border_color(feeds_next_btn, COL_BORDER, 0);
    }
}

/* --- Navigation callbacks --- */
static void go_home(lv_event_t *e) { (void)e; feed_drag_reset_visuals(); stop_all_vscrolls(); update_home(); lv_scr_load(scr_home); }
static void go_feeds(lv_event_t *e)
{
    (void)e;
    stop_all_vscrolls();
    render_feeds();
    lv_scr_load(scr_feeds);
    lv_obj_update_layout(feeds_list);
    ui_curved_list_refresh(feeds_list);
    list_vscroll_refresh(feeds_list);
}
static void go_rcats(lv_event_t *e) { (void)e; stop_all_vscrolls(); render_rcats(); lv_scr_load(scr_rcats); lv_obj_update_layout(rcats_list); ui_curved_list_refresh(rcats_list); }
static void go_downloads(lv_event_t *e) { (void)e; stop_all_vscrolls(); render_downloads(); lv_scr_load(scr_downloads); lv_obj_update_layout(dl_list); ui_curved_list_refresh(dl_list); }
static void go_dl_status(lv_event_t *e) { (void)e; stop_all_vscrolls(); render_dl_status(); lv_scr_load(scr_dl_status); lv_obj_update_layout(dlst_list); ui_curved_list_refresh(dlst_list); }
static void go_settings(lv_event_t *e)
{
    (void)e;
    stop_all_vscrolls();
    unsigned int p = 0;
    if (disc_hw_backlight_get(&p) == 0 && p >= APP_MIN_BRIGHTNESS)
        cur_brightness = p;
    update_settings_labels();
    lv_scr_load(scr_settings);
    lv_obj_update_layout(set_list);
    ui_curved_list_refresh(set_list);
}
static void go_np_from_home(lv_event_t *e) { (void)e; open_nowplaying(scr_home); }
static void home_play_toggle(lv_event_t *e)
{
    (void)e;
    player_toggle_pause();
    update_home();
}
static void np_back(lv_event_t *e)
{
    (void)e;
    stop_all_vscrolls();
    np_vol_arc_mode = false;
    arc_dragging = false;
    arc_value_changed = false;
    if (vol_sync_pending) {
        vol_sync_pending = false;
        app_sync_system_volume();
    }
    lv_obj_t *dst = np_return_scr ? np_return_scr : scr_home;
    lv_scr_load(dst);
    if (dst == scr_feeds)
        list_vscroll_refresh(feeds_list);
    else if (dst == scr_eps)
        list_vscroll_refresh(eps_list);
    else if (dst == scr_playlist) {
        render_playlist_ex(true);
        list_vscroll_refresh(playlist_list);
    } else if (dst == scr_home)
        update_home();
}
static void exit_clicked(lv_event_t *e) { (void)e; app_request_exit(); }
static void home_bt_clicked(lv_event_t *e)
{
    (void)e;
    uint32_t now = mono_ms();
    if (bt_last_toggle_ms != 0 && (uint32_t)(now - bt_last_toggle_ms) < 600U)
        return;
    bt_last_toggle_ms = now;

    if (wireless_bt_stopping()) {
        set_bt_toast("蓝牙正在关闭，请稍候...", 2500U);
        update_home();
        return;
    }

    if (!wireless_bt_running()) {
        if (wireless_start_bt() == 0) {
            bt_busy = true;
            set_bt_toast("正在启动蓝牙并连接...", 8000U);
        } else {
            bt_busy = false;
            set_bt_toast("蓝牙启动失败", 4000U);
        }
    } else {
        wireless_stop_bt_async();
        bt_busy = false;
        set_bt_toast("蓝牙已关闭", 3000U);
    }
    update_home();
}

static void swipe_to_home(lv_event_t *e)
{
    (void)e;
    if (feed_dragging)
        return;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    go_home(NULL);
}

static void swipe_to_np_back(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    np_back(NULL);
}

static void swipe_to_feeds(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    go_feeds(NULL);
}

static void swipe_to_rcats(lv_event_t *e)
{
    (void)e;
    if (lv_indev_get_gesture_dir(lv_indev_get_act()) != LV_DIR_RIGHT)
        return;
    lv_indev_wait_release(lv_indev_get_act());
    go_rcats(NULL);
}

static void feeds_refresh(lv_event_t *e)
{
    (void)e;
    backend_request_refresh();
    show_info_modal("刷新播客", "已向后台发送刷新订阅请求，请稍候...");
}

static void go_discover(lv_event_t *e)
{
    (void)e;
    stop_all_vscrolls();
    discover_ui_open(scr_feeds);
}

static void feed_prev_page(lv_event_t *e)
{
    (void)e;
    if (cur_feed_page > 0U) {
        --cur_feed_page;
        render_feeds();
    }
}

static void feed_next_page(lv_event_t *e)
{
    (void)e;
    unsigned int n = backend_feed_count();
    unsigned int total_pages = n > 0U ? (n + FEED_PAGE_SIZE - 1U) / FEED_PAGE_SIZE : 1U;
    if (cur_feed_page + 1U < total_pages) {
        ++cur_feed_page;
        render_feeds();
    }
}

static void confirm_unsub_feed_cb(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_current_target(e);
    uint16_t sel = lv_msgbox_get_active_btn(m);
    if (sel == LV_BTNMATRIX_BTN_NONE)
        return;
    lv_msgbox_close_async(m);
    if (sel == 1 && pending_unsub_feed_url[0]) {
        (void)backend_request_unsubscribe_podcast(pending_unsub_feed_url);
        pending_unsub_feed_url[0] = '\0';
        last_ep_ver = backend_episodes_version();
        render_feeds();
    }
}

static void open_unsub_feed_modal(unsigned int idx)
{
    const pod_feed_t *f = backend_get_feed(idx);
    if (!f)
        return;
    snprintf(pending_unsub_feed_url, sizeof(pending_unsub_feed_url), "%s", f->url);
    static const char *btns[] = {"取消", "退订", ""};
    lv_obj_t *m = lv_msgbox_create(NULL, "取消订阅", f->title, btns, false);
    style_modal(m);
    lv_obj_add_event_cb(m, confirm_unsub_feed_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

static void feed_long_press(lv_event_t *e)
{
    lv_obj_t *row = lv_event_get_current_target(e);
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const pod_feed_t *f = backend_get_feed((unsigned int)idx);
    if (!f || !row || !feeds_list)
        return;
    feed_long_pressed = true;
    feed_dragging = true;
    feed_drag_moved = false;
    feed_drag_orig_idx = (unsigned int)idx;
    feed_drag_cur_idx = (unsigned int)idx;
    feed_drag_row = row;
    feed_drag_page_drop = 0;
    feed_drag_last_scroll_ms = mono_ms();
    lv_point_t pt = {0, 0};
    lv_indev_t *indev = lv_indev_get_act();
    if (indev)
        lv_indev_get_point(indev, &pt);
    feed_drag_start_y = pt.y;

    vscroll_stop_all(feeds_list);
    lv_obj_clear_flag(feeds_list, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_set_style_bg_color(row, lv_color_hex(0x2D261C), 0);
    lv_obj_set_style_border_width(row, 2, 0);
    lv_obj_set_style_border_color(row, COL_ACCENT, 0);
    lv_obj_t *cnt_lbl = lv_obj_get_child(row, 1);
    if (cnt_lbl) {
        lv_label_set_text(cnt_lbl, "拖动");
        lv_obj_set_style_text_color(cnt_lbl, COL_ACCENT, 0);
    }
    if (feeds_title_lbl) {
        set_label_if_changed(feeds_title_lbl, "拖动排序");
        lv_obj_set_style_text_color(feeds_title_lbl, COL_ACCENT, 0);
    }
}

static void feed_drag_pressing(lv_event_t *e)
{
    lv_obj_t *row = lv_event_get_current_target(e);
    if (!feed_dragging || row != feed_drag_row || !feeds_list)
        return;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev)
        return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (!feed_drag_moved && abs((int)pt.y - (int)feed_drag_start_y) >= 16)
        feed_drag_moved = true;

    unsigned int n = backend_feed_count();
    unsigned int total_pages = n > 0U ? (n + FEED_PAGE_SIZE - 1U) / FEED_PAGE_SIZE : 1U;
    if (feeds_pager_bar && !lv_obj_has_flag(feeds_pager_bar, LV_OBJ_FLAG_HIDDEN)) {
        lv_area_t pa;
        lv_obj_get_coords(feeds_pager_bar, &pa);
        if (pt.y >= pa.y1 - 8) {
            if (pt.x < 180 && cur_feed_page > 0U) {
                feed_drag_page_drop = -1;
                feed_drag_moved = true;
                lv_obj_set_style_border_width(feeds_prev_btn, 2, 0);
                lv_obj_set_style_border_color(feeds_prev_btn, COL_ACCENT, 0);
                lv_obj_set_style_border_width(feeds_next_btn, 1, 0);
                lv_obj_set_style_border_color(feeds_next_btn, COL_BORDER, 0);
                return;
            } else if (pt.x >= 180 && cur_feed_page + 1U < total_pages) {
                feed_drag_page_drop = 1;
                feed_drag_moved = true;
                lv_obj_set_style_border_width(feeds_next_btn, 2, 0);
                lv_obj_set_style_border_color(feeds_next_btn, COL_ACCENT, 0);
                lv_obj_set_style_border_width(feeds_prev_btn, 1, 0);
                lv_obj_set_style_border_color(feeds_prev_btn, COL_BORDER, 0);
                return;
            }
        }
        if (feed_drag_page_drop != 0) {
            feed_drag_page_drop = 0;
            lv_obj_set_style_border_width(feeds_prev_btn, 1, 0);
            lv_obj_set_style_border_color(feeds_prev_btn, COL_BORDER, 0);
            lv_obj_set_style_border_width(feeds_next_btn, 1, 0);
            lv_obj_set_style_border_color(feeds_next_btn, COL_BORDER, 0);
        }
    }

    uint32_t now = mono_ms();
    if ((uint32_t)(now - feed_drag_last_scroll_ms) >= 50U) {
        lv_area_t la;
        lv_obj_get_coords(feeds_list, &la);
        lv_coord_t sy = lv_obj_get_scroll_y(feeds_list);
        if (pt.y < la.y1 + 28 && sy > 0) {
            lv_coord_t next_y = sy > 14 ? sy - 14 : 0;
            lv_obj_scroll_to_y(feeds_list, next_y, LV_ANIM_OFF);
            feed_drag_last_scroll_ms = now;
            ui_curved_list_refresh(feeds_list);
        } else if (pt.y > la.y2 - 28) {
            lv_coord_t sb = lv_obj_get_scroll_bottom(feeds_list);
            if (sb > 0) {
                lv_coord_t step = sb < 14 ? sb : 14;
                lv_obj_scroll_to_y(feeds_list, sy + step, LV_ANIM_OFF);
                feed_drag_last_scroll_ms = now;
                ui_curved_list_refresh(feeds_list);
            }
        }
    }

    /* Child 0 of feeds_list is the top action row; feed rows are 1..row_cnt */
    uint32_t total_children = lv_obj_get_child_cnt(feeds_list);
    if (total_children <= 2U)
        return;
    unsigned int page_start = cur_feed_page * FEED_PAGE_SIZE;
    int32_t row_cnt = (int32_t)(total_children - 1U);
    if (feed_drag_cur_idx < page_start)
        return;

    for (int step = 0; step < (int)FEED_PAGE_SIZE; ++step) {
        int32_t cur_child = (int32_t)(feed_drag_cur_idx - page_start) + 1;
        bool swapped = false;
        if (cur_child > 1) {
            lv_obj_t *above = lv_obj_get_child(feeds_list, cur_child - 1);
            if (above) {
                lv_area_t na;
                lv_obj_get_coords(above, &na);
                if (pt.y < (na.y1 + na.y2) / 2) {
                    lv_obj_move_to_index(feed_drag_row, cur_child - 1);
                    --feed_drag_cur_idx;
                    feed_drag_moved = true;
                    swapped = true;
                }
            }
        }
        if (!swapped && cur_child < row_cnt) {
            lv_obj_t *below = lv_obj_get_child(feeds_list, cur_child + 1);
            if (below) {
                lv_area_t nb;
                lv_obj_get_coords(below, &nb);
                if (pt.y > (nb.y1 + nb.y2) / 2) {
                    lv_obj_move_to_index(feed_drag_row, cur_child + 1);
                    ++feed_drag_cur_idx;
                    feed_drag_moved = true;
                    swapped = true;
                }
            }
        }
        if (!swapped)
            break;
        lv_obj_update_layout(feeds_list);
        ui_curved_list_refresh(feeds_list);
    }
}

static void feed_drag_end(lv_event_t *e)
{
    lv_obj_t *row = lv_event_get_current_target(e);
    if (!feed_dragging || row != feed_drag_row)
        return;
    unsigned int orig = feed_drag_orig_idx;
    unsigned int cur = feed_drag_cur_idx;
    bool moved = feed_drag_moved;
    int page_drop = feed_drag_page_drop;
    feed_drag_reset_visuals();

    unsigned int target_idx = cur;
    if (page_drop == -1 && cur_feed_page > 0U) {
        target_idx = cur_feed_page * FEED_PAGE_SIZE - 1U;
        --cur_feed_page;
    } else if (page_drop == 1) {
        unsigned int n = backend_feed_count();
        unsigned int next_start = (cur_feed_page + 1U) * FEED_PAGE_SIZE;
        target_idx = (next_start < n) ? next_start : (n > 0U ? n - 1U : 0U);
        ++cur_feed_page;
    }

    if (target_idx != orig) {
        (void)backend_request_reorder_podcast(orig, target_idx);
        last_ep_ver = backend_episodes_version();
        render_feeds();
    } else if (!moved) {
        render_feeds();
        open_unsub_feed_modal(orig);
    } else {
        render_feeds();
    }
}

static void feed_clicked(lv_event_t *e)
{
    if (feed_long_pressed) {
        feed_long_pressed = false;
        return;
    }
    stop_all_vscrolls();
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    cur_feed_idx = (unsigned int)idx;
    cur_ep_page = 0;
    batch_mode = false;
    memset(batch_sel, 0, sizeof(batch_sel));
    render_eps();
    lv_scr_load(scr_eps);
    lv_obj_update_layout(eps_list);
    ui_curved_list_refresh(eps_list);
    list_vscroll_refresh(eps_list);
}

static void ep_prev_page(lv_event_t *e)
{
    (void)e;
    if (cur_ep_page > 0) {
        --cur_ep_page;
        render_eps();
    }
}

static void ep_next_page(lv_event_t *e)
{
    (void)e;
    const pod_feed_t *f = backend_get_feed(cur_feed_idx);
    if (!f)
        return;
    unsigned int total_pages = (f->ep_count + EP_PAGE_SIZE - 1U) / EP_PAGE_SIZE;
    if (cur_ep_page + 1U < total_pages) {
        ++cur_ep_page;
        render_eps();
    }
}

static void rst_prev_page(lv_event_t *e)
{
    (void)e;
    if (cur_rst_page > 0) {
        --cur_rst_page;
        render_rstations();
    }
}

static void rst_next_page(lv_event_t *e)
{
    (void)e;
    const radio_cat_t *c = backend_get_radio_cat(cur_rcat_idx);
    if (!c)
        return;
    unsigned int total_pages = (c->station_count + RST_PAGE_SIZE - 1U) / RST_PAGE_SIZE;
    if (cur_rst_page + 1U < total_pages) {
        ++cur_rst_page;
        render_rstations();
    }
}

static void dl_prev_page(lv_event_t *e)
{
    (void)e;
    if (cur_dl_page > 0) {
        --cur_dl_page;
        render_downloads();
    }
}

static void dl_next_page(lv_event_t *e)
{
    (void)e;
    unsigned int count = backend_download_count();
    unsigned int total_pages = (count + DL_PAGE_SIZE - 1U) / DL_PAGE_SIZE;
    if (cur_dl_page + 1U < total_pages) {
        ++cur_dl_page;
        render_downloads();
    }
}

static void ep_play_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const pod_feed_t *f = backend_get_feed(cur_feed_idx);
    if (!f || idx >= f->ep_count)
        return;
    const pod_ep_t *ep = &f->eps[idx];
    if (batch_mode) {
        batch_sel[idx] = !batch_sel[idx];
        lv_obj_t *play_area = lv_event_get_current_target(e);
        lv_obj_t *row = lv_obj_get_parent(play_area);
        lv_obj_t *clip = lv_obj_get_child(play_area, 0);
        lv_obj_t *lbl = clip ? lv_obj_get_child(clip, 0) : NULL;
        if (row) {
            lv_obj_set_style_bg_color(row, batch_sel[idx] ? lv_color_hex(0x2A3955) : COL_CARD, 0);
            lv_obj_set_style_border_color(row, batch_sel[idx] ? COL_ACCENT : COL_BORDER, 0);
        }
        if (lbl)
            lv_label_set_text_fmt(lbl, "%s %s", batch_sel[idx] ? "[✓]" : "[  ]", ep->title);
        int sel_cnt = 0;
        for (unsigned int i = 0; i < f->ep_count; ++i)
            if (batch_sel[i])
                ++sel_cnt;
        lv_label_set_text_fmt(eps_title_lbl, "已选%d集", sel_cnt);
        return;
    }
    player_set_connecting_hint("podcast", ep->title, f->title);
    backend_request_play("podcast", ep->title, ep->url, f->title);
    open_nowplaying(scr_eps);
}

static void go_playlist(lv_event_t *e)
{
    (void)e;
    stop_all_vscrolls();
    cur_pl_page = 0;
    render_playlist();
    lv_scr_load(scr_playlist);
    lv_obj_update_layout(playlist_list);
    ui_curved_list_refresh(playlist_list);
    list_vscroll_refresh(playlist_list);
}

static void pl_prev_page(lv_event_t *e)
{
    (void)e;
    if (cur_pl_page > 0) {
        --cur_pl_page;
        render_playlist();
    }
}

static void pl_next_page(lv_event_t *e)
{
    (void)e;
    unsigned int total = backend_playlist_count();
    unsigned int total_pages = total > 0 ? (total + PL_PAGE_SIZE - 1U) / PL_PAGE_SIZE : 1U;
    if (cur_pl_page + 1U < total_pages) {
        ++cur_pl_page;
        render_playlist();
    }
}

static void playlist_play_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    if (idx >= backend_playlist_count())
        return;
    backend_play_from_playlist((unsigned int)idx);
    last_pl_active = backend_is_playlist_loop_active();
    last_pl_cur_idx = backend_playlist_current_index();
    open_nowplaying(scr_playlist);
}

static void playlist_remove_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const playlist_item_t *it = backend_get_playlist_item((unsigned int)idx);
    if (!it)
        return;
    char feed[64];
    char title[160];
    char url[512];
    snprintf(feed, sizeof(feed), "%s", it->feed);
    snprintf(title, sizeof(title), "%s", it->title);
    snprintf(url, sizeof(url), "%s", it->url);
    (void)backend_request_remove_playlist_item(feed, title, url);
    last_playlist_ver = backend_playlist_version();
    last_ep_ver = backend_episodes_version();
    last_pl_active = backend_is_playlist_loop_active();
    last_pl_cur_idx = backend_playlist_current_index();
    render_playlist_ex(true);
}

static void confirm_clear_playlist_cb(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_current_target(e);
    uint16_t sel = lv_msgbox_get_active_btn(m);
    if (sel == LV_BTNMATRIX_BTN_NONE)
        return;
    lv_msgbox_close_async(m);
    if (sel == 1) {
        (void)backend_request_clear_playlist();
        last_playlist_ver = backend_playlist_version();
        last_ep_ver = backend_episodes_version();
        last_pl_active = backend_is_playlist_loop_active();
        last_pl_cur_idx = backend_playlist_current_index();
        cur_pl_page = 0;
        render_playlist();
    }
}

static void playlist_clear_clicked(lv_event_t *e)
{
    (void)e;
    if (backend_playlist_count() == 0)
        return;
    static const char *btns[] = {"取消", "清空", ""};
    lv_obj_t *m = lv_msgbox_create(NULL, "清空播放列表", "确定清空所有待播节目？", btns, false);
    style_modal(m);
    lv_obj_add_event_cb(m, confirm_clear_playlist_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

static void ep_playlist_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const pod_feed_t *f = backend_get_feed(cur_feed_idx);
    if (!f || idx >= f->ep_count)
        return;
    const pod_ep_t *ep = &f->eps[idx];
    char feed[64];
    char title[160];
    char url[512];
    int dur_sec = ep->duration_sec;
    snprintf(feed, sizeof(feed), "%s", f->title);
    snprintf(title, sizeof(title), "%s", ep->title);
    snprintf(url, sizeof(url), "%s", ep->url);

    bool added = backend_request_toggle_playlist(feed, title, url, dur_sec);
    last_ep_ver = backend_episodes_version();
    last_playlist_ver = backend_playlist_version();

    lv_obj_t *pl_b = lv_event_get_current_target(e);
    if (pl_b) {
        lv_obj_set_style_bg_color(pl_b, added ? lv_color_hex(0x2F261A) : lv_color_hex(0x283246), 0);
        lv_obj_set_style_border_color(pl_b, added ? COL_ACCENT : COL_BORDER, 0);
        lv_obj_t *ico = lv_obj_get_child(pl_b, 0);
        if (ico) {
            lv_label_set_text(ico, added ? LV_SYMBOL_OK : LV_SYMBOL_PLUS);
            lv_obj_set_style_text_color(ico, added ? COL_ACCENT : COL_TEXT, 0);
        }
    }
}

static void eps_toggle_batch(lv_event_t *e)
{
    (void)e;
    batch_mode = !batch_mode;
    memset(batch_sel, 0, sizeof(batch_sel));
    render_eps_ex(true);
}

static void eps_batch_download(lv_event_t *e)
{
    (void)e;
    const pod_feed_t *f = backend_get_feed(cur_feed_idx);
    if (!f)
        return;
    int selected_count = 0;
    for (unsigned int i = 0; i < f->ep_count; ++i)
        if (batch_sel[i])
            ++selected_count;
    if (selected_count == 0) {
        show_info_modal("下载", "请先勾选需要下载的单集");
        return;
    }
    backend_request_download_batch(f->title, f->eps, batch_sel, f->ep_count);
    batch_mode = false;
    memset(batch_sel, 0, sizeof(batch_sel));
    render_eps();
    show_info_modal("下载", "已将选中单集加入下载队列");
}

static void rcat_clicked(lv_event_t *e)
{
    stop_all_vscrolls();
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    cur_rcat_idx = (unsigned int)idx;
    cur_rst_page = 0;
    render_rstations();
    lv_scr_load(scr_rstations);
    lv_obj_update_layout(rst_list);
    ui_curved_list_refresh(rst_list);
}

static void rstation_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const radio_cat_t *c = backend_get_radio_cat(cur_rcat_idx);
    if (!c || idx >= c->station_count)
        return;
    const radio_station_t *st = &c->stations[idx];
    player_set_connecting_hint("radio", st->name, c->name);
    backend_request_play("radio", st->name, st->url, c->name);
    open_nowplaying(scr_rstations);
}

static void rstation_fav_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const radio_cat_t *c = backend_get_radio_cat(cur_rcat_idx);
    if (!c || idx >= c->station_count)
        return;
    char cat_name[48];
    char st_url[512];
    snprintf(cat_name, sizeof(cat_name), "%s", c->name);
    snprintf(st_url, sizeof(st_url), "%s", c->stations[idx].url);
    (void)backend_request_toggle_radio_favorite(cat_name, st_url);
    last_radio_ver = backend_radios_version();
    render_rstations();
}

static void dl_play_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const offline_item_t *it = backend_get_download((unsigned int)idx);
    if (!it)
        return;
    const char *target = it->url[0] ? it->url : it->path;
    player_set_connecting_hint("podcast", it->title, it->feed);
    backend_request_play("podcast", it->title, target, it->feed);
    open_nowplaying(scr_downloads);
}

static void confirm_del_cb(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_current_target(e);
    uint16_t sel = lv_msgbox_get_active_btn(m);
    if (sel == LV_BTNMATRIX_BTN_NONE)
        return;
    lv_msgbox_close_async(m);
    if (sel == 1) {
        backend_request_delete_download(pending_del_item.feed, pending_del_item.title,
                                        pending_del_item.url, pending_del_item.path);
    }
}

static void dl_del_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const offline_item_t *it = backend_get_download((unsigned int)idx);
    if (!it)
        return;
    pending_del_item = *it;
    static const char *btns[] = {"取消", "删除", ""};
    lv_obj_t *m = lv_msgbox_create(NULL, "确认删除", it->title, btns, false);
    style_modal(m);
    lv_obj_add_event_cb(m, confirm_del_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

static void confirm_del_task_cb(lv_event_t *e)
{
    lv_obj_t *m = lv_event_get_current_target(e);
    uint16_t sel = lv_msgbox_get_active_btn(m);
    if (sel == LV_BTNMATRIX_BTN_NONE)
        return;
    lv_msgbox_close_async(m);
    if (sel == 1)
        backend_request_delete_task(pending_del_task.feed, pending_del_task.title);
}

static void dlst_pause_all_clicked(lv_event_t *e)
{
    (void)e;
    backend_request_pause_all_downloads();
}

static void dlst_task_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const dl_status_t *ds = backend_get_dl_status();
    if (!ds || idx >= ds->task_count)
        return;
    const dl_task_t *t = &ds->tasks[idx];
    if (strcmp(t->status, "downloading") == 0 || strcmp(t->status, "queued") == 0) {
        backend_request_pause_download(t->feed, t->title);
    } else if (strcmp(t->status, "paused") == 0 ||
               strcmp(t->status, "failed") == 0 ||
               strcmp(t->status, "cancelled") == 0) {
        backend_request_resume_download(t->feed, t->title);
    }
}

static void dlst_del_clicked(lv_event_t *e)
{
    uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
    const dl_status_t *ds = backend_get_dl_status();
    if (!ds || idx >= ds->task_count)
        return;
    pending_del_task = ds->tasks[idx];
    static const char *btns[] = {"取消", "删除", ""};
    lv_obj_t *m = lv_msgbox_create(NULL, "删除下载任务", pending_del_task.title, btns, false);
    style_modal(m);
    lv_obj_add_event_cb(m, confirm_del_task_cb, LV_EVENT_VALUE_CHANGED, NULL);
}

/* --- Now playing callbacks --- */
static void np_play_toggle(lv_event_t *e) { (void)e; player_toggle_pause(); update_nowplaying(); }
static void np_stop_click(lv_event_t *e) { (void)e; backend_stop_playlist_loop(); player_request_stop(); update_nowplaying(); }
static void np_rew_click(lv_event_t *e) { (void)e; player_seek_relative(-15); update_nowplaying(); }
static void np_fwd_click(lv_event_t *e) { (void)e; player_seek_relative(30); update_nowplaying(); }

static void np_vol_btn_clicked(lv_event_t *e)
{
    (void)e;
    np_vol_arc_mode = !np_vol_arc_mode;
    arc_dragging = false;
    arc_value_changed = false;
    if (np_vol_arc_mode) {
        np_vol_arc_at = mono_ms();
    } else if (vol_sync_pending) {
        vol_sync_pending = false;
        app_sync_system_volume();
    }
    update_nowplaying();
}

static void np_arc_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        arc_dragging = true;
        arc_value_changed = false;
        if (np_vol_arc_mode)
            np_vol_arc_at = mono_ms();
    } else if (code == LV_EVENT_VALUE_CHANGED) {
        arc_value_changed = true;
        if (np_vol_arc_mode) {
            int16_t v = lv_arc_get_value(np_arc);
            if (v < 0)
                v = 0;
            if (v > (int16_t)APP_VOLUME_MAX)
                v = (int16_t)APP_VOLUME_MAX;
            app_set_volume((unsigned int)v);
            vol_sync_pending = true;
            np_vol_arc_at = mono_ms();
            sync_vol_widgets((unsigned int)v);
        } else if (arc_dragging && np_time_lbl) {
            int sec = np_arc_to_sec(lv_arc_get_value(np_arc));
            char tl[16], tr[16];
            fmt_mmss(sec, tl, sizeof(tl));
            if (np_arc_dur_cache > 0)
                fmt_mmss(np_arc_dur_cache, tr, sizeof(tr));
            else
                snprintf(tr, sizeof(tr), "--:--");
            lv_label_set_text_fmt(np_time_lbl, "%s / %s", tl, tr);
        }
    } else if (code == LV_EVENT_RELEASED) {
        bool did_change = arc_value_changed;
        arc_dragging = false;
        arc_value_changed = false;
        if (np_vol_arc_mode) {
            np_vol_arc_at = mono_ms();
            if (vol_sync_pending) {
                vol_sync_pending = false;
                app_sync_system_volume();
            }
        } else if (did_change) {
            int val = np_arc_to_sec(lv_arc_get_value(np_arc));
            player_request_seek(val);
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        arc_dragging = false;
        arc_value_changed = false;
        if (np_vol_arc_mode) {
            np_vol_arc_at = mono_ms();
            if (vol_sync_pending) {
                vol_sync_pending = false;
                app_sync_system_volume();
            }
        } else {
            update_nowplaying();
        }
    }
}

static void np_vol_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int next = (int)app_get_volume() + delta;
    if (next < 0)
        next = 0;
    if (next > (int)APP_VOLUME_MAX)
        next = (int)APP_VOLUME_MAX;
    app_set_volume((unsigned int)next);
    vol_sync_pending = true;
    sync_vol_widgets((unsigned int)next);
    update_settings_labels();
}

static void vol_slider_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *slider = lv_event_get_target(e);
    if (code == LV_EVENT_VALUE_CHANGED) {
        int32_t v = lv_slider_get_value(slider);
        if (v < 0)
            v = 0;
        if (v > (int32_t)APP_VOLUME_MAX)
            v = (int32_t)APP_VOLUME_MAX;
        app_set_volume((unsigned int)v);
        sync_vol_widgets((unsigned int)v);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        vol_sync_pending = false;
        app_sync_system_volume();
    }
}

static void style_vol_slider(lv_obj_t *s)
{
    lv_slider_set_range(s, 0, (int32_t)APP_VOLUME_MAX);
    lv_obj_clear_flag(s, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_color(s, lv_color_hex(0x2D3548), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, lv_color_hex(0xFFF3D6), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, 4, LV_PART_KNOB);
    lv_obj_add_event_cb(s, vol_slider_event, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s, vol_slider_event, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s, vol_slider_event, LV_EVENT_PRESS_LOST, NULL);
}

static lv_obj_t *make_vol_btn(lv_obj_t *parent, const char *txt, lv_coord_t w, lv_coord_t h,
                              lv_color_t bg, int delta)
{
    lv_obj_t *b = make_btn(parent, txt, w, h, bg, font_md, np_vol_delta, (void *)(intptr_t)delta);
    lv_obj_add_event_cb(b, np_vol_delta, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)delta);
    lv_obj_add_event_cb(b, vol_btn_release_cb, LV_EVENT_RELEASED, NULL);
    return b;
}

/* Settings callbacks */
static void set_bri_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int next = (int)cur_brightness + delta;
    if (next < APP_MIN_BRIGHTNESS)
        next = APP_MIN_BRIGHTNESS;
    if (next > 100)
        next = 100;
    if (disc_hw_backlight_set((unsigned int)next) == 0)
        cur_brightness = (unsigned int)next;
    update_settings_labels();
}

static void set_auto_sleep_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int cur = backend_get_auto_sleep_sec();
    int cur_idx = 1; /* default 60s */
    for (unsigned int i = 0; i < auto_sleep_preset_count; ++i) {
        if (auto_sleep_presets[i] == cur) {
            cur_idx = (int)i;
            break;
        }
    }
    int next_idx = (cur_idx + delta) % (int)auto_sleep_preset_count;
    if (next_idx < 0)
        next_idx += (int)auto_sleep_preset_count;
    backend_request_set_auto_sleep_sec(auto_sleep_presets[next_idx]);
    update_settings_labels();
}

static void set_bt_codec_toggle(lv_event_t *e)
{
    (void)e;
    char cur[16];
    backend_get_bt_codec(cur, sizeof(cur));
    const char *next = (strcasecmp(cur, "aac") == 0) ? "sbc" : "aac";
    backend_request_set_bt_codec(next);
    update_settings_labels();
    if (wireless_bt_running()) {
        wireless_stop_bt_async();
        bt_restart_pending = true;
    }
}

static void set_dsee_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int cur = backend_get_dsee_mode();
    int next = (cur + delta) % 4;
    if (next < 0)
        next += 4;
    backend_request_set_dsee_mode(next);
    update_settings_labels();
}

static void set_dsee_upsample_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int cur = backend_get_dsee_upsample();
    int next = (cur + delta) % 3;
    if (next < 0)
        next += 3;
    backend_request_set_dsee_upsample(next);
    update_settings_labels();
}

static void format_dl_limit(int kbps, char *buf, size_t sz)
{
    if (!buf || sz == 0)
        return;
    if (kbps <= 0)
        snprintf(buf, sz, "不限");
    else if (kbps < 1024)
        snprintf(buf, sz, "%dK", kbps);
    else if ((kbps % 1024) == 0)
        snprintf(buf, sz, "%dM", kbps / 1024);
    else
        snprintf(buf, sz, "%.1fM", (double)kbps / 1024.0);
}

static void set_dl_limit_delta(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int cur = backend_get_play_dl_limit_kbps();
    unsigned int best_idx = 0;
    int best_diff = 0x7fffffff;
    for (unsigned int i = 0; i < dl_limit_preset_count; ++i) {
        int pv = dl_limit_presets[i];
        int diff;
        if (pv == 0 && cur == 0) {
            best_idx = i;
            break;
        }
        if (pv == 0 || cur == 0)
            continue;
        diff = cur > pv ? cur - pv : pv - cur;
        if (diff < best_diff) {
            best_diff = diff;
            best_idx = i;
        }
    }
    if (cur == 0)
        best_idx = dl_limit_preset_count - 1U;
    int next_idx = (int)best_idx + delta;
    if (next_idx < 0)
        next_idx = 0;
    if (next_idx >= (int)dl_limit_preset_count)
        next_idx = (int)dl_limit_preset_count - 1;
    backend_request_set_play_dl_limit_kbps(dl_limit_presets[next_idx]);
    update_settings_labels();
}

static void show_about(lv_event_t *e)
{
    (void)e;
    char fw[32];
    read_fw_version(fw, sizeof(fw));
    char msg[160];
    snprintf(msg, sizeof(msg), "播客收音机 v%s\n固件版本: %s\n音频引擎: FFmpeg 4.2 / DSEE HX\n数据目录: TF 卡 apps/", APP_VERSION, fw);
    show_info_modal("关于", msg);
}

/* --- Renderers --- */
static void update_settings_labels(void)
{
    unsigned int v = app_get_volume();
    bool is_bt = app_volume_is_bluetooth();
    lv_color_t col = is_bt ? COL_BT_BLUE : COL_ACCENT;

    if (set_vol_name_lbl)
        set_label_if_changed(set_vol_name_lbl, is_bt ? "蓝牙音量" : "有线音量");
    if (set_vol_lbl) {
        lv_label_set_text_fmt(set_vol_lbl, "%u / %u", v, APP_VOLUME_MAX);
        lv_obj_set_style_text_color(set_vol_lbl, col, 0);
    }
    if (set_vol_slider) {
        lv_obj_set_style_bg_color(set_vol_slider, col, LV_PART_INDICATOR);
        if (!lv_obj_has_state(set_vol_slider, LV_STATE_PRESSED))
            lv_slider_set_value(set_vol_slider, (int32_t)v, LV_ANIM_OFF);
    }
    if (set_bri_lbl)
        lv_label_set_text_fmt(set_bri_lbl, "%u%%", cur_brightness);
    if (set_sleep_lbl) {
        int s = backend_get_auto_sleep_sec();
        const char *stxt = (s <= 0) ? "常亮" : ((s == 30) ? "30秒" : "60秒");
        set_label_if_changed(set_sleep_lbl, stxt);
    }
    if (set_bt_codec_lbl) {
        char codec[16];
        backend_get_bt_codec(codec, sizeof(codec));
        set_label_if_changed(set_bt_codec_lbl, (strcasecmp(codec, "aac") == 0) ? "AAC" : "SBC");
    }
    if (set_dsee_lbl) {
        int dm = backend_get_dsee_mode();
        const char *dtxt = (dm == DSEE_PROFILE_STRONG) ? "强力"
                         : ((dm == DSEE_PROFILE_STANDARD) ? "标准"
                         : ((dm == DSEE_PROFILE_VOICE) ? "人声" : "关"));
        lv_color_t dcol = (dm == DSEE_PROFILE_STRONG) ? lv_color_hex(0xFF7A45)
                        : ((dm == DSEE_PROFILE_STANDARD) ? COL_ACCENT
                        : ((dm == DSEE_PROFILE_VOICE) ? COL_GREEN : COL_MUTED));
        set_label_if_changed(set_dsee_lbl, dtxt);
        lv_obj_set_style_text_color(set_dsee_lbl, dcol, 0);
    }
    if (set_dsee_up_lbl) {
        int dm = backend_get_dsee_mode();
        int up = backend_get_dsee_upsample();
        const char *utxt = (up == DSEE_UPSAMPLE_4X) ? "4x"
                         : ((up == DSEE_UPSAMPLE_2X) ? "2x" : "关");
        lv_color_t ucol = (dm == DSEE_PROFILE_OFF || up == DSEE_UPSAMPLE_OFF)
                              ? COL_MUTED
                              : ((up == DSEE_UPSAMPLE_4X) ? lv_color_hex(0xFF7A45) : COL_ACCENT);
        set_label_if_changed(set_dsee_up_lbl, utxt);
        lv_obj_set_style_text_color(set_dsee_up_lbl, ucol, 0);
    }
    if (set_dl_limit_lbl) {
        char lbuf[16];
        format_dl_limit(backend_get_play_dl_limit_kbps(), lbuf, sizeof(lbuf));
        set_label_if_changed(set_dl_limit_lbl, lbuf);
    }
}

static void set_single_line_label(lv_obj_t *lbl, const char *txt)
{
    char buf[256];
    size_t j = 0;
    if (txt) {
        for (size_t i = 0; txt[i] && j + 1 < sizeof(buf); ++i) {
            char c = txt[i];
            buf[j++] = (c == '\r' || c == '\n') ? ' ' : c;
        }
    }
    buf[j] = '\0';
    set_label_if_changed(lbl, buf);
}

static void update_home(void)
{
    if (!scr_home)
        return;

    bool wr = false, wc = false;
    char ip[32], ssid[64];
    app_get_wifi_state(&wr, &wc, ip, sizeof(ip), ssid, sizeof(ssid));

    player_snapshot_t snap;
    player_get_snapshot(&snap);
    bool active = (snap.title[0] != '\0' && snap.state != PLAYER_STOPPED);

    bool bt_en = false, bt_ready = false, bt_conn = false;
    app_get_bt_state(&bt_en, &bt_ready, &bt_conn, NULL, 0, NULL, 0);

    bool toast_active = (bt_toast_text[0] != '\0' && (int32_t)(bt_toast_until_ms - mono_ms()) > 0);
    if (!toast_active)
        bt_toast_text[0] = '\0';

    if (active) {
        set_single_line_label(home_np_title, snap.title);
        if (toast_active) {
            set_single_line_label(home_np_sub, bt_toast_text);
            lv_obj_set_style_text_color(home_np_sub, bt_conn ? COL_BT_BLUE : COL_ACCENT, 0);
        } else {
            const char *st = snap.state == PLAYER_PLAYING ? "播放中" :
                             snap.state == PLAYER_PAUSED ? "已暂停" :
                             snap.state == PLAYER_CONNECTING ? "连接中" :
                             snap.state == PLAYER_FINISHED ? "已播完" : "播放失败";
            char sub_buf[160];
            if (snap.subtitle[0])
                snprintf(sub_buf, sizeof(sub_buf), "%s · %s", st, snap.subtitle);
            else
                snprintf(sub_buf, sizeof(sub_buf), "%s", st);
            set_single_line_label(home_np_sub, sub_buf);
            lv_obj_set_style_text_color(home_np_sub, COL_ACCENT, 0);
        }
        if (home_disc_dot) {
            lv_color_t dot_col = snap.state == PLAYER_PLAYING ? COL_GREEN :
                                 snap.state == PLAYER_ERROR ? COL_RED : COL_ACCENT;
            lv_obj_set_style_bg_color(home_disc_dot, dot_col, 0);
        }
    } else {
        if (app.audio_enabled && !app.audio) {
            set_single_line_label(home_np_title, "正在初始化音频...");
            set_single_line_label(home_np_sub, toast_active ? bt_toast_text : "请稍候");
            lv_obj_set_style_text_color(home_np_sub, toast_active && bt_conn ? COL_BT_BLUE : COL_ACCENT, 0);
        } else {
            set_single_line_label(home_np_title, "播客收音机");
            if (toast_active) {
                set_single_line_label(home_np_sub, bt_toast_text);
                lv_obj_set_style_text_color(home_np_sub, bt_conn ? COL_BT_BLUE : COL_ACCENT, 0);
            } else {
                char net_buf[96];
                if (wc && ssid[0])
                    snprintf(net_buf, sizeof(net_buf), "Wi-Fi: %s", ssid);
                else if (wc)
                    snprintf(net_buf, sizeof(net_buf), "Wi-Fi 已连接");
                else if (wr)
                    snprintf(net_buf, sizeof(net_buf), "Wi-Fi 未连接");
                else
                    snprintf(net_buf, sizeof(net_buf), "Wi-Fi 连接中...");
                set_single_line_label(home_np_sub, net_buf);
                lv_obj_set_style_text_color(home_np_sub, COL_ACCENT, 0);
            }
        }
        if (home_disc_dot)
            lv_obj_set_style_bg_color(home_disc_dot, lv_color_hex(0x4C5870), 0);
    }

    if (home_play_lbl)
        set_label_if_changed(home_play_lbl, snap.state == PLAYER_PLAYING ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    if (home_dl_badge) {
        const dl_status_t *ds = backend_get_dl_status();
        if (ds->active > 0)
            lv_label_set_text_fmt(home_dl_badge, "任务 %d%%", ds->pct);
        else
            set_label_if_changed(home_dl_badge, "下载任务");
    }

    if (home_bt_btn && home_bt_lbl) {
        if (bt_conn) {
            lv_obj_set_style_bg_color(home_bt_btn, lv_color_hex(0x1E3352), 0);
            lv_obj_set_style_border_color(home_bt_btn, COL_BT_BLUE, 0);
            lv_obj_set_style_text_color(home_bt_lbl, COL_BT_BLUE, 0);
        } else if (bt_en || bt_busy) {
            lv_obj_set_style_bg_color(home_bt_btn, lv_color_hex(0x2F261A), 0);
            lv_obj_set_style_border_color(home_bt_btn, COL_ACCENT, 0);
            lv_obj_set_style_text_color(home_bt_lbl, COL_ACCENT, 0);
        } else {
            lv_obj_set_style_bg_color(home_bt_btn, lv_color_hex(0x1E2536), 0);
            lv_obj_set_style_border_color(home_bt_btn, COL_BORDER, 0);
            lv_obj_set_style_text_color(home_bt_lbl, COL_MUTED, 0);
        }
    }
}

static void update_nowplaying(void)
{
    if (!scr_np)
        return;

    player_snapshot_t snap;
    player_get_snapshot(&snap);
    bool is_pod = strcmp(snap.media_type, "podcast") == 0;
    bool is_bt = app_volume_is_bluetooth();
    unsigned int vol = app_get_volume();
    lv_color_t vol_col = is_bt ? COL_BT_BLUE : COL_ACCENT;

    if (np_vol_arc_mode) {
        set_label_if_changed(np_badge_lbl, is_bt ? "蓝牙音量弧" : "有线音量弧");
        lv_obj_set_style_text_color(np_badge_lbl, vol_col, 0);
        lv_obj_set_style_bg_color(np_badge_pill, is_bt ? lv_color_hex(0x182A44) : lv_color_hex(0x2E2417), 0);
        lv_obj_set_style_border_color(np_badge_pill, vol_col, 0);
    } else {
        bool show_dsee = snap.dsee_active &&
                         (snap.state == PLAYER_PLAYING || snap.state == PLAYER_PAUSED);
        if (show_dsee) {
            bool is_up = ((snap.dsee_eff_mode == DSEE_MODE_HX_2X &&
                           (snap.out_rate == 88200U || snap.out_rate == 96000U)) ||
                          (snap.dsee_eff_mode == DSEE_MODE_HX_4X &&
                           (snap.out_rate == 176400U || snap.out_rate == 192000U)));
            const char *btxt;
            if (is_up) {
                const char *src = (is_pod && backend_is_playlist_loop_active()) ? "循环"
                                : (is_pod ? "播客" : "电台");
                const char *rtxt = (snap.out_rate == 192000U) ? "192k"
                                 : ((snap.out_rate == 176400U) ? "176.4k"
                                 : ((snap.out_rate == 96000U) ? "96k" : "88.2k"));
                char bbuf[32];
                snprintf(bbuf, sizeof(bbuf), "%s · %s", src, rtxt);
                set_label_if_changed(np_badge_lbl, bbuf);
            } else {
                if (is_pod && backend_is_playlist_loop_active())
                    btxt = "循环 · DSEE";
                else if (snap.bt_active)
                    btxt = "蓝牙 · DSEE";
                else
                    btxt = is_pod ? "播客 · DSEE" : "电台 · DSEE";
                set_label_if_changed(np_badge_lbl, btxt);
            }
        } else if (is_pod && backend_is_playlist_loop_active()) {
            set_label_if_changed(np_badge_lbl, snap.bt_active ? "列表循环 · 蓝牙" : "列表循环 · 本机");
        } else if (snap.bt_active) {
            set_label_if_changed(np_badge_lbl, is_pod ? "播客 · 蓝牙" : "电台 · 蓝牙");
        } else {
            set_label_if_changed(np_badge_lbl, is_pod ? "播客 · 本机" : "电台 · 本机");
        }
        lv_color_t badge_col = is_pod ? COL_ACCENT : COL_GREEN;
        lv_obj_set_style_text_color(np_badge_lbl, badge_col, 0);
        lv_obj_set_style_bg_color(np_badge_pill, is_pod ? lv_color_hex(0x272017) : lv_color_hex(0x162A22), 0);
        lv_obj_set_style_border_color(np_badge_pill, COL_BORDER, 0);
    }

    const char *new_title = snap.title[0] ? snap.title : "未在播放";
    if (strcmp(last_np_title, new_title) != 0) {
        snprintf(last_np_title, sizeof(last_np_title), "%s", new_title);
        lv_label_set_text(np_title_lbl, new_title);
        setup_vscroll_label(np_title_clip, np_title_lbl, LV_ALIGN_CENTER, LV_ALIGN_TOP_MID);
    }
    const char *st_text = "已停止";
    lv_color_t st_col = COL_MUTED;
    switch (snap.state) {
    case PLAYER_CONNECTING: st_text = "缓冲中..."; st_col = COL_ACCENT; break;
    case PLAYER_PLAYING:    st_text = "正在播放"; st_col = COL_GREEN; break;
    case PLAYER_PAUSED:     st_text = "已暂停"; st_col = COL_ACCENT; break;
    case PLAYER_FINISHED:   st_text = "已播完"; st_col = COL_MUTED; break;
    case PLAYER_ERROR:      st_text = snap.error_msg[0] ? snap.error_msg : "播放失败"; st_col = COL_RED; break;
    default: break;
    }

    bool show_sub = (snap.subtitle[0] != '\0' && snap.state != PLAYER_ERROR);
    if (show_sub) {
        set_label_if_changed(np_sub_lbl, snap.subtitle);
        lv_coord_t sw = lv_txt_get_width(snap.subtitle, (uint32_t)strlen(snap.subtitle),
                                         font_sm, 0, LV_TEXT_FLAG_NONE) + 4;
        if (sw > 136)
            sw = 136;
        if (sw < 16)
            sw = 16;
        lv_obj_set_width(np_sub_lbl, sw);
        lv_obj_clear_flag(np_sub_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(np_meta_sep, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(np_sub_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(np_meta_sep, LV_OBJ_FLAG_HIDDEN);
    }

    set_label_if_changed(np_state_lbl, st_text);
    lv_coord_t stw = lv_txt_get_width(st_text, (uint32_t)strlen(st_text),
                                      font_sm, 0, LV_TEXT_FLAG_NONE) + 4;
    lv_coord_t st_max = (snap.state == PLAYER_ERROR) ? 236 : 88;
    if (stw > st_max)
        stw = st_max;
    if (stw < 16)
        stw = 16;
    lv_obj_set_width(np_state_lbl, stw);
    lv_obj_set_style_text_color(np_state_lbl, st_col, 0);

    set_label_if_changed(np_play_lbl, snap.state == PLAYER_PLAYING ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    if (np_vol_btn && np_vol_ico && np_vol_lbl) {
        if (np_vol_arc_mode) {
            lv_obj_set_style_bg_color(np_vol_btn, vol_col, 0);
            lv_obj_set_style_border_color(np_vol_btn, vol_col, 0);
            lv_obj_set_style_text_color(np_vol_ico, COL_ACCENT_DARK, 0);
            lv_obj_set_style_text_color(np_vol_lbl, COL_ACCENT_DARK, 0);
            lv_label_set_text_fmt(np_vol_lbl, "外环调音 %u", vol);
        } else {
            lv_obj_set_style_bg_color(np_vol_btn, COL_CARD, 0);
            lv_obj_set_style_border_color(np_vol_btn, COL_BORDER, 0);
            lv_obj_set_style_text_color(np_vol_ico, is_bt ? COL_BT_BLUE : COL_TEXT, 0);
            lv_obj_set_style_text_color(np_vol_lbl, COL_TEXT, 0);
            lv_label_set_text_fmt(np_vol_lbl, "%u", vol);
        }
    }

    if (is_pod) {
        lv_obj_clear_flag(np_rew_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(np_fwd_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(np_rew_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(np_fwd_btn, LV_OBJ_FLAG_HIDDEN);
    }

    if (np_vol_arc_mode) {
        lv_obj_add_flag(np_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_color(np_arc, vol_col, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(np_arc, LV_OPA_COVER, LV_PART_KNOB);
        lv_obj_set_style_bg_color(np_arc, lv_color_hex(0xFFF3D6), LV_PART_KNOB);
        lv_obj_set_style_border_width(np_arc, 2, LV_PART_KNOB);
        lv_obj_set_style_border_color(np_arc, vol_col, LV_PART_KNOB);
        lv_arc_set_range(np_arc, 0, (int16_t)APP_VOLUME_MAX);
        if (!arc_dragging)
            lv_arc_set_value(np_arc, (int16_t)vol);
        lv_label_set_text_fmt(np_time_lbl, "%s音量 %u / %u", is_bt ? "蓝牙" : "有线", vol, APP_VOLUME_MAX);
        lv_obj_set_style_text_color(np_time_lbl, vol_col, 0);
    } else if (is_pod) {
        int max_d = snap.dur_sec > 0 ? snap.dur_sec : (snap.pos_sec > 0 ? snap.pos_sec : 100);
        np_arc_dur_cache = max_d;
        np_arc_scaled = max_d > 30000;

        lv_obj_add_flag(np_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_color(np_arc, COL_ACCENT, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(np_arc, LV_OPA_COVER, LV_PART_KNOB);
        lv_obj_set_style_bg_color(np_arc, lv_color_hex(0xFFF3D6), LV_PART_KNOB);
        lv_obj_set_style_border_width(np_arc, 2, LV_PART_KNOB);
        lv_obj_set_style_border_color(np_arc, COL_ACCENT, LV_PART_KNOB);
        lv_arc_set_range(np_arc, 0, np_arc_scaled ? 1000 : (int16_t)max_d);

        if (!arc_dragging) {
            lv_arc_set_value(np_arc, sec_to_np_arc(snap.pos_sec));
            char tl[16], tr[16];
            fmt_mmss(snap.pos_sec, tl, sizeof(tl));
            if (snap.dur_sec > 0)
                fmt_mmss(snap.dur_sec, tr, sizeof(tr));
            else
                snprintf(tr, sizeof(tr), "--:--");
            lv_label_set_text_fmt(np_time_lbl, "%s / %s", tl, tr);
            lv_obj_set_style_text_color(np_time_lbl, COL_TEXT, 0);
        }
    } else {
        lv_obj_clear_flag(np_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_color(np_arc, COL_GREEN, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(np_arc, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_border_width(np_arc, 0, LV_PART_KNOB);
        lv_arc_set_range(np_arc, 0, 100);
        lv_arc_set_value(np_arc, 100);

        char tl[16];
        fmt_mmss(snap.pos_sec, tl, sizeof(tl));
        lv_label_set_text_fmt(np_time_lbl, "[直播] %s", tl);
        lv_obj_set_style_text_color(np_time_lbl, COL_GREEN, 0);
    }
}

static void render_feeds(void)
{
    feed_drag_reset_visuals();
    feed_vscroll_count = 0;
    if (vscroll_dirty_list == feeds_list) {
        vscroll_dirty = false;
        vscroll_dirty_list = NULL;
    }
    lv_obj_clean(feeds_list);
    lv_obj_scroll_to_y(feeds_list, 0, LV_ANIM_OFF);

    /* Top dual-pill action row: Playlist | Discover */
    {
        lv_obj_t *act_row = lv_obj_create(feeds_list);
        lv_obj_clear_flag(act_row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(act_row, 296, 48);
        lv_obj_set_style_bg_opa(act_row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(act_row, 0, 0);
        lv_obj_set_style_pad_all(act_row, 0, 0);
        lv_obj_set_style_pad_column(act_row, 8, 0);
        lv_obj_set_flex_flow(act_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(act_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t *pl_btn = lv_btn_create(act_row);
        lv_obj_set_size(pl_btn, 144, 46);
        lv_obj_set_style_bg_color(pl_btn, lv_color_hex(0x231E17), 0);
        lv_obj_set_style_border_width(pl_btn, 1, 0);
        lv_obj_set_style_border_color(pl_btn, lv_color_hex(0x6B4F28), 0);
        lv_obj_set_style_radius(pl_btn, 18, 0);
        lv_obj_set_style_shadow_width(pl_btn, 0, 0);
        lv_obj_set_style_pad_hor(pl_btn, 10, 0);
        lv_obj_set_style_pad_column(pl_btn, 5, 0);
        lv_obj_set_flex_flow(pl_btn, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(pl_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(pl_btn, go_playlist, LV_EVENT_CLICKED, NULL);

        lv_obj_t *ico = lv_label_create(pl_btn);
        lv_obj_add_flag(ico, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_label_set_text(ico, LV_SYMBOL_LIST);
        lv_obj_set_style_text_font(ico, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(ico, COL_ACCENT, 0);

        lv_obj_t *pt = lv_label_create(pl_btn);
        lv_obj_add_flag(pt, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_text_font(pt, font_sm, 0);
        lv_obj_set_style_text_color(pt, COL_TEXT, 0);
        lv_label_set_text_fmt(pt, "列表 %u", backend_playlist_count());

        lv_obj_t *disc_btn = lv_btn_create(act_row);
        lv_obj_set_size(disc_btn, 144, 46);
        lv_obj_set_style_bg_color(disc_btn, lv_color_hex(0x231E17), 0);
        lv_obj_set_style_border_width(disc_btn, 1, 0);
        lv_obj_set_style_border_color(disc_btn, COL_ACCENT, 0);
        lv_obj_set_style_radius(disc_btn, 18, 0);
        lv_obj_set_style_shadow_width(disc_btn, 0, 0);
        lv_obj_set_style_pad_hor(disc_btn, 10, 0);
        lv_obj_set_style_pad_column(disc_btn, 5, 0);
        lv_obj_set_flex_flow(disc_btn, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(disc_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(disc_btn, go_discover, LV_EVENT_CLICKED, NULL);

        lv_obj_t *dico = lv_label_create(disc_btn);
        lv_obj_add_flag(dico, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_label_set_text(dico, LV_SYMBOL_PLUS);
        lv_obj_set_style_text_font(dico, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(dico, COL_ACCENT, 0);

        lv_obj_t *dt = lv_label_create(disc_btn);
        lv_obj_add_flag(dt, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_style_text_font(dt, font_sm, 0);
        lv_obj_set_style_text_color(dt, COL_ACCENT, 0);
        lv_label_set_text(dt, "发现播客");
    }

    unsigned int n = backend_feed_count();
    if (n == 0) {
        if (feeds_pager_bar)
            lv_obj_add_flag(feeds_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(feeds_list, 264);
        lv_obj_set_style_pad_bottom(feeds_list, 44, 0);
        lv_obj_t *l = lv_label_create(feeds_list);
        lv_label_set_text(l, "暂无播客订阅\n点击「发现播客」在线搜索");
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        lv_obj_update_layout(feeds_list);
        ui_curved_list_refresh(feeds_list);
        return;
    }

    unsigned int total_pages = (n + FEED_PAGE_SIZE - 1U) / FEED_PAGE_SIZE;
    if (cur_feed_page >= total_pages)
        cur_feed_page = total_pages - 1U;
    unsigned int start = cur_feed_page * FEED_PAGE_SIZE;
    unsigned int end = start + FEED_PAGE_SIZE;
    if (end > n)
        end = n;

    if (total_pages > 1U && feeds_pager_bar) {
        lv_obj_set_height(feeds_list, 206);
        lv_obj_set_style_pad_bottom(feeds_list, 10, 0);
        lv_obj_clear_flag(feeds_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(feeds_page_lbl, "%u/%u", cur_feed_page + 1U, total_pages);
        set_btn_enabled(feeds_prev_btn, cur_feed_page > 0U);
        set_btn_enabled(feeds_next_btn, cur_feed_page + 1U < total_pages);
    } else {
        if (feeds_pager_bar)
            lv_obj_add_flag(feeds_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(feeds_list, 264);
        lv_obj_set_style_pad_bottom(feeds_list, 44, 0);
    }

    lv_coord_t feed_clip_h = 2 * lv_font_get_line_height(font_md) + 2;
    lv_coord_t feed_row_h = feed_clip_h + 12;

    for (unsigned int i = start; i < end; ++i) {
        const pod_feed_t *f = backend_get_feed(i);
        lv_obj_t *row = lv_btn_create(feeds_list);
        lv_obj_set_size(row, 296, feed_row_h);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_style_pad_column(row, 8, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, feed_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        lv_obj_add_event_cb(row, feed_long_press, LV_EVENT_LONG_PRESSED, (void *)(uintptr_t)i);
        lv_obj_add_event_cb(row, feed_drag_pressing, LV_EVENT_PRESSING, (void *)(uintptr_t)i);
        lv_obj_add_event_cb(row, feed_drag_end, LV_EVENT_RELEASED, (void *)(uintptr_t)i);
        lv_obj_add_event_cb(row, feed_drag_end, LV_EVENT_PRESS_LOST, (void *)(uintptr_t)i);

        lv_obj_t *clip = lv_obj_create(row);
        lv_obj_clear_flag(clip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(clip, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_flex_grow(clip, 1);
        lv_obj_set_height(clip, feed_clip_h);
        lv_obj_set_style_bg_opa(clip, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(clip, 0, 0);
        lv_obj_set_style_pad_all(clip, 0, 0);

        lv_obj_t *t = lv_label_create(clip);
        lv_obj_add_flag(t, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(t, font_md, 0);
        lv_obj_set_style_text_line_space(t, 1, 0);
        lv_obj_set_style_text_color(t, COL_TEXT, 0);
        lv_label_set_text(t, f->title);
        if (feed_vscroll_count < FEED_PAGE_SIZE) {
            feed_clips[feed_vscroll_count] = clip;
            feed_lbls[feed_vscroll_count] = t;
            ++feed_vscroll_count;
        }

        lv_obj_t *c = lv_label_create(row);
        lv_obj_set_style_text_font(c, font_sm, 0);
        lv_obj_set_style_text_color(c, COL_ACCENT, 0);
        lv_label_set_text_fmt(c, "%u集", f->ep_count);
    }
    lv_obj_update_layout(feeds_list);
    ui_curved_list_refresh(feeds_list);
    list_vscroll_refresh(feeds_list);
}

static void render_eps_ex(bool keep_scroll)
{
    lv_coord_t prev_y = keep_scroll ? lv_obj_get_scroll_y(eps_list) : 0;
    ep_vscroll_count = 0;
    if (vscroll_dirty_list == eps_list) {
        vscroll_dirty = false;
        vscroll_dirty_list = NULL;
    }
    lv_obj_clean(eps_list);
    if (!keep_scroll)
        lv_obj_scroll_to_y(eps_list, 0, LV_ANIM_OFF);
    const pod_feed_t *f = backend_get_feed(cur_feed_idx);
    if (!f) {
        lv_label_set_text(eps_title_lbl, "播客");
        lv_obj_add_flag(eps_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(eps_batch_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    set_label_if_changed(eps_batch_lbl, batch_mode ? "取消" : "下载");
    if (batch_mode) {
        int sel_cnt = 0;
        for (unsigned int i = 0; i < f->ep_count; ++i)
            if (batch_sel[i])
                ++sel_cnt;
        lv_label_set_text_fmt(eps_title_lbl, "已选%d集", sel_cnt);
    } else {
        set_label_if_changed(eps_title_lbl, f->title);
    }

    if (f->ep_count == 0) {
        lv_obj_add_flag(eps_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(eps_batch_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(eps_list, 264);
        lv_obj_set_style_pad_bottom(eps_list, 44, 0);
        lv_obj_t *empty = lv_label_create(eps_list);
        lv_label_set_text(empty, "暂无单集");
        lv_obj_set_style_text_font(empty, font_sm, 0);
        lv_obj_set_style_text_color(empty, COL_MUTED, 0);
        return;
    }

    unsigned int total_pages = (f->ep_count + EP_PAGE_SIZE - 1U) / EP_PAGE_SIZE;
    if (cur_ep_page >= total_pages)
        cur_ep_page = total_pages - 1U;
    unsigned int start = cur_ep_page * EP_PAGE_SIZE;
    unsigned int end = start + EP_PAGE_SIZE;
    if (end > f->ep_count)
        end = f->ep_count;

    bool show_bar = batch_mode || total_pages > 1U;
    if (show_bar) {
        lv_obj_set_height(eps_list, 206);
        lv_obj_set_style_pad_bottom(eps_list, 10, 0);
        if (batch_mode) {
            lv_obj_add_flag(eps_pager_bar, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(eps_batch_bar, LV_OBJ_FLAG_HIDDEN);
            set_btn_enabled(eps_batch_prev_btn, cur_ep_page > 0U);
            set_btn_enabled(eps_batch_next_btn, cur_ep_page + 1U < total_pages);
        } else {
            lv_obj_add_flag(eps_batch_bar, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(eps_pager_bar, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text_fmt(eps_page_lbl, "%u/%u", cur_ep_page + 1U, total_pages);
            set_btn_enabled(eps_prev_btn, cur_ep_page > 0U);
            set_btn_enabled(eps_next_btn, cur_ep_page + 1U < total_pages);
        }
    } else {
        lv_obj_add_flag(eps_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(eps_batch_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(eps_list, 264);
        lv_obj_set_style_pad_bottom(eps_list, 44, 0);
    }

    lv_coord_t ep_clip_h = 2 * lv_font_get_line_height(font_sm) + 2;
    lv_coord_t ep_row_h = ep_clip_h + 12;

    for (unsigned int i = start; i < end; ++i) {
        const pod_ep_t *ep = &f->eps[i];
        lv_obj_t *row = lv_obj_create(eps_list);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, 296, ep_row_h);
        lv_obj_set_style_bg_color(row, batch_sel[i] ? lv_color_hex(0x2A3955) : COL_CARD, 0);
        lv_obj_set_style_text_color(row, lv_color_white(), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, batch_sel[i] ? COL_ACCENT : COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_pad_hor(row, 10, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t *play_area = lv_btn_create(row);
        lv_obj_set_flex_grow(play_area, 1);
        lv_obj_set_height(play_area, ep_row_h - 10);
        lv_obj_set_style_bg_opa(play_area, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(play_area, 0, 0);
        lv_obj_set_style_shadow_width(play_area, 0, 0);
        lv_obj_set_style_pad_all(play_area, 0, 0);
        lv_obj_add_event_cb(play_area, ep_play_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *clip = lv_obj_create(play_area);
        lv_obj_clear_flag(clip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(clip, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_size(clip, lv_pct(100), ep_clip_h);
        lv_obj_align(clip, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_bg_opa(clip, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(clip, 0, 0);
        lv_obj_set_style_pad_all(clip, 0, 0);

        lv_obj_t *lbl = lv_label_create(clip);
        lv_obj_add_flag(lbl, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(lbl, font_sm, 0);
        lv_obj_set_style_text_line_space(lbl, 1, 0);
        lv_obj_set_style_text_color(lbl, ep->downloaded ? COL_GREEN : lv_color_white(), 0);
        if (batch_mode)
            lv_label_set_text_fmt(lbl, "%s %s", batch_sel[i] ? "[✓]" : "[  ]", ep->title);
        else
            lv_label_set_text(lbl, ep->title);
        if (ep_vscroll_count < EP_PAGE_SIZE) {
            ep_clips[ep_vscroll_count] = clip;
            ep_lbls[ep_vscroll_count] = lbl;
            ++ep_vscroll_count;
        }

        if (!batch_mode) {
            lv_obj_t *pl_b = make_round_btn(row,
                ep->in_playlist ? LV_SYMBOL_OK : LV_SYMBOL_PLUS,
                34,
                ep->in_playlist ? lv_color_hex(0x2F261A) : lv_color_hex(0x283246),
                ep->in_playlist ? COL_ACCENT : COL_BORDER,
                &lv_font_montserrat_14,
                ep_playlist_clicked,
                (void *)(uintptr_t)i);
            lv_obj_set_ext_click_area(pl_b, 4);
            lv_obj_set_style_text_color(lv_obj_get_child(pl_b, 0),
                                        ep->in_playlist ? COL_ACCENT : COL_TEXT, 0);
        }
    }
    lv_obj_update_layout(eps_list);
    if (keep_scroll && prev_y > 0)
        lv_obj_scroll_to_y(eps_list, prev_y, LV_ANIM_OFF);
    ui_curved_list_refresh(eps_list);
    list_vscroll_refresh(eps_list);
}

static void render_eps(void)
{
    render_eps_ex(false);
}

static void render_playlist_ex(bool keep_scroll)
{
    lv_coord_t prev_y = keep_scroll ? lv_obj_get_scroll_y(playlist_list) : 0;
    pl_vscroll_count = 0;
    if (vscroll_dirty_list == playlist_list) {
        vscroll_dirty = false;
        vscroll_dirty_list = NULL;
    }
    lv_obj_clean(playlist_list);
    if (!keep_scroll)
        lv_obj_scroll_to_y(playlist_list, 0, LV_ANIM_OFF);

    unsigned int total = backend_playlist_count();
    set_label_if_changed(pl_title_lbl, "播放列表");
    if (total == 0) {
        lv_obj_add_flag(pl_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(playlist_list, 264);
        lv_obj_set_style_pad_bottom(playlist_list, 44, 0);
        lv_obj_t *empty = lv_label_create(playlist_list);
        lv_label_set_text(empty, "播放列表为空\n在订阅节目中点击 + 添加");
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(empty, font_sm, 0);
        lv_obj_set_style_text_color(empty, COL_MUTED, 0);
        lv_obj_update_layout(playlist_list);
        ui_curved_list_refresh(playlist_list);
        return;
    }

    unsigned int total_pages = (total + PL_PAGE_SIZE - 1U) / PL_PAGE_SIZE;
    if (cur_pl_page >= total_pages)
        cur_pl_page = total_pages - 1U;
    unsigned int start = cur_pl_page * PL_PAGE_SIZE;
    unsigned int end = start + PL_PAGE_SIZE;
    if (end > total)
        end = total;

    if (total_pages > 1U) {
        lv_obj_set_height(playlist_list, 206);
        lv_obj_set_style_pad_bottom(playlist_list, 10, 0);
        lv_obj_clear_flag(pl_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(pl_page_lbl, "%u/%u", cur_pl_page + 1U, total_pages);
        set_btn_enabled(pl_prev_btn, cur_pl_page > 0U);
        set_btn_enabled(pl_next_btn, cur_pl_page + 1U < total_pages);
    } else {
        lv_obj_add_flag(pl_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(playlist_list, 264);
        lv_obj_set_style_pad_bottom(playlist_list, 44, 0);
    }

    bool loop_active = backend_is_playlist_loop_active();
    unsigned int cur_idx = backend_playlist_current_index();
    lv_coord_t pl_clip_h = 2 * lv_font_get_line_height(font_sm) + 2;
    lv_coord_t pl_row_h = pl_clip_h + 12;

    for (unsigned int i = start; i < end; ++i) {
        const playlist_item_t *it = backend_get_playlist_item(i);
        if (!it)
            continue;
        bool is_cur = loop_active && (cur_idx == i);

        lv_obj_t *row = lv_obj_create(playlist_list);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, 296, pl_row_h);
        lv_obj_set_style_bg_color(row, is_cur ? lv_color_hex(0x2F261A) : COL_CARD, 0);
        lv_obj_set_style_text_color(row, lv_color_white(), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, is_cur ? COL_ACCENT : COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_pad_hor(row, 10, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t *play_area = lv_btn_create(row);
        lv_obj_set_flex_grow(play_area, 1);
        lv_obj_set_height(play_area, pl_row_h - 10);
        lv_obj_set_style_bg_opa(play_area, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(play_area, 0, 0);
        lv_obj_set_style_shadow_width(play_area, 0, 0);
        lv_obj_set_style_pad_all(play_area, 0, 0);
        lv_obj_add_event_cb(play_area, playlist_play_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *clip = lv_obj_create(play_area);
        lv_obj_clear_flag(clip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(clip, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_size(clip, lv_pct(100), pl_clip_h);
        lv_obj_align(clip, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_bg_opa(clip, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(clip, 0, 0);
        lv_obj_set_style_pad_all(clip, 0, 0);

        lv_obj_t *lbl = lv_label_create(clip);
        lv_obj_add_flag(lbl, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(lbl, font_sm, 0);
        lv_obj_set_style_text_line_space(lbl, 1, 0);
        lv_obj_set_style_text_color(lbl, is_cur ? COL_ACCENT : (it->downloaded ? COL_GREEN : lv_color_white()), 0);
        lv_label_set_text(lbl, it->title);
        if (pl_vscroll_count < PL_PAGE_SIZE) {
            pl_clips[pl_vscroll_count] = clip;
            pl_lbls[pl_vscroll_count] = lbl;
            ++pl_vscroll_count;
        }

        lv_obj_t *del_b = make_round_btn(row, LV_SYMBOL_TRASH, 34,
                                         lv_color_hex(0x3B1D24),
                                         lv_color_hex(0x7F2D3A),
                                         &lv_font_montserrat_14,
                                         playlist_remove_clicked,
                                         (void *)(uintptr_t)i);
        lv_obj_set_ext_click_area(del_b, 4);
        lv_obj_set_style_text_color(lv_obj_get_child(del_b, 0), COL_RED, 0);
    }
    lv_obj_update_layout(playlist_list);
    if (keep_scroll && prev_y > 0)
        lv_obj_scroll_to_y(playlist_list, prev_y, LV_ANIM_OFF);
    ui_curved_list_refresh(playlist_list);
    list_vscroll_refresh(playlist_list);
}

static void render_playlist(void)
{
    render_playlist_ex(false);
}

static void render_rcats(void)
{
    lv_obj_clean(rcats_list);
    lv_obj_scroll_to_y(rcats_list, 0, LV_ANIM_OFF);
    unsigned int n = backend_radio_cat_count();
    lv_coord_t lh_md = lv_font_get_line_height(font_md);
    for (unsigned int i = 0; i < n; ++i) {
        const radio_cat_t *c = backend_get_radio_cat(i);
        lv_obj_t *row = lv_btn_create(rcats_list);
        lv_obj_set_size(row, 296, 52);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_column(row, 8, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(row, rcat_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *t = lv_label_create(row);
        lv_obj_set_flex_grow(t, 1);
        lv_obj_set_height(t, lh_md + 2);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(t, font_md, 0);
        lv_obj_set_style_text_color(t, COL_TEXT, 0);
        lv_label_set_text(t, c->name);

        lv_obj_t *cnt = lv_label_create(row);
        lv_obj_set_style_text_font(cnt, font_sm, 0);
        lv_obj_set_style_text_color(cnt, COL_ACCENT, 0);
        lv_label_set_text_fmt(cnt, "%u台", c->station_count);
    }
    lv_obj_update_layout(rcats_list);
    ui_curved_list_refresh(rcats_list);
}

static void render_rstations(void)
{
    lv_obj_clean(rst_list);
    lv_obj_scroll_to_y(rst_list, 0, LV_ANIM_OFF);
    const radio_cat_t *c = backend_get_radio_cat(cur_rcat_idx);
    if (!c) {
        lv_obj_add_flag(rst_pager_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    set_label_if_changed(rst_title_lbl, c->name);

    unsigned int total_pages = c->station_count > 0 ? (c->station_count + RST_PAGE_SIZE - 1U) / RST_PAGE_SIZE : 1U;
    if (cur_rst_page >= total_pages)
        cur_rst_page = total_pages - 1U;
    unsigned int start = cur_rst_page * RST_PAGE_SIZE;
    unsigned int end = start + RST_PAGE_SIZE;
    if (end > c->station_count)
        end = c->station_count;

    if (total_pages > 1U) {
        lv_obj_set_height(rst_list, 206);
        lv_obj_set_style_pad_bottom(rst_list, 10, 0);
        lv_obj_clear_flag(rst_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(rst_page_lbl, "%u/%u", cur_rst_page + 1U, total_pages);
        set_btn_enabled(rst_prev_btn, cur_rst_page > 0U);
        set_btn_enabled(rst_next_btn, cur_rst_page + 1U < total_pages);
    } else {
        lv_obj_add_flag(rst_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(rst_list, 264);
        lv_obj_set_style_pad_bottom(rst_list, 44, 0);
    }

    lv_coord_t lh_md = lv_font_get_line_height(font_md);
    for (unsigned int i = start; i < end; ++i) {
        const radio_station_t *st = &c->stations[i];
        lv_obj_t *row = lv_obj_create(rst_list);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, 296, 50);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, st->favorite ? lv_color_hex(0x5A2A34) : COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_pad_hor(row, 10, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t *play_area = lv_btn_create(row);
        lv_obj_set_flex_grow(play_area, 1);
        lv_obj_set_height(play_area, 42);
        lv_obj_set_style_bg_opa(play_area, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(play_area, 0, 0);
        lv_obj_set_style_shadow_width(play_area, 0, 0);
        lv_obj_set_style_pad_all(play_area, 0, 0);
        lv_obj_set_style_pad_left(play_area, 4, 0);
        lv_obj_set_flex_flow(play_area, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(play_area, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(play_area, rstation_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *l = lv_label_create(play_area);
        lv_obj_set_width(l, lv_pct(100));
        lv_obj_set_height(l, lh_md + 2);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(l, font_md, 0);
        lv_obj_set_style_text_color(l, COL_TEXT, 0);
        lv_obj_add_flag(l, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
        lv_label_set_text(l, st->name);

        lv_obj_t *fav_b = lv_btn_create(row);
        lv_obj_set_size(fav_b, 34, 34);
        lv_obj_set_style_radius(fav_b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(fav_b, st->favorite ? lv_color_hex(0x3B1D24) : lv_color_hex(0x283246), 0);
        lv_obj_set_style_border_width(fav_b, 1, 0);
        lv_obj_set_style_border_color(fav_b, st->favorite ? lv_color_hex(0x7F2D3A) : COL_BORDER, 0);
        lv_obj_set_style_shadow_width(fav_b, 0, 0);
        lv_obj_set_style_pad_all(fav_b, 0, 0);
        lv_obj_set_ext_click_area(fav_b, 4);
        lv_obj_add_event_cb(fav_b, rstation_fav_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *ico = lv_img_create(fav_b);
        lv_img_set_src(ico, st->favorite ? &k_heart_filled_img : &k_heart_outline_img);
        lv_obj_set_style_img_recolor(ico, st->favorite ? COL_RED : COL_MUTED, 0);
        lv_obj_set_style_img_recolor_opa(ico, LV_OPA_COVER, 0);
        lv_obj_clear_flag(ico, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_center(ico);
    }
    lv_obj_update_layout(rst_list);
    ui_curved_list_refresh(rst_list);
}

static void render_downloads(void)
{
    lv_obj_clean(dl_list);
    lv_obj_scroll_to_y(dl_list, 0, LV_ANIM_OFF);
    unsigned int count = backend_download_count();

    if (count == 0) {
        lv_obj_add_flag(dl_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(dl_list, 264);
        lv_obj_set_style_pad_bottom(dl_list, 44, 0);
        lv_obj_t *l = lv_label_create(dl_list);
        lv_label_set_text(l, "暂无离线播客单集");
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        return;
    }

    unsigned int total_pages = (count + DL_PAGE_SIZE - 1U) / DL_PAGE_SIZE;
    if (cur_dl_page >= total_pages)
        cur_dl_page = total_pages - 1U;
    unsigned int start = cur_dl_page * DL_PAGE_SIZE;
    unsigned int end = start + DL_PAGE_SIZE;
    if (end > count)
        end = count;

    if (total_pages > 1U) {
        lv_obj_set_height(dl_list, 206);
        lv_obj_set_style_pad_bottom(dl_list, 10, 0);
        lv_obj_clear_flag(dl_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(dl_page_lbl, "%u/%u", cur_dl_page + 1U, total_pages);
        set_btn_enabled(dl_prev_btn, cur_dl_page > 0U);
        set_btn_enabled(dl_next_btn, cur_dl_page + 1U < total_pages);
    } else {
        lv_obj_add_flag(dl_pager_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(dl_list, 264);
        lv_obj_set_style_pad_bottom(dl_list, 44, 0);
    }

    lv_coord_t lh_sm = lv_font_get_line_height(font_sm);
    lv_coord_t row_h = 2 * lh_sm + 16;
    for (unsigned int i = start; i < end; ++i) {
        const offline_item_t *it = backend_get_download(i);
        lv_obj_t *row = lv_obj_create(dl_list);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, 296, row_h);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_text_color(row, lv_color_white(), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, COL_BORDER, 0);
        lv_obj_set_style_radius(row, 18, 0);
        lv_obj_set_style_pad_hor(row, 10, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t *play_b = lv_btn_create(row);
        lv_obj_set_flex_grow(play_b, 1);
        lv_obj_set_height(play_b, row_h - 10);
        lv_obj_set_style_bg_opa(play_b, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(play_b, 0, 0);
        lv_obj_set_style_shadow_width(play_b, 0, 0);
        lv_obj_set_style_pad_all(play_b, 0, 0);
        lv_obj_set_flex_flow(play_b, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(play_b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_add_event_cb(play_b, dl_play_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *t = lv_label_create(play_b);
        lv_obj_set_size(t, lv_pct(100), lh_sm + 2);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(t, font_sm, 0);
        lv_obj_set_style_text_color(t, COL_TEXT, 0);
        lv_label_set_text(t, it->title);

        lv_obj_t *sub = lv_label_create(play_b);
        lv_obj_set_size(sub, lv_pct(100), lh_sm + 2);
        lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(sub, font_sm, 0);
        lv_obj_set_style_text_color(sub, COL_MUTED, 0);
        lv_label_set_text_fmt(sub, "%s · %s", it->feed, it->size);

        lv_obj_t *del_b = make_round_btn(row, LV_SYMBOL_TRASH, 34,
                                         lv_color_hex(0x3B1D24),
                                         lv_color_hex(0x7F2D3A),
                                         &lv_font_montserrat_14,
                                         dl_del_clicked,
                                         (void *)(uintptr_t)i);
        lv_obj_set_ext_click_area(del_b, 4);
        lv_obj_set_style_text_color(lv_obj_get_child(del_b, 0), COL_RED, 0);
    }
    lv_obj_update_layout(dl_list);
    ui_curved_list_refresh(dl_list);
}

static const char *dl_status_label_zh(const char *status)
{
    if (!status)
        return "未知";
    if (strcmp(status, "downloading") == 0) return "下载中";
    if (strcmp(status, "queued") == 0) return "排队中";
    if (strcmp(status, "paused") == 0) return "已暂停";
    if (strcmp(status, "completed") == 0) return "已完成";
    if (strcmp(status, "failed") == 0) return "失败";
    if (strcmp(status, "cancelled") == 0) return "已取消";
    return status;
}

static void render_dl_status(void)
{
    const dl_status_t *ds = backend_get_dl_status();
    if (dlst_pause_all_lbl) {
        lv_obj_t *btn = lv_obj_get_parent(dlst_pause_all_lbl);
        if (ds->active > 0)
            lv_obj_clear_flag(btn, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text_fmt(dlst_summary_lbl, "进行中:%d 完成:%d 失败:%d", ds->active, ds->done, ds->failed);
    lv_bar_set_value(dlst_bar, ds->pct, LV_ANIM_OFF);
    set_label_if_changed(dlst_cur_lbl, ds->cur_title[0] ? ds->cur_title : (ds->msg[0] ? ds->msg : "当前空闲"));

    lv_coord_t prev_y = lv_obj_get_scroll_y(dlst_list);
    lv_obj_clean(dlst_list);
    if (ds->task_count == 0) {
        lv_obj_scroll_to_y(dlst_list, 0, LV_ANIM_OFF);
        lv_obj_t *l = lv_label_create(dlst_list);
        lv_label_set_text(l, "暂无最近下载记录");
        lv_obj_set_style_text_font(l, font_sm, 0);
        lv_obj_set_style_text_color(l, COL_MUTED, 0);
        return;
    }
    lv_coord_t lh_sm = lv_font_get_line_height(font_sm);
    lv_coord_t row_h = 2 * lh_sm + 18;
    for (unsigned int i = 0; i < ds->task_count; ++i) {
        const dl_task_t *t = &ds->tasks[i];
        bool is_active = (strcmp(t->status, "downloading") == 0 || strcmp(t->status, "queued") == 0);
        bool is_paused = (strcmp(t->status, "paused") == 0);
        bool is_deletable = (is_paused || strcmp(t->status, "failed") == 0 || strcmp(t->status, "cancelled") == 0);
        bool is_done = (strcmp(t->status, "completed") == 0);

        lv_obj_t *row = lv_obj_create(dlst_list);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, 296, row_h);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_text_color(row, lv_color_white(), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, is_paused ? lv_color_hex(0x6B5424) : COL_BORDER, 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_pad_hor(row, 10, 0);
        lv_obj_set_style_pad_ver(row, 5, 0);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t *info_btn = lv_btn_create(row);
        lv_obj_set_flex_grow(info_btn, 1);
        lv_obj_set_height(info_btn, row_h - 10);
        lv_obj_set_style_bg_opa(info_btn, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(info_btn, 0, 0);
        lv_obj_set_style_shadow_width(info_btn, 0, 0);
        lv_obj_set_style_pad_all(info_btn, 0, 0);
        lv_obj_set_style_pad_row(info_btn, 2, 0);
        lv_obj_set_flex_flow(info_btn, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(info_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        if (is_active || is_deletable)
            lv_obj_add_event_cb(info_btn, dlst_task_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *lbl = lv_label_create(info_btn);
        lv_obj_add_flag(lbl, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_size(lbl, lv_pct(100), lh_sm + 2);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(lbl, font_sm, 0);
        lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
        lv_label_set_text(lbl, t->title);

        lv_obj_t *st = lv_label_create(info_btn);
        lv_obj_add_flag(st, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_set_size(st, lv_pct(100), lh_sm + 2);
        lv_label_set_long_mode(st, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(st, font_sm, 0);
        lv_color_t st_col = strcmp(t->status, "failed") == 0 ? COL_RED :
                            is_done ? COL_GREEN :
                            is_paused ? lv_color_hex(0xFBBF24) : COL_ACCENT;
        lv_obj_set_style_text_color(st, st_col, 0);
        lv_label_set_text_fmt(st, "%s %d%% %s", dl_status_label_zh(t->status), t->pct, t->detail);

        if (is_active) {
            lv_obj_t *pb = make_round_btn(row, LV_SYMBOL_PAUSE, 34,
                                          lv_color_hex(0x283246), COL_BORDER,
                                          &lv_font_montserrat_14, dlst_task_clicked, (void *)(uintptr_t)i);
            lv_obj_set_ext_click_area(pb, 4);
        } else if (is_deletable) {
            lv_obj_t *del_b = make_round_btn(row, LV_SYMBOL_TRASH, 34,
                                             lv_color_hex(0x3B1D24),
                                             lv_color_hex(0x7F2D3A),
                                             &lv_font_montserrat_14,
                                             dlst_del_clicked,
                                             (void *)(uintptr_t)i);
            lv_obj_set_ext_click_area(del_b, 4);
            lv_obj_set_style_text_color(lv_obj_get_child(del_b, 0), COL_RED, 0);
        } else if (is_done) {
            lv_obj_t *ok = lv_label_create(row);
            lv_label_set_text(ok, LV_SYMBOL_OK);
            lv_obj_set_style_text_font(ok, &lv_font_montserrat_14, 0);
            lv_obj_set_style_text_color(ok, COL_GREEN, 0);
        }
    }
    lv_obj_update_layout(dlst_list);
    if (prev_y > 0)
        lv_obj_scroll_to_y(dlst_list, prev_y, LV_ANIM_OFF);
    ui_curved_list_refresh(dlst_list);
}

/* --- Screen builders --- */
static void make_home_tile(lv_obj_t *scr, const char *icon_sym, lv_color_t icon_col,
                           lv_color_t badge_bg, const char *title_txt,
                           lv_coord_t w, lv_coord_t h, lv_coord_t x_off, lv_coord_t y_pos,
                           lv_event_cb_t cb, lv_obj_t **title_lbl_out)
{
    lv_obj_t *tile = lv_btn_create(scr);
    lv_obj_set_size(tile, w, h);
    lv_obj_align(tile, LV_ALIGN_TOP_MID, x_off, y_pos);
    lv_obj_set_style_radius(tile, 20, 0);
    lv_obj_set_style_bg_color(tile, COL_CARD, 0);
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_style_border_color(tile, COL_BORDER, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);
    lv_obj_set_style_pad_all(tile, 6, 0);
    lv_obj_set_style_pad_row(tile, 4, 0);
    lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(tile, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *badge = lv_obj_create(tile);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(badge, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_size(badge, 32, 32);
    lv_obj_set_style_radius(badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(badge, badge_bg, 0);
    lv_obj_set_style_border_width(badge, 0, 0);
    lv_obj_set_style_pad_all(badge, 0, 0);

    lv_obj_t *ico = lv_label_create(badge);
    lv_label_set_text(ico, icon_sym);
    lv_obj_set_style_text_font(ico, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(ico, icon_col, 0);
    lv_obj_center(ico);

    lv_obj_t *lbl = lv_label_create(tile);
    lv_label_set_text(lbl, title_txt);
    lv_obj_set_style_text_font(lbl, font_md, 0);
    lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
    if (title_lbl_out)
        *title_lbl_out = lbl;
}

static void build_home(void)
{
    scr_home = lv_obj_create(NULL);
    style_scr(scr_home);

    lv_coord_t lh_sm = lv_font_get_line_height(font_sm);

    /* Top arc-friendly now-playing bar with mini vinyl & one-tap play/pause */
    lv_obj_t *np_card = lv_btn_create(scr_home);
    lv_obj_set_size(np_card, 240, 54);
    lv_obj_align(np_card, LV_ALIGN_TOP_MID, 0, 46);
    lv_obj_set_style_radius(np_card, 27, 0);
    lv_obj_set_style_bg_color(np_card, lv_color_hex(0x1E2536), 0);
    lv_obj_set_style_border_width(np_card, 1, 0);
    lv_obj_set_style_border_color(np_card, lv_color_hex(0x34405A), 0);
    lv_obj_set_style_shadow_width(np_card, 0, 0);
    lv_obj_set_style_pad_hor(np_card, 7, 0);
    lv_obj_set_style_pad_ver(np_card, 2, 0);
    lv_obj_set_style_pad_column(np_card, 8, 0);
    lv_obj_set_flex_flow(np_card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(np_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(np_card, go_np_from_home, LV_EVENT_CLICKED, NULL);

    lv_obj_t *disc = lv_obj_create(np_card);
    lv_obj_clear_flag(disc, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(disc, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_size(disc, 34, 34);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(disc, COL_ACCENT_DARK, 0);
    lv_obj_set_style_border_width(disc, 2, 0);
    lv_obj_set_style_border_color(disc, lv_color_hex(0x2E364A), 0);
    lv_obj_set_style_pad_all(disc, 0, 0);

    home_disc_dot = lv_obj_create(disc);
    lv_obj_clear_flag(home_disc_dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(home_disc_dot, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_size(home_disc_dot, 10, 10);
    lv_obj_set_style_radius(home_disc_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(home_disc_dot, COL_ACCENT, 0);
    lv_obj_set_style_border_width(home_disc_dot, 0, 0);
    lv_obj_center(home_disc_dot);

    lv_obj_t *txt_col = lv_obj_create(np_card);
    lv_obj_clear_flag(txt_col, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(txt_col, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_flex_grow(txt_col, 1);
    lv_coord_t txt_h = 2 * lh_sm;
    lv_coord_t row_gap = 0;
    if (txt_h > 48) {
        row_gap = 48 - txt_h;
        txt_h = 48;
    }
    lv_obj_set_height(txt_col, txt_h);
    lv_obj_set_style_bg_opa(txt_col, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(txt_col, 0, 0);
    lv_obj_set_style_pad_all(txt_col, 0, 0);
    lv_obj_set_style_pad_row(txt_col, row_gap, 0);
    lv_obj_set_flex_flow(txt_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(txt_col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    home_np_title = lv_label_create(txt_col);
    lv_obj_set_size(home_np_title, lv_pct(100), lh_sm);
    lv_label_set_long_mode(home_np_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_speed(home_np_title, 22, 0);
    lv_obj_set_style_text_font(home_np_title, font_sm, 0);
    lv_obj_set_style_text_color(home_np_title, COL_TEXT, 0);

    home_np_sub = lv_label_create(txt_col);
    lv_obj_set_size(home_np_sub, lv_pct(100), lh_sm);
    lv_label_set_long_mode(home_np_sub, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_speed(home_np_sub, 22, 0);
    lv_obj_set_style_text_font(home_np_sub, font_sm, 0);
    lv_obj_set_style_text_color(home_np_sub, COL_ACCENT, 0);

    lv_obj_t *home_play_btn = lv_btn_create(np_card);
    lv_obj_clear_flag(home_play_btn, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_set_size(home_play_btn, 34, 34);
    lv_obj_set_style_radius(home_play_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(home_play_btn, COL_ACCENT, 0);
    lv_obj_set_style_border_width(home_play_btn, 0, 0);
    lv_obj_set_style_shadow_width(home_play_btn, 0, 0);
    lv_obj_set_style_pad_all(home_play_btn, 0, 0);
    lv_obj_add_event_cb(home_play_btn, home_play_toggle, LV_EVENT_CLICKED, NULL);

    home_play_lbl = lv_label_create(home_play_btn);
    lv_label_set_text(home_play_lbl, LV_SYMBOL_PLAY);
    lv_obj_set_style_text_font(home_play_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(home_play_lbl, COL_ACCENT_DARK, 0);
    lv_obj_center(home_play_lbl);

    /* Golden equator 2x2 rounded icon tiles */
    make_home_tile(scr_home, LV_SYMBOL_AUDIO, COL_ACCENT, lv_color_hex(0x2F261A),
                   "播客订阅", 144, 74, -77, 106, go_feeds, NULL);
    make_home_tile(scr_home, LV_SYMBOL_VOLUME_MAX, COL_GREEN, lv_color_hex(0x182E25),
                   "网络收音机", 144, 74, 77, 106, go_rcats, NULL);
    make_home_tile(scr_home, LV_SYMBOL_SD_CARD, COL_BT_BLUE, lv_color_hex(0x1B2B44),
                   "离线下载", 138, 72, -74, 188, go_downloads, NULL);
    make_home_tile(scr_home, LV_SYMBOL_DOWNLOAD, lv_color_hex(0xA78BFA), lv_color_hex(0x27203F),
                   "下载任务", 138, 72, 74, 188, go_dl_status, &home_dl_badge);

    /* Bottom arc-edge symmetric 3 circular shortcuts: Bluetooth (1-tap) / Settings / Exit */
    home_bt_btn = make_round_btn(scr_home, LV_SYMBOL_BLUETOOTH, 46,
                                 lv_color_hex(0x1E2536), COL_BORDER,
                                 &lv_font_montserrat_20, home_bt_clicked, NULL);
    lv_obj_set_ext_click_area(home_bt_btn, 4);
    home_bt_lbl = lv_obj_get_child(home_bt_btn, 0);
    lv_obj_align(home_bt_btn, LV_ALIGN_TOP_MID, -66, 270);

    lv_obj_t *set_btn = make_round_btn(scr_home, LV_SYMBOL_SETTINGS, 50,
                                       lv_color_hex(0x242B3D), lv_color_hex(0x364059),
                                       &lv_font_montserrat_20, go_settings, NULL);
    lv_obj_set_ext_click_area(set_btn, 4);
    lv_obj_align(set_btn, LV_ALIGN_TOP_MID, 0, 282);

    lv_obj_t *exit_btn = make_round_btn(scr_home, LV_SYMBOL_POWER, 46,
                                        lv_color_hex(0x311B22), lv_color_hex(0x5B2A32),
                                        &lv_font_montserrat_20, exit_clicked, NULL);
    lv_obj_set_ext_click_area(exit_btn, 4);
    lv_obj_set_style_text_color(lv_obj_get_child(exit_btn, 0), COL_RED, 0);
    lv_obj_align(exit_btn, LV_ALIGN_TOP_MID, 66, 270);
}

static void build_nowplaying(void)
{
    scr_np = lv_obj_create(NULL);
    style_scr(scr_np);
    lv_obj_add_event_cb(scr_np, swipe_to_np_back, LV_EVENT_GESTURE, NULL);

    /* Decorative subtle vinyl groove circle */
    lv_obj_t *ring = lv_obj_create(scr_np);
    lv_obj_clear_flag(ring, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(ring, 230, 230);
    lv_obj_center(ring);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ring, 1, 0);
    lv_obj_set_style_border_color(ring, lv_color_hex(0x1D2434), 0);

    /* Outer 270-deg dual-mode draggable arc placed BELOW all inner buttons,
     * with ADV_HITTEST enabled so LV_EVENT_HIT_TEST carves out the inner hole.
     * arc_width == ext_click_area == 10 gives r_hit_inner == r_drag == 155px. */
    np_arc = lv_arc_create(scr_np);
    lv_obj_set_size(np_arc, 350, 350);
    lv_obj_center(np_arc);
    lv_arc_set_rotation(np_arc, 135);
    lv_arc_set_bg_angles(np_arc, 0, 270);
    lv_arc_set_range(np_arc, 0, 100);
    lv_arc_set_change_rate(np_arc, 1800);
    lv_obj_add_flag(np_arc, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_clear_flag(np_arc, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_ext_click_area(np_arc, 10);
    lv_obj_set_style_arc_width(np_arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(np_arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(np_arc, lv_color_hex(0x202738), LV_PART_MAIN);
    lv_obj_set_style_arc_color(np_arc, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(np_arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(np_arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(np_arc, lv_color_hex(0xFFF3D6), LV_PART_KNOB);
    lv_obj_set_style_border_width(np_arc, 2, LV_PART_KNOB);
    lv_obj_set_style_border_color(np_arc, COL_ACCENT, LV_PART_KNOB);
    lv_obj_set_style_pad_all(np_arc, 3, LV_PART_KNOB);
    lv_obj_add_event_cb(np_arc, np_arc_event, LV_EVENT_ALL, NULL);

    /* Top back button + mode badge row */
    lv_obj_t *top_row = lv_obj_create(scr_np);
    lv_obj_clear_flag(top_row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(top_row, LV_SIZE_CONTENT, 38);
    lv_obj_align(top_row, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_set_style_bg_opa(top_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top_row, 0, 0);
    lv_obj_set_style_pad_all(top_row, 0, 0);
    lv_obj_set_style_pad_column(top_row, 10, 0);
    lv_obj_set_flex_flow(top_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *np_bk = make_round_btn(top_row, LV_SYMBOL_LEFT, 38, COL_CARD, COL_BORDER,
                                     &lv_font_montserrat_20, np_back, NULL);
    lv_obj_set_ext_click_area(np_bk, 6);

    np_badge_pill = lv_obj_create(top_row);
    lv_obj_clear_flag(np_badge_pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(np_badge_pill, LV_SIZE_CONTENT, 26);
    lv_obj_set_style_radius(np_badge_pill, 13, 0);
    lv_obj_set_style_bg_color(np_badge_pill, lv_color_hex(0x272017), 0);
    lv_obj_set_style_border_width(np_badge_pill, 1, 0);
    lv_obj_set_style_border_color(np_badge_pill, COL_BORDER, 0);
    lv_obj_set_style_pad_hor(np_badge_pill, 11, 0);
    lv_obj_set_style_pad_ver(np_badge_pill, 0, 0);
    lv_obj_set_flex_flow(np_badge_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(np_badge_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    np_badge_lbl = lv_label_create(np_badge_pill);
    lv_obj_set_style_text_font(np_badge_lbl, font_sm, 0);
    lv_obj_set_style_text_color(np_badge_lbl, COL_ACCENT, 0);

    /* Title (unified vertical 2-line + scroll-up-and-reset) */
    lv_coord_t lh_lg = lv_font_get_line_height(font_lg);
    lv_coord_t lh_sm = lv_font_get_line_height(font_sm);
    lv_coord_t title_clip_h = 2 * lh_lg + 2;
    if (title_clip_h < 54)
        title_clip_h = 54;
    if (title_clip_h > 74)
        title_clip_h = 74;

    np_title_clip = lv_obj_create(scr_np);
    lv_obj_clear_flag(np_title_clip, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(np_title_clip, 234, title_clip_h);
    lv_obj_set_style_bg_opa(np_title_clip, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(np_title_clip, 0, 0);
    lv_obj_set_style_pad_all(np_title_clip, 0, 0);
    lv_obj_align(np_title_clip, LV_ALIGN_TOP_MID, 0, 82);

    np_title_lbl = lv_label_create(np_title_clip);
    lv_obj_set_width(np_title_lbl, 234);
    lv_label_set_long_mode(np_title_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(np_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(np_title_lbl, font_lg, 0);
    lv_obj_set_style_text_line_space(np_title_lbl, 1, 0);
    lv_obj_set_style_text_color(np_title_lbl, COL_TEXT, 0);
    lv_label_set_text(np_title_lbl, "未在播放");
    lv_obj_align(np_title_lbl, LV_ALIGN_CENTER, 0, 0);

    /* Single-line horizontal metadata row: [Feed Name] · [State] */
    np_meta_row = lv_obj_create(scr_np);
    lv_obj_clear_flag(np_meta_row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(np_meta_row, LV_SIZE_CONTENT, lh_sm + 2);
    lv_obj_set_style_max_width(np_meta_row, 248, 0);
    lv_obj_set_style_bg_opa(np_meta_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(np_meta_row, 0, 0);
    lv_obj_set_style_pad_all(np_meta_row, 0, 0);
    lv_obj_set_style_pad_column(np_meta_row, 6, 0);
    lv_obj_set_flex_flow(np_meta_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(np_meta_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(np_meta_row, LV_ALIGN_TOP_MID, 0, 82 + title_clip_h + 1);

    np_sub_lbl = lv_label_create(np_meta_row);
    lv_obj_set_size(np_sub_lbl, 100, lh_sm + 2);
    lv_label_set_long_mode(np_sub_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(np_sub_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(np_sub_lbl, font_sm, 0);
    lv_obj_set_style_text_color(np_sub_lbl, COL_MUTED, 0);

    np_meta_sep = lv_label_create(np_meta_row);
    lv_label_set_text(np_meta_sep, "·");
    lv_obj_set_style_text_font(np_meta_sep, font_sm, 0);
    lv_obj_set_style_text_color(np_meta_sep, COL_BORDER, 0);

    np_state_lbl = lv_label_create(np_meta_row);
    lv_obj_set_size(np_state_lbl, 80, lh_sm + 2);
    lv_label_set_long_mode(np_state_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(np_state_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_font(np_state_lbl, font_sm, 0);

    /* Concentric transport controls */
    lv_obj_t *halo = lv_obj_create(scr_np);
    lv_obj_clear_flag(halo, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(halo, 72, 72);
    lv_obj_align(halo, LV_ALIGN_TOP_MID, 0, 180);
    lv_obj_set_style_radius(halo, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(halo, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(halo, 1, 0);
    lv_obj_set_style_border_color(halo, COL_ACCENT, 0);
    lv_obj_set_style_border_opa(halo, LV_OPA_40, 0);

    np_rew_btn = make_round_btn(scr_np, "-15s", 52, COL_CARD, COL_BORDER, font_sm, np_rew_click, NULL);
    lv_obj_align(np_rew_btn, LV_ALIGN_TOP_MID, -80, 190);

    lv_obj_t *play_btn = make_btn(scr_np, LV_SYMBOL_PLAY, 60, 60, COL_ACCENT,
                                  &lv_font_montserrat_24, np_play_toggle, NULL);
    lv_obj_set_style_radius(play_btn, LV_RADIUS_CIRCLE, 0);
    np_play_lbl = lv_obj_get_child(play_btn, 0);
    lv_obj_set_style_text_color(np_play_lbl, COL_ACCENT_DARK, 0);
    lv_obj_align(play_btn, LV_ALIGN_TOP_MID, 0, 186);

    np_fwd_btn = make_round_btn(scr_np, "+30s", 52, COL_CARD, COL_BORDER, font_sm, np_fwd_click, NULL);
    lv_obj_align(np_fwd_btn, LV_ALIGN_TOP_MID, 80, 190);

    /* Secondary row: Stop + Outer Ring Volume Toggle */
    lv_obj_t *sec_row = lv_obj_create(scr_np);
    lv_obj_clear_flag(sec_row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(sec_row, LV_SIZE_CONTENT, 36);
    lv_obj_align(sec_row, LV_ALIGN_TOP_MID, 0, 256);
    lv_obj_set_style_bg_opa(sec_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sec_row, 0, 0);
    lv_obj_set_style_pad_all(sec_row, 0, 0);
    lv_obj_set_style_pad_column(sec_row, 12, 0);
    lv_obj_set_flex_flow(sec_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(sec_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    make_round_btn(sec_row, LV_SYMBOL_STOP, 36, COL_CARD, COL_BORDER,
                   &lv_font_montserrat_14, np_stop_click, NULL);

    np_vol_btn = lv_btn_create(sec_row);
    lv_obj_set_size(np_vol_btn, LV_SIZE_CONTENT, 36);
    lv_obj_set_style_radius(np_vol_btn, 18, 0);
    lv_obj_set_style_bg_color(np_vol_btn, COL_CARD, 0);
    lv_obj_set_style_border_width(np_vol_btn, 1, 0);
    lv_obj_set_style_border_color(np_vol_btn, COL_BORDER, 0);
    lv_obj_set_style_shadow_width(np_vol_btn, 0, 0);
    lv_obj_set_style_pad_hor(np_vol_btn, 12, 0);
    lv_obj_set_style_pad_ver(np_vol_btn, 0, 0);
    lv_obj_set_style_pad_column(np_vol_btn, 6, 0);
    lv_obj_set_flex_flow(np_vol_btn, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(np_vol_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(np_vol_btn, np_vol_btn_clicked, LV_EVENT_CLICKED, NULL);

    np_vol_ico = lv_label_create(np_vol_btn);
    lv_label_set_text(np_vol_ico, LV_SYMBOL_VOLUME_MAX);
    lv_obj_set_style_text_font(np_vol_ico, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(np_vol_ico, COL_TEXT, 0);

    np_vol_lbl = lv_label_create(np_vol_btn);
    lv_obj_set_style_text_font(np_vol_lbl, font_sm, 0);
    lv_obj_set_style_text_color(np_vol_lbl, COL_TEXT, 0);

    /* Bottom arc-gap time / status pill */
    lv_obj_t *np_time_pill = lv_obj_create(scr_np);
    lv_obj_clear_flag(np_time_pill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(np_time_pill, LV_SIZE_CONTENT, 28);
    lv_obj_align(np_time_pill, LV_ALIGN_TOP_MID, 0, 298);
    lv_obj_set_style_radius(np_time_pill, 14, 0);
    lv_obj_set_style_bg_color(np_time_pill, COL_PANEL, 0);
    lv_obj_set_style_border_width(np_time_pill, 1, 0);
    lv_obj_set_style_border_color(np_time_pill, COL_BORDER, 0);
    lv_obj_set_style_pad_hor(np_time_pill, 12, 0);
    lv_obj_set_style_pad_ver(np_time_pill, 0, 0);
    lv_obj_set_flex_flow(np_time_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(np_time_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    np_time_lbl = lv_label_create(np_time_pill);
    lv_obj_set_style_text_font(np_time_lbl, font_sm, 0);
    lv_obj_set_style_text_color(np_time_lbl, COL_MUTED, 0);
    lv_label_set_text(np_time_lbl, "00:00 / --:--");
}

static void build_feeds(void)
{
    scr_feeds = lv_obj_create(NULL);
    style_scr(scr_feeds);
    lv_obj_add_event_cb(scr_feeds, swipe_to_home, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_feeds, "播客订阅", go_home, "刷新", feeds_refresh, &feeds_title_lbl, NULL);
    feeds_list = make_list_box(scr_feeds, 84, 264);
    lv_obj_add_event_cb(feeds_list, list_vscroll_event_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(feeds_list, list_vscroll_event_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(feeds_list, list_vscroll_event_cb, LV_EVENT_SCROLL_END, NULL);
    feeds_pager_bar = make_pager_bar(scr_feeds, feed_prev_page, feed_next_page,
                                     &feeds_prev_btn, &feeds_page_lbl, &feeds_next_btn);
    lv_obj_add_flag(feeds_pager_bar, LV_OBJ_FLAG_HIDDEN);
}

static void build_eps(void)
{
    scr_eps = lv_obj_create(NULL);
    style_scr(scr_eps);
    lv_obj_add_event_cb(scr_eps, swipe_to_feeds, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_eps, "播客", go_feeds, "下载", eps_toggle_batch,
                    &eps_title_lbl, &eps_batch_lbl);
    eps_list = make_list_box(scr_eps, 84, 206);
    lv_obj_set_style_pad_bottom(eps_list, 10, 0);
    lv_obj_add_event_cb(eps_list, list_vscroll_event_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(eps_list, list_vscroll_event_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(eps_list, list_vscroll_event_cb, LV_EVENT_SCROLL_END, NULL);

    eps_pager_bar = make_pager_bar(scr_eps, ep_prev_page, ep_next_page,
                                   &eps_prev_btn, &eps_page_lbl, &eps_next_btn);

    eps_batch_bar = lv_obj_create(scr_eps);
    lv_obj_clear_flag(eps_batch_bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(eps_batch_bar, 186, 34);
    lv_obj_align(eps_batch_bar, LV_ALIGN_TOP_MID, 0, 294);
    lv_obj_set_style_bg_opa(eps_batch_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(eps_batch_bar, 0, 0);
    lv_obj_set_style_pad_all(eps_batch_bar, 0, 0);
    lv_obj_set_flex_flow(eps_batch_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(eps_batch_bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    eps_batch_prev_btn = make_btn(eps_batch_bar, LV_SYMBOL_LEFT, 36, 32, COL_CARD,
                                  &lv_font_montserrat_14, ep_prev_page, NULL);
    lv_obj_set_style_border_width(eps_batch_prev_btn, 1, 0);
    lv_obj_set_style_border_color(eps_batch_prev_btn, COL_BORDER, 0);
    lv_obj_set_ext_click_area(eps_batch_prev_btn, 4);

    lv_obj_t *go_b = make_btn(eps_batch_bar, "下载选中", 100, 32, COL_ACCENT, font_sm,
                              eps_batch_download, NULL);
    lv_obj_set_style_text_color(lv_obj_get_child(go_b, 0), COL_ACCENT_DARK, 0);

    eps_batch_next_btn = make_btn(eps_batch_bar, LV_SYMBOL_RIGHT, 36, 32, COL_CARD,
                                  &lv_font_montserrat_14, ep_next_page, NULL);
    lv_obj_set_style_border_width(eps_batch_next_btn, 1, 0);
    lv_obj_set_style_border_color(eps_batch_next_btn, COL_BORDER, 0);
    lv_obj_set_ext_click_area(eps_batch_next_btn, 4);

    lv_obj_add_flag(eps_batch_bar, LV_OBJ_FLAG_HIDDEN);
}

static void build_playlist(void)
{
    scr_playlist = lv_obj_create(NULL);
    style_scr(scr_playlist);
    lv_obj_add_event_cb(scr_playlist, swipe_to_feeds, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_playlist, "播放列表", go_feeds, "清空", playlist_clear_clicked,
                    &pl_title_lbl, &pl_clear_lbl);
    playlist_list = make_list_box(scr_playlist, 84, 206);
    lv_obj_set_style_pad_bottom(playlist_list, 10, 0);
    lv_obj_add_event_cb(playlist_list, list_vscroll_event_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(playlist_list, list_vscroll_event_cb, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(playlist_list, list_vscroll_event_cb, LV_EVENT_SCROLL_END, NULL);

    pl_pager_bar = make_pager_bar(scr_playlist, pl_prev_page, pl_next_page,
                                  &pl_prev_btn, &pl_page_lbl, &pl_next_btn);
}

static void build_rcats(void)
{
    scr_rcats = lv_obj_create(NULL);
    style_scr(scr_rcats);
    lv_obj_add_event_cb(scr_rcats, swipe_to_home, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_rcats, "网络收音机", go_home, NULL, NULL, NULL, NULL);
    rcats_list = make_list_box(scr_rcats, 84, 264);
}

static void build_rstations(void)
{
    scr_rstations = lv_obj_create(NULL);
    style_scr(scr_rstations);
    lv_obj_add_event_cb(scr_rstations, swipe_to_rcats, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_rstations, "电台", go_rcats, NULL, NULL, &rst_title_lbl, NULL);
    rst_list = make_list_box(scr_rstations, 84, 206);
    lv_obj_set_style_pad_bottom(rst_list, 10, 0);
    rst_pager_bar = make_pager_bar(scr_rstations, rst_prev_page, rst_next_page,
                                   &rst_prev_btn, &rst_page_lbl, &rst_next_btn);
}

static void build_downloads(void)
{
    scr_downloads = lv_obj_create(NULL);
    style_scr(scr_downloads);
    lv_obj_add_event_cb(scr_downloads, swipe_to_home, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_downloads, "离线下载", go_home, NULL, NULL, NULL, NULL);
    dl_list = make_list_box(scr_downloads, 84, 206);
    lv_obj_set_style_pad_bottom(dl_list, 10, 0);
    dl_pager_bar = make_pager_bar(scr_downloads, dl_prev_page, dl_next_page,
                                  &dl_prev_btn, &dl_page_lbl, &dl_next_btn);
}

static void build_dl_status(void)
{
    scr_dl_status = lv_obj_create(NULL);
    style_scr(scr_dl_status);
    lv_obj_add_event_cb(scr_dl_status, swipe_to_home, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_dl_status, "下载任务", go_home, "全暂停", dlst_pause_all_clicked, NULL, &dlst_pause_all_lbl);
    if (dlst_pause_all_lbl)
        lv_obj_add_flag(lv_obj_get_parent(dlst_pause_all_lbl), LV_OBJ_FLAG_HIDDEN);

    lv_coord_t lh_sm = lv_font_get_line_height(font_sm);
    dlst_summary_lbl = lv_label_create(scr_dl_status);
    lv_obj_set_style_text_font(dlst_summary_lbl, font_sm, 0);
    lv_obj_set_style_text_color(dlst_summary_lbl, COL_ACCENT, 0);
    lv_obj_align(dlst_summary_lbl, LV_ALIGN_TOP_MID, 0, 84);

    dlst_bar = lv_bar_create(scr_dl_status);
    lv_obj_set_size(dlst_bar, 220, 6);
    lv_bar_set_range(dlst_bar, 0, 100);
    lv_obj_set_style_bg_color(dlst_bar, COL_CARD, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dlst_bar, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_align(dlst_bar, LV_ALIGN_TOP_MID, 0, 108);

    dlst_cur_lbl = lv_label_create(scr_dl_status);
    lv_obj_set_size(dlst_cur_lbl, 224, lh_sm + 2);
    lv_label_set_long_mode(dlst_cur_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(dlst_cur_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(dlst_cur_lbl, font_sm, 0);
    lv_obj_set_style_text_color(dlst_cur_lbl, COL_MUTED, 0);
    lv_obj_align(dlst_cur_lbl, LV_ALIGN_TOP_MID, 0, 120);

    dlst_list = make_list_box(scr_dl_status, 146, 198);
}

static lv_obj_t *make_set_row(lv_obj_t *list, const char *name, lv_coord_t h)
{
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(row, 296, h);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(row, 14, 0);
    lv_obj_set_style_pad_column(row, 6, 0);
    lv_obj_set_style_radius(row, 18, 0);
    lv_obj_set_style_bg_color(row, COL_CARD, 0);
    lv_obj_set_style_text_color(row, lv_color_white(), 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, COL_BORDER, 0);

    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, name);
    lv_obj_set_style_text_font(l, font_md, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_set_flex_grow(l, 1);
    return row;
}

static lv_obj_t *make_set_link(lv_obj_t *list, const char *name, const char *val,
                               lv_coord_t h, lv_event_cb_t cb)
{
    lv_obj_t *row = make_set_row(list, name, h);
    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *r = lv_label_create(row);
    lv_label_set_text(r, val ? val : LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(r, val ? font_sm : &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(r, val ? COL_MUTED : COL_TEXT, 0);
    return row;
}

static void build_settings(void)
{
    scr_settings = lv_obj_create(NULL);
    style_scr(scr_settings);
    lv_obj_add_event_cb(scr_settings, swipe_to_home, LV_EVENT_GESTURE, NULL);

    make_sub_header(scr_settings, "设置", go_home, NULL, NULL, NULL, NULL);

    set_list = make_list_box(scr_settings, 84, 264);

    lv_obj_t *vc = lv_obj_create(set_list);
    lv_obj_clear_flag(vc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(vc, 296, 82);
    lv_obj_set_flex_flow(vc, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(vc, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_hor(vc, 14, 0);
    lv_obj_set_style_pad_ver(vc, 8, 0);
    lv_obj_set_style_pad_row(vc, 6, 0);
    lv_obj_set_style_radius(vc, 18, 0);
    lv_obj_set_style_bg_color(vc, COL_CARD, 0);
    lv_obj_set_style_text_color(vc, lv_color_white(), 0);
    lv_obj_set_style_border_width(vc, 1, 0);
    lv_obj_set_style_border_color(vc, COL_BORDER, 0);

    lv_obj_t *vtop = lv_obj_create(vc);
    lv_obj_clear_flag(vtop, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(vtop, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(vtop, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(vtop, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_opa(vtop, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(vtop, 0, 0);
    lv_obj_set_style_pad_all(vtop, 0, 0);

    set_vol_name_lbl = lv_label_create(vtop);
    lv_label_set_text(set_vol_name_lbl, app_volume_is_bluetooth() ? "蓝牙音量" : "有线音量");
    lv_obj_set_style_text_font(set_vol_name_lbl, font_md, 0);
    lv_obj_set_style_text_color(set_vol_name_lbl, lv_color_white(), 0);

    set_vol_lbl = lv_label_create(vtop);
    lv_obj_set_style_text_font(set_vol_lbl, font_sm, 0);
    lv_obj_set_style_text_color(set_vol_lbl, COL_ACCENT, 0);

    lv_obj_t *vbot = lv_obj_create(vc);
    lv_obj_clear_flag(vbot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(vbot, lv_pct(100), 32);
    lv_obj_set_flex_flow(vbot, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(vbot, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_opa(vbot, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(vbot, 0, 0);
    lv_obj_set_style_pad_all(vbot, 0, 0);
    lv_obj_set_style_pad_column(vbot, 8, 0);

    make_vol_btn(vbot, "-", 34, 30, COL_PANEL, -APP_VOLUME_STEP);
    set_vol_slider = lv_slider_create(vbot);
    lv_obj_set_flex_grow(set_vol_slider, 1);
    lv_obj_set_height(set_vol_slider, 10);
    style_vol_slider(set_vol_slider);
    make_vol_btn(vbot, "+", 34, 30, COL_PANEL, APP_VOLUME_STEP);

    lv_obj_t *br = make_set_row(set_list, "亮度", 54);
    make_round_btn(br, "-", 32, COL_PANEL, COL_BORDER, font_md, set_bri_delta, (void *)(intptr_t)(-10));
    set_bri_lbl = lv_label_create(br);
    lv_obj_set_width(set_bri_lbl, 46);
    lv_obj_set_style_text_align(set_bri_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(set_bri_lbl, font_sm, 0);
    lv_obj_set_style_text_color(set_bri_lbl, lv_color_white(), 0);
    make_round_btn(br, "+", 32, COL_PANEL, COL_BORDER, font_md, set_bri_delta, (void *)(intptr_t)10);

    lv_obj_t *sl = make_set_row(set_list, "自动熄屏", 54);
    make_round_btn(sl, "-", 32, COL_PANEL, COL_BORDER, font_md, set_auto_sleep_delta, (void *)(intptr_t)(-1));
    set_sleep_lbl = lv_label_create(sl);
    lv_obj_set_width(set_sleep_lbl, 56);
    lv_obj_set_style_text_align(set_sleep_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(set_sleep_lbl, font_sm, 0);
    lv_obj_set_style_text_color(set_sleep_lbl, lv_color_white(), 0);
    make_round_btn(sl, "+", 32, COL_PANEL, COL_BORDER, font_md, set_auto_sleep_delta, (void *)(intptr_t)1);

    lv_obj_t *bc = make_set_row(set_list, "蓝牙编码", 54);
    make_round_btn(bc, "-", 32, COL_PANEL, COL_BORDER, font_md, set_bt_codec_toggle, NULL);
    set_bt_codec_lbl = lv_label_create(bc);
    lv_obj_set_width(set_bt_codec_lbl, 56);
    lv_obj_set_style_text_align(set_bt_codec_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(set_bt_codec_lbl, font_sm, 0);
    lv_obj_set_style_text_color(set_bt_codec_lbl, COL_BT_BLUE, 0);
    make_round_btn(bc, "+", 32, COL_PANEL, COL_BORDER, font_md, set_bt_codec_toggle, NULL);

    lv_obj_t *ds = make_set_row(set_list, "DSEE 增强", 54);
    make_round_btn(ds, "-", 32, COL_PANEL, COL_BORDER, font_md, set_dsee_delta, (void *)(intptr_t)(-1));
    set_dsee_lbl = lv_label_create(ds);
    lv_obj_set_width(set_dsee_lbl, 64);
    lv_obj_set_style_text_align(set_dsee_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(set_dsee_lbl, font_sm, 0);
    lv_obj_set_style_text_color(set_dsee_lbl, COL_MUTED, 0);
    make_round_btn(ds, "+", 32, COL_PANEL, COL_BORDER, font_md, set_dsee_delta, (void *)(intptr_t)1);

    lv_obj_t *du = make_set_row(set_list, "DSEE 升频", 54);
    make_round_btn(du, "-", 32, COL_PANEL, COL_BORDER, font_md, set_dsee_upsample_delta, (void *)(intptr_t)(-1));
    set_dsee_up_lbl = lv_label_create(du);
    lv_obj_set_width(set_dsee_up_lbl, 56);
    lv_obj_set_style_text_align(set_dsee_up_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(set_dsee_up_lbl, font_sm, 0);
    lv_obj_set_style_text_color(set_dsee_up_lbl, COL_MUTED, 0);
    make_round_btn(du, "+", 32, COL_PANEL, COL_BORDER, font_md, set_dsee_upsample_delta, (void *)(intptr_t)1);

    lv_obj_t *lim = make_set_row(set_list, "边播限速", 54);
    make_round_btn(lim, "-", 32, COL_PANEL, COL_BORDER, font_md, set_dl_limit_delta, (void *)(intptr_t)(-1));
    set_dl_limit_lbl = lv_label_create(lim);
    lv_obj_set_width(set_dl_limit_lbl, 56);
    lv_obj_set_style_text_align(set_dl_limit_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(set_dl_limit_lbl, font_sm, 0);
    lv_obj_set_style_text_color(set_dl_limit_lbl, COL_ACCENT, 0);
    make_round_btn(lim, "+", 32, COL_PANEL, COL_BORDER, font_md, set_dl_limit_delta, (void *)(intptr_t)1);

    make_set_link(set_list, "关于", "v" APP_VERSION, 52, show_about);

    lv_obj_update_layout(set_list);
    ui_curved_list_refresh(set_list);
}

void ui_create(void)
{
    load_fonts();
    build_home();
    build_nowplaying();
    build_feeds();
    build_eps();
    build_playlist();
    build_rcats();
    build_rstations();
    build_downloads();
    build_dl_status();
    build_settings();
    discover_ui_init(font_sm, font_md, font_lg);
    status_bar_create();
    create_vol_popup();

    np_return_scr = scr_home;
    update_home();
    lv_scr_load(scr_home);
}

void ui_poll(void)
{
    if (vol_popup && !lv_obj_has_flag(vol_popup, LV_OBJ_FLAG_HIDDEN) &&
        !vol_popup_dragging &&
        (uint32_t)(mono_ms() - vol_popup_at) >= VOLUME_POPUP_MS) {
        lv_obj_add_flag(vol_popup, LV_OBJ_FLAG_HIDDEN);
        if (vol_sync_pending) {
            vol_sync_pending = false;
            app_sync_system_volume();
        }
    }

    if (np_vol_arc_mode && !arc_dragging &&
        (uint32_t)(mono_ms() - np_vol_arc_at) >= VOL_ARC_TIMEOUT_MS) {
        np_vol_arc_mode = false;
        if (vol_sync_pending) {
            vol_sync_pending = false;
            app_sync_system_volume();
        }
        update_nowplaying();
    }

    if (vscroll_dirty && vscroll_dirty_list &&
        (uint32_t)(mono_ms() - vscroll_dirty_at) >= 300U) {
        lv_obj_t *dirty = vscroll_dirty_list;
        lv_obj_t *cur = lv_scr_act();
        vscroll_dirty = false;
        vscroll_dirty_list = NULL;
        if ((dirty == eps_list && cur == scr_eps) ||
            (dirty == feeds_list && cur == scr_feeds) ||
            (dirty == playlist_list && cur == scr_playlist)) {
            list_vscroll_refresh(dirty);
        }
    }

    if (bt_restart_pending && !wireless_bt_stopping() && !wireless_bt_running()) {
        bt_restart_pending = false;
        wireless_start_bt();
    }

    uint32_t now = mono_ms();
    if ((uint32_t)(now - last_ui_tick) < 250)
        return;
    last_ui_tick = now;

    lv_obj_t *act = lv_scr_act();
    unsigned int ep_ver = backend_episodes_version();
    if (ep_ver != last_ep_ver) {
        if (!(act == scr_feeds && feed_dragging)) {
            last_ep_ver = ep_ver;
            if (act == scr_feeds)
                render_feeds();
            else if (act == scr_eps)
                render_eps_ex(true);
        }
    }
    unsigned int pl_ver = backend_playlist_version();
    bool pl_active = backend_is_playlist_loop_active();
    unsigned int pl_cur_idx = backend_playlist_current_index();
    if (pl_ver != last_playlist_ver) {
        if (!(act == scr_feeds && feed_dragging)) {
            last_playlist_ver = pl_ver;
            last_pl_active = pl_active;
            last_pl_cur_idx = pl_cur_idx;
            if (act == scr_playlist)
                render_playlist_ex(true);
            else if (act == scr_feeds)
                render_feeds();
            else if (act == scr_eps)
                render_eps_ex(true);
        }
    } else if (act == scr_playlist &&
               (pl_active != last_pl_active || pl_cur_idx != last_pl_cur_idx)) {
        last_pl_active = pl_active;
        last_pl_cur_idx = pl_cur_idx;
        render_playlist_ex(true);
    }
    unsigned int radio_ver = backend_radios_version();
    if (radio_ver != last_radio_ver) {
        last_radio_ver = radio_ver;
        if (act == scr_rcats)
            render_rcats();
        else if (act == scr_rstations)
            render_rstations();
    }
    unsigned int dl_ver = backend_downloads_version();
    if (dl_ver != last_dl_ver) {
        last_dl_ver = dl_ver;
        if (act == scr_downloads)
            render_downloads();
    }
    unsigned int dlst_ver = backend_dl_status_version();
    if (dlst_ver != last_dlst_ver) {
        last_dlst_ver = dlst_ver;
        if (act == scr_dl_status)
            render_dl_status();
    }

    static bool vol_bt_mode_init;
    static bool last_vol_bt_mode;
    bool cur_vol_bt = app_volume_is_bluetooth();
    if (!vol_bt_mode_init) {
        vol_bt_mode_init = true;
        last_vol_bt_mode = cur_vol_bt;
    } else if (cur_vol_bt != last_vol_bt_mode) {
        last_vol_bt_mode = cur_vol_bt;
        update_nowplaying();
        update_settings_labels();
        show_volume_popup_ex(false);
    }

    if (act == scr_home)
        update_home();
    else if (act == scr_np)
        update_nowplaying();
    else if (act == scr_settings)
        update_settings_labels();
    discover_ui_poll();
}

void ui_on_screen_sleep(void)
{
    if (feed_dragging) {
        feed_drag_reset_visuals();
        render_feeds();
    }
    stop_all_vscrolls();
    if (vol_popup && !lv_obj_has_flag(vol_popup, LV_OBJ_FLAG_HIDDEN))
        lv_obj_add_flag(vol_popup, LV_OBJ_FLAG_HIDDEN);
    if (vol_sync_pending) {
        vol_sync_pending = false;
        app_sync_system_volume();
    }
}

void ui_on_screen_wake(void)
{
    status_bar_force_refresh();
    lv_obj_t *act = lv_scr_act();
    if (act == scr_home) {
        update_home();
    } else if (act == scr_np) {
        update_nowplaying();
        if (np_title_clip && np_title_lbl)
            setup_vscroll_label(np_title_clip, np_title_lbl, LV_ALIGN_CENTER, LV_ALIGN_TOP_MID);
    } else if (act == scr_feeds) {
        list_vscroll_refresh(feeds_list);
    } else if (act == scr_eps) {
        list_vscroll_refresh(eps_list);
    } else if (act == scr_playlist) {
        list_vscroll_refresh(playlist_list);
    } else if (act == scr_settings) {
        update_settings_labels();
    }
    if (act)
        lv_obj_invalidate(act);
}

void ui_show_poweroff_screen(void)
{
    ui_on_screen_sleep();
    status_bar_set_visible(false);

    if (!scr_poweroff) {
        scr_poweroff = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(scr_poweroff, lv_color_hex(0x090B10), 0);
        lv_obj_set_style_bg_opa(scr_poweroff, LV_OPA_COVER, 0);
        lv_obj_clear_flag(scr_poweroff, LV_OBJ_FLAG_SCROLLABLE);

        po_arc = lv_arc_create(scr_poweroff);
        lv_obj_set_size(po_arc, 336, 336);
        lv_obj_center(po_arc);
        lv_arc_set_rotation(po_arc, 270);
        lv_arc_set_bg_angles(po_arc, 0, 360);
        lv_arc_set_range(po_arc, 0, 360);
        lv_arc_set_value(po_arc, 120);
        lv_obj_clear_flag(po_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(po_arc, 8, LV_PART_MAIN);
        lv_obj_set_style_arc_width(po_arc, 8, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(po_arc, lv_color_hex(0x1B2232), LV_PART_MAIN);
        lv_obj_set_style_arc_color(po_arc, COL_ACCENT, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(po_arc, true, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(po_arc, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_border_width(po_arc, 0, LV_PART_KNOB);

        lv_obj_t *inner_ring = lv_obj_create(scr_poweroff);
        lv_obj_clear_flag(inner_ring, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(inner_ring, 124, 124);
        lv_obj_align(inner_ring, LV_ALIGN_TOP_MID, 0, 89);
        lv_obj_set_style_radius(inner_ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(inner_ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(inner_ring, 1, 0);
        lv_obj_set_style_border_color(inner_ring, lv_color_hex(0x2B344A), 0);

        po_icon_bg = lv_obj_create(scr_poweroff);
        lv_obj_clear_flag(po_icon_bg, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(po_icon_bg, 86, 86);
        lv_obj_align(po_icon_bg, LV_ALIGN_TOP_MID, 0, 108);
        lv_obj_set_style_radius(po_icon_bg, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(po_icon_bg, lv_color_hex(0x2B2014), 0);
        lv_obj_set_style_border_width(po_icon_bg, 2, 0);
        lv_obj_set_style_border_color(po_icon_bg, COL_ACCENT, 0);

        lv_obj_t *ico = lv_label_create(po_icon_bg);
        lv_label_set_text(ico, LV_SYMBOL_POWER);
        lv_obj_set_style_text_font(ico, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(ico, COL_ACCENT, 0);
        lv_obj_center(ico);

        po_title_lbl = lv_label_create(scr_poweroff);
        lv_obj_set_style_text_font(po_title_lbl, font_lg, 0);
        lv_obj_set_style_text_color(po_title_lbl, COL_TEXT, 0);
        lv_label_set_text(po_title_lbl, "正在关机...");
        lv_obj_align(po_title_lbl, LV_ALIGN_TOP_MID, 0, 224);

        po_sub_lbl = lv_label_create(scr_poweroff);
        lv_obj_set_style_text_font(po_sub_lbl, font_sm, 0);
        lv_obj_set_style_text_color(po_sub_lbl, COL_MUTED, 0);
        lv_label_set_text(po_sub_lbl, "正在保存数据...");
        lv_obj_align(po_sub_lbl, LV_ALIGN_TOP_MID, 0, 260);
    }

    lv_scr_load(scr_poweroff);
    lv_refr_now(NULL);
}

void ui_update_poweroff_anim(uint32_t elapsed_ms, int stage, bool done, uint32_t outro_ms)
{
    if (!scr_poweroff || !po_arc || !po_title_lbl || !po_sub_lbl || !po_icon_bg)
        return;

    if (!done) {
        uint16_t rot = (uint16_t)((270U + (elapsed_ms * 180U) / 1000U) % 360U);
        int16_t sweep = (int16_t)(120U + (elapsed_ms < 600U ? (elapsed_ms * 120U) / 600U : 120U));
        lv_arc_set_rotation(po_arc, rot);
        lv_arc_set_value(po_arc, sweep);
        set_label_if_changed(po_title_lbl, "正在关机...");
        if (stage == 1)
            set_label_if_changed(po_sub_lbl, "正在保存播放进度...");
        else if (stage == 2)
            set_label_if_changed(po_sub_lbl, "正在关闭蓝牙与网络...");
        else
            set_label_if_changed(po_sub_lbl, "已安全保存");
    } else {
        uint32_t p = outro_ms > 400U ? 400U : outro_ms;
        int16_t sweep = (int16_t)((240U * (400U - p)) / 400U);
        lv_opa_t opa = (lv_opa_t)((255U * (400U - p)) / 400U);
        lv_arc_set_value(po_arc, sweep);
        lv_obj_set_style_arc_opa(po_arc, opa, LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(po_arc, opa, LV_PART_MAIN);
        lv_obj_set_style_border_opa(po_icon_bg, opa, 0);
        lv_obj_set_style_bg_opa(po_icon_bg, opa, 0);
        lv_obj_t *ico = lv_obj_get_child(po_icon_bg, 0);
        if (ico)
            lv_obj_set_style_text_opa(ico, opa, 0);
        set_label_if_changed(po_title_lbl, "再见");
        set_label_if_changed(po_sub_lbl, "即将断电");
        lv_obj_set_style_text_opa(po_title_lbl, opa, 0);
        lv_obj_set_style_text_opa(po_sub_lbl, opa, 0);
    }
}

void ui_destroy(void)
{
    discover_ui_destroy();
    stop_all_vscrolls();
    feed_vscroll_count = 0;
    ep_vscroll_count = 0;
    pl_vscroll_count = 0;
    if (ft_sm_ok) { lv_ft_font_destroy(ft_sm.font); ft_sm_ok = false; }
    if (ft_md_ok) { lv_ft_font_destroy(ft_md.font); ft_md_ok = false; }
    if (ft_lg_ok) { lv_ft_font_destroy(ft_lg.font); ft_lg_ok = false; }
}
