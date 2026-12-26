#include "app.h"
#include "backend.h"
#include "disc_hw.h"
#include "evdev.h"
#include "fbdev.h"
#include "key_input.h"
#include "lvgl/lvgl.h"
#include "player.h"
#include "screen_control.h"
#include "status_bar.h"
#include "ui.h"
#include "wireless.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <glob.h>
#include <libgen.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SCREEN_SIZE 360
#define TOUCH_NAME "cst816t"

typedef struct {
    pthread_t thread;
    atomic_bool finished;
    unsigned int initial_volume;
    disc_hw_audio *session;
} audio_startup_t;

static lv_color_t pixels[SCREEN_SIZE * SCREEN_SIZE];

static void on_signal(int sig)
{
    (void)sig;
    app_request_exit();
}

static void resolve_app_dir(void)
{
    char exe[PATH_MAX] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *d = dirname(exe);
        snprintf(app.app_dir, sizeof(app.app_dir), "%s", d);
    } else if (!getcwd(app.app_dir, sizeof(app.app_dir))) {
        snprintf(app.app_dir, sizeof(app.app_dir), ".");
    }
    snprintf(app.data_dir, sizeof(app.data_dir), "%s/data", app.app_dir);
    mkdir(app.data_dir, 0755);
}

static void *audio_init_worker(void *arg)
{
    audio_startup_t *st = arg;
    disc_hw_audio *session = NULL;
    int r = disc_hw_audio_open(&session, APP_AUDIO_RATE);
    if (r != 0) {
        app_logf("main", "disc_hw_audio_open(48000) failed: %s", strerror(-r));
    } else {
        unsigned int att = app_volume_to_attenuation(st->initial_volume);
        (void)disc_hw_audio_set_attenuation(session, att, att);
        app_logf("main", "CS43131 DAC ready (48000 Hz, vol=%u)", st->initial_volume);
    }
    st->session = session;
    atomic_store(&st->finished, true);
    return NULL;
}

