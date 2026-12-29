#ifndef DISC_PR_APP_H
#define DISC_PR_APP_H

#include <limits.h>
#include <stdbool.h>
#include <sys/types.h>

#include "disc_hw.h"

#define APP_AUDIO_RATE 48000U
#define APP_VOLUME_MAX 120U
#define APP_VOLUME_STEP 1
#define APP_VOLUME_DEFAULT 20U
#define APP_BT_VOLUME_DEFAULT 55U
#define APP_MIN_BRIGHTNESS 10
#define APP_IPC_DIR "/tmp/disc-podcast-radio"
#define APP_TF_ROOT "/tmp/sdcard"

typedef struct {
    bool audio_enabled;
    bool audio_ready;
    bool audio_error;
    bool poweroff_requested;
    disc_hw_audio *audio;
    unsigned int volume;
    char app_dir[PATH_MAX];
    char data_dir[PATH_MAX];

    bool wifi_ready;
    bool wifi_connected;
    char wifi_ip[32];
    char wifi_ssid[64];
    char wifi_bssid[18];

    bool bt_enabled;
    bool bt_ready;
    bool bt_connected;
    char bt_addr[18];
    char bt_name[64];
} app_state;

extern app_state app;

void app_log_init(void);
void app_log_close(void);
void app_logf(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void app_logf_sync(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

void app_init_volume(void);
void app_sync_system_volume(void);
unsigned int app_volume_to_attenuation(unsigned int percent);
int app_apply_volume(disc_hw_audio *session, unsigned int percent);
int app_set_volume(unsigned int percent);
unsigned int app_get_volume(void);
unsigned int app_get_local_volume(void);
bool app_volume_is_bluetooth(void);
void app_on_audio_route_changed(bool bt_active, const char *bt_mac);

void app_dac_mark_ready(unsigned int initial_rate);
bool app_dac_is_powered(void);
int app_dac_set_power(bool powered);
int app_dac_set_rate(unsigned int rate_hz);
int app_dac_set_mute(bool muted);

void app_set_wifi_state(bool ready, bool connected, const char *ip, const char *ssid, const char *bssid);
void app_get_wifi_state(bool *ready, bool *connected, char *ip, size_t ip_sz, char *ssid, size_t ssid_sz);

void app_set_bt_state(bool enabled, bool ready, bool connected, const char *addr, const char *name);
void app_get_bt_state(bool *enabled, bool *ready, bool *connected, char *addr, size_t addr_sz, char *name, size_t name_sz);

void app_request_exit(void);
bool app_exiting(void);

#endif
