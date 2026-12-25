#ifndef DISC_PR_UI_H
#define DISC_PR_UI_H

#include "lvgl/lvgl.h"

void ui_create(void);
void ui_poll(void);
void ui_destroy(void);
void ui_show_volume_popup(void);
void ui_audio_ready_changed(void);
void ui_on_wireless_event(bool is_bt, const char *tag, const char *rest);

void ui_curved_list_attach(lv_obj_t *list);
void ui_curved_list_refresh(lv_obj_t *list);

#endif
