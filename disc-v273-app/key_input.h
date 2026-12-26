#ifndef DISC_PR_KEY_INPUT_H
#define DISC_PR_KEY_INPUT_H

#include <stdbool.h>

bool key_input_open(void);
int key_input_get_fd(void);
void key_input_close(void);
void key_input_poll(void);

#endif
