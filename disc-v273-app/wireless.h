#ifndef DISC_PR_WIRELESS_H
#define DISC_PR_WIRELESS_H

#include <stdbool.h>

typedef void (*wireless_event_cb_t)(bool is_bt, const char *tag, const char *rest);

void wireless_set_callback(wireless_event_cb_t cb);

int wireless_start_wifi(void);
void wireless_stop_wifi(void);
bool wireless_wifi_running(void);
bool wireless_send_wifi(const char *line);

int wireless_start_bt(void);
void wireless_stop_bt(void);
void wireless_stop_bt_async(void);
bool wireless_bt_stopping(void);
bool wireless_bt_running(void);
bool wireless_send_bt(const char *line);
void wireless_check_bt_link(void);
void wireless_request_bt_check(void);
void wireless_notify_bt_audio_lost(void);
void wireless_set_wifi_powersave(bool enable);
int wireless_get_poll_fds(int *fds, int max_fds);

void wireless_poll(void);
void wireless_shutdown(void);

#endif
