#ifndef DISC_PR_DISCOVER_UI_H
#define DISC_PR_DISCOVER_UI_H

#include "lvgl/lvgl.h"

void discover_ui_init(const lv_font_t *f_sm, const lv_font_t *f_md, const lv_font_t *f_lg);
void discover_ui_open(lv_obj_t *back_screen);
void discover_ui_poll(void);
void discover_ui_destroy(void);

#endif /* DISC_PR_DISCOVER_UI_H */
