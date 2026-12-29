#ifndef DISC_PR_UI_H
#define DISC_PR_UI_H

#include <stdbool.h>
#include <stdint.h>

#include "lvgl/lvgl.h"

void ui_create(void);
void ui_poll(void);
void ui_destroy(void);
void ui_show_volume_popup(void);
void ui_audio_ready_changed(void);
void ui_on_wireless_event(bool is_bt, const char *tag, const char *rest);
void ui_on_screen_sleep(void);
void ui_on_screen_wake(void);
void ui_show_poweroff_screen(void);
void ui_update_poweroff_anim(uint32_t elapsed_ms, int stage, bool done, uint32_t outro_ms);

void ui_curved_list_attach(lv_obj_t *list);
void ui_curved_list_refresh(lv_obj_t *list);
void ui_open_nowplaying_from(lv_obj_t *from);

#endif
