#ifndef DISC_PR_SCREEN_CONTROL_H
#define DISC_PR_SCREEN_CONTROL_H

#include <stdbool.h>

void screen_control_init(void);
bool screen_control_is_off(void);
unsigned int screen_control_get_wake_brightness(void);
void screen_control_sleep(void);
void screen_control_wake(void);
void screen_control_toggle(void);

#endif
