#ifndef DISC_PR_STATUS_BAR_H
#define DISC_PR_STATUS_BAR_H

#include <stdbool.h>

void status_bar_create(void);
void status_bar_update(void);
void status_bar_force_refresh(void);
void status_bar_set_visible(bool visible);
void status_bar_check_battery_guard(void);

#endif
