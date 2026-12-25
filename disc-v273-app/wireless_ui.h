#ifndef DISC_PR_WIRELESS_UI_H
#define DISC_PR_WIRELESS_UI_H

#include <stdbool.h>
#include "lvgl/lvgl.h"

void wireless_ui_create(const lv_font_t *font14, const lv_font_t *font16);
void wireless_ui_open(lv_obj_t *back_screen, bool bluetooth);
void wireless_ui_on_event(bool is_bt, const char *tag, const char *rest);
void wireless_ui_destroy(void);

#endif