static bool open_touch(const char *path)
{
    if (path)
        return evdev_set_file(path);

    glob_t devices = {0};
    bool opened = false;
    if (glob("/dev/input/event*", 0, NULL, &devices) == 0) {
        for (size_t i = 0; i < devices.gl_pathc; ++i) {
            char name[64] = {0};
            int fd = open(devices.gl_pathv[i], O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                continue;
            int r = ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
            close(fd);
            if (r > 0 && strcmp(name, TOUCH_NAME) == 0) {
                opened = evdev_set_file(devices.gl_pathv[i]);
                break;
            }
        }
    }
    globfree(&devices);
    return opened;
}

static void read_touch(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    data->continue_reading = evdev_read(drv, data);
}

static uint64_t monotonic_ms64(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000ULL + (uint64_t)now.tv_nsec / 1000000ULL;
}

static uint32_t monotonic_ms(void)
{
    return (uint32_t)monotonic_ms64();
}

static int run_app(const char *touch_path)
{
    int result = -1;
    audio_startup_t audio_st = {.initial_volume = app_get_volume()};
    bool audio_starting = false;
    struct fb_var_screeninfo orig;

    int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb < 0) {
        perror("open /dev/fb0");
        return -1;
    }
    if (ioctl(fb, FBIOGET_VSCREENINFO, &orig) < 0) {
        perror("FBIOGET_VSCREENINFO");
        close(fb);
        return -1;
    }
    if (orig.xres != SCREEN_SIZE || orig.yres != SCREEN_SIZE ||
        orig.bits_per_pixel != 32 || orig.yres_virtual < 2 * SCREEN_SIZE) {
        fprintf(stderr, "Expected 360x360 32-bit double-buffered framebuffer\n");
        close(fb);
        return -1;
    }
    if (!open_touch(touch_path)) {
        fprintf(stderr, "Cannot open touch device\n");
        close(fb);
        return -1;
    }

    lv_init();
    fbdev_init();
    if (!fbdev_is_ready()) {
        fprintf(stderr, "Framebuffer page flipping unavailable\n");
        goto cleanup;
    }

    lv_disp_draw_buf_t dbuf;
    lv_disp_draw_buf_init(&dbuf, pixels, NULL, SCREEN_SIZE * SCREEN_SIZE);
    lv_disp_drv_t disp;
    lv_disp_drv_init(&disp);
    disp.draw_buf = &dbuf;
    disp.flush_cb = fbdev_flush;
    disp.hor_res = SCREEN_SIZE;
    disp.ver_res = SCREEN_SIZE;
    disp.rotated = LV_DISP_ROT_180;
    disp.sw_rotate = 1;
    if (!lv_disp_drv_register(&disp))
        goto cleanup;

    lv_indev_drv_t indev;
    lv_indev_drv_init(&indev);
    indev.type = LV_INDEV_TYPE_POINTER;
    indev.read_cb = read_touch;
    indev.gesture_limit = 40;
    indev.gesture_min_velocity = 2;
    if (!lv_indev_drv_register(&indev))
        goto cleanup;

    wireless_set_callback(ui_on_wireless_event);
    ui_create();
    lv_refr_now(NULL);

    if (app.audio_enabled && !app_exiting()) {
        if (pthread_create(&audio_st.thread, NULL, audio_init_worker, &audio_st) == 0)
            audio_starting = true;
        else
            app.audio_error = true;
    }

    (void)player_init();
    (void)backend_start();
    (void)wireless_start_wifi();
    (void)key_input_open();
    screen_control_init();

    uint32_t prev = monotonic_ms();
    uint64_t last_pm_check_ms = 0;
    uint64_t last_sleep_check_ms = 0;
    while (!app_exiting() && fbdev_is_ready()) {
        uint64_t now64 = monotonic_ms64();
        uint32_t now = (uint32_t)now64;
        lv_tick_inc(now - prev);
        prev = now;

        if (audio_starting && atomic_load(&audio_st.finished)) {
            pthread_join(audio_st.thread, NULL);
            audio_starting = false;
            app.audio = audio_st.session;
            if (app.audio) {
                app_dac_mark_ready(APP_AUDIO_RATE);
                player_notify_dac_ready();
            }
            app.audio_ready = app.audio != NULL;
            app.audio_error = !app.audio_ready;
            ui_audio_ready_changed();
        }

        key_input_poll();
        wireless_poll();
        backend_poll_files();
        status_bar_check_battery_guard();

        if (now64 - last_pm_check_ms >= 1000ULL) {
            last_pm_check_ms = now64;
            player_snapshot_t snap;
            player_get_snapshot(&snap);
            const dl_status_t *dlst = backend_get_dl_status();
            bool need_active_wifi = ((snap.state == PLAYER_PLAYING || snap.state == PLAYER_CONNECTING) &&
                                     strcmp(snap.media_type, "radio") == 0) ||
                                    (dlst && dlst->active > 0);
            wireless_set_wifi_powersave(!need_active_wifi);
        }

        bool scr_off = screen_control_is_off();
        if (!scr_off) {
            status_bar_update();
            ui_poll();
            lv_timer_handler();

            if (now64 - last_sleep_check_ms >= 500ULL) {
                last_sleep_check_ms = now64;
                int sleep_sec = backend_get_auto_sleep_sec();
                if (sleep_sec > 0) {
                    player_snapshot_t snap;
                    player_get_snapshot(&snap);
                    if (snap.state == PLAYER_PLAYING &&
                        lv_disp_get_inactive_time(NULL) >= (uint32_t)sleep_sec * 1000U) {
                        screen_control_sleep();
                        scr_off = screen_control_is_off();
                        if (scr_off)
                            app_logf("main", "Auto screen off after %ds inactivity while playing", sleep_sec);
                    }
                }
            }
        }

        struct pollfd pfds[4];
        int nfds = 0;
        int kfd = key_input_get_fd();
        if (kfd >= 0) {
            pfds[nfds].fd = kfd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            ++nfds;
        }
        int wfds[2];
        int nw = wireless_get_poll_fds(wfds, 2);
        for (int i = 0; i < nw && nfds < 4; ++i) {
            pfds[nfds].fd = wfds[i];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            ++nfds;
        }
        int timeout_ms = scr_off ? 200 : 5;
        if (nfds > 0)
            (void)poll(pfds, (nfds_t)nfds, timeout_ms);
        else
            usleep((useconds_t)timeout_ms * 1000U);
    }
    result = fbdev_is_ready() ? 0 : -1;

cleanup:
    {
        uint64_t exit_t0 = monotonic_ms64();
        uint64_t step_t0 = exit_t0;
        app_logf_sync("exit", "[1/7] exit requested (poweroff=%d, bt=%d, wifi=%d)",
                      app.poweroff_requested ? 1 : 0,
                      wireless_bt_running() || wireless_bt_stopping() ? 1 : 0,
                      wireless_wifi_running() ? 1 : 0);

        screen_control_wake();
        app_sync_system_volume();

        step_t0 = monotonic_ms64();
        player_shutdown();
        app_logf_sync("exit", "[2/7] player_shutdown done in %llums (quick=%d)",
                      (unsigned long long)(monotonic_ms64() - step_t0),
                      player_needs_quick_exit() ? 1 : 0);

        if (audio_starting) {
            pthread_join(audio_st.thread, NULL);
            app.audio = audio_st.session;
        }

        step_t0 = monotonic_ms64();
        backend_stop();
        app_logf_sync("exit", "[3/7] backend_stop done in %llums",
                      (unsigned long long)(monotonic_ms64() - step_t0));

        step_t0 = monotonic_ms64();
        wireless_shutdown();
        app_logf_sync("exit", "[4/7] wireless_shutdown done in %llums",
                      (unsigned long long)(monotonic_ms64() - step_t0));

        step_t0 = monotonic_ms64();
        key_input_close();
        ui_destroy();
        evdev_close();
        fbdev_exit();
        if (ioctl(fb, FBIOPAN_DISPLAY, &orig) < 0) {
            perror("restore framebuffer");
            result = -1;
        }
        close(fb);
        app_logf_sync("exit", "[5/7] ui/fb restored in %llums",
                      (unsigned long long)(monotonic_ms64() - step_t0));

        step_t0 = monotonic_ms64();
        disc_hw_audio_close(app.audio);
        app.audio = NULL;
        app_logf_sync("exit", "[6/7] dac closed in %llums",
                      (unsigned long long)(monotonic_ms64() - step_t0));

        app_logf_sync("exit", "[7/7] podcast_radio exiting cleanly (rc=%d, poweroff=%d, total=%llums)",
                      result, app.poweroff_requested ? 1 : 0,
                      (unsigned long long)(monotonic_ms64() - exit_t0));
        app_log_close();
    }
    return result;
}

