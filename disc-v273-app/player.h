#ifndef DISC_PR_PLAYER_H
#define DISC_PR_PLAYER_H

#include <stdbool.h>

typedef enum {
    PLAYER_STOPPED = 0,
    PLAYER_CONNECTING,
    PLAYER_PLAYING,
    PLAYER_PAUSED,
    PLAYER_FINISHED,
    PLAYER_ERROR,
} player_state_t;

typedef struct {
    player_state_t state;
    unsigned int gen;
    int pos_sec;
    int dur_sec;
    bool bt_active;
    bool dsee_active;
    int dsee_eff_mode;
    unsigned int out_rate;
    char media_type[16];
    char title[192];
    char subtitle[128];
    char error_msg[192];
} player_snapshot_t;

int player_init(void);
void player_shutdown(void);
bool player_needs_quick_exit(void);

int player_play(const char *play_url, const char *orig_url,
                const char *media_type, const char *title,
                const char *subtitle, int resume_sec, int dur_sec);
void player_set_connecting_hint(const char *media_type, const char *title, const char *subtitle);
void player_toggle_pause(void);
void player_set_paused(bool paused);
void player_request_stop(void);
void player_request_seek(int sec);
void player_seek_relative(int delta_sec);
void player_save_breakpoint_now(void);
void player_notify_dac_ready(void);
void player_set_dsee_mode(int mode);
int player_get_dsee_mode(void);
void player_set_dsee_upsample(int upsample);
int player_get_dsee_upsample(void);
void player_get_snapshot(player_snapshot_t *out);

#endif