static void usage(FILE *s)
{
    fputs("Usage: podcast_radio [--no-audio] [--touch /dev/input/eventN]\n"
          "       podcast_radio --help\n", s);
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        {"no-audio", no_argument, NULL, 'n'},
        {"touch", required_argument, NULL, 't'},
        {"help", no_argument, NULL, 'h'},
        {0}
    };
    const char *touch_path = NULL;
    int opt;
    while ((opt = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (opt) {
        case 'n':
            app.audio_enabled = false;
            break;
        case 't':
            touch_path = optarg;
            break;
        case 'h':
            usage(stdout);
            return EXIT_SUCCESS;
        default:
            usage(stderr);
            return 2;
        }
    }

    if (app.audio_enabled) {
        const char *mode = getenv("FIIO_APP_AUDIO_MODE");
        if (mode && strcmp(mode, "managed") == 0) {
            fprintf(stderr, "Please use audio_mode=\"self\" in app.json\n");
            return EXIT_FAILURE;
        }
    }

    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    resolve_app_dir();
    app_log_init();
    app_logf("main", "podcast_radio started (data_dir=%s, audio=%d)", app.data_dir, app.audio_enabled ? 1 : 0);
    app_init_volume();
    int rc = run_app(touch_path);
    if (app.poweroff_requested) {
        sync();
        execl("/sbin/poweroff", "poweroff", (char *)NULL);
        return EXIT_FAILURE;
    }
    if (player_needs_quick_exit())
        _exit(rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
