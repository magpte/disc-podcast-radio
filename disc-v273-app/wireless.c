#include "wireless.h"

#include "app.h"
#include "audio_out.h"
#include "backend.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    bool is_bt;
    pid_t pid;
    int fd;
    char line[768];
    size_t line_len;
    bool oversized;
    bool stopping;
    uint32_t stop_at_ms;
} wireless_proc_t;

static atomic_bool g_bt_check_pending = false;
static bool g_bt_check_inflight = false;
static uint32_t g_bt_check_sent_ms = 0;

static uint32_t wl_mono_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static wireless_proc_t wifi_proc = {.is_bt = false, .pid = -1, .fd = -1};
static wireless_proc_t bt_proc = {.is_bt = true, .pid = -1, .fd = -1};
static wireless_event_cb_t event_cb;
static int g_wifi_pm_state = -1;

void wireless_set_callback(wireless_event_cb_t cb)
{
    event_cb = cb;
}

static int start_proc(wireless_proc_t *p, const char *script_name, const char *arg1, const char *arg2)
{
    if (p->pid > 0)
        return 0;

    char script[PATH_MAX];
    snprintf(script, sizeof(script), "%s/%s", app.app_dir, script_name);
    if (access(script, R_OK) != 0) {
        fprintf(stderr, "[wireless] Missing script: %s\n", script);
        return -1;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
        perror("[wireless] socketpair");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        dup2(sv[1], STDIN_FILENO);
        dup2(sv[1], STDOUT_FILENO);
        close(sv[0]);
        close(sv[1]);
        int err_fd = open(p->is_bt ? APP_IPC_DIR "/bt_ctl.log" : APP_IPC_DIR "/wifi_ctl.log",
                          O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (err_fd >= 0) {
            dup2(err_fd, STDERR_FILENO);
            close(err_fd);
        }
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 1024)
            max_fd = 1024;
        for (int fd = 3; fd < (int)max_fd; ++fd)
            close(fd);
        if (arg1 && arg2)
            execl("/bin/sh", "sh", script, arg1, arg2, (char *)NULL);
        else if (arg1)
            execl("/bin/sh", "sh", script, arg1, (char *)NULL);
        else
            execl("/bin/sh", "sh", script, (char *)NULL);
        _exit(127);
    }

    close(sv[1]);
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    p->pid = pid;
    p->fd = sv[0];
    p->line_len = 0;
    p->oversized = false;
    p->stopping = false;
    p->stop_at_ms = 0;
    if (p->is_bt) {
        g_bt_check_inflight = false;
        g_bt_check_sent_ms = 0;
    }
    return 0;
}

static void stop_proc(wireless_proc_t *p, int wait_ms)
{
    uint32_t t0 = wl_mono_ms();
    bool had_pid = (p->pid > 0);
    bool used_kill = false;
    if (p->fd >= 0) {
        close(p->fd);
        p->fd = -1;
    }
    if (p->pid > 0) {
        if (!p->stopping) {
            kill(p->pid, SIGTERM);
            p->stopping = true;
        }
        int elapsed = 0;
        while (elapsed < wait_ms) {
            int status = 0;
            pid_t r = waitpid(p->pid, &status, WNOHANG);
            if (r == p->pid || r < 0) {
                p->pid = -1;
                break;
            }
            usleep(50000);
            elapsed += 50;
        }
        if (p->pid > 0) {
            used_kill = true;
            (void)kill(-p->pid, SIGKILL);
            kill(p->pid, SIGKILL);
            waitpid(p->pid, NULL, 0);
            p->pid = -1;
        }
    }
    p->line_len = 0;
    p->oversized = false;
    p->stopping = false;
    p->stop_at_ms = 0;
    if (p->is_bt) {
        g_bt_check_inflight = false;
        g_bt_check_sent_ms = 0;
    }
    if (had_pid && used_kill) {
        app_logf_sync("wireless", "Stopped %s helper in %ums (sigkill=1)",
                      p->is_bt ? "BT" : "Wi-Fi",
                      (unsigned int)(wl_mono_ms() - t0));
    }
}

static bool send_line(wireless_proc_t *p, const char *line)
{
    if (p->fd < 0 || !line)
        return false;
    size_t len = strlen(line);
    ssize_t n = send(p->fd, line, len, MSG_NOSIGNAL);
    return n == (ssize_t)len;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void unescape_wpa_ssid(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0)
        return;
    dst[0] = '\0';
    if (!src)
        return;

    size_t i = 0;
    size_t j = 0;
    while (src[i] != '\0' && j + 1 < dst_sz) {
        if (src[i] == '\\' && src[i + 1] != '\0') {
            char next = src[i + 1];
            if (next == 'x' || next == 'X') {
                int hi = hex_nibble(src[i + 2]);
                int lo = (hi >= 0) ? hex_nibble(src[i + 3]) : -1;
                if (hi >= 0 && lo >= 0) {
                    dst[j++] = (char)((hi << 4) | lo);
                    i += 4;
                    continue;
                }
            } else if (next == '\\' || next == '"') {
                dst[j++] = next;
                i += 2;
                continue;
            } else if (next == 't') {
                dst[j++] = '\t';
                i += 2;
                continue;
            } else if (next == 'e') {
                dst[j++] = '\x1b';
                i += 2;
                continue;
            }
            dst[j++] = next;
            i += 2;
            continue;
        }
        dst[j++] = src[i++];
    }
    dst[j] = '\0';

    size_t start = 0;
    while (dst[start] == ' ' || dst[start] == '\t' || dst[start] == '\r' || dst[start] == '\n')
        ++start;
    size_t end = strlen(dst);
    while (end > start && (dst[end - 1] == ' ' || dst[end - 1] == '\t' ||
                           dst[end - 1] == '\r' || dst[end - 1] == '\n'))
        --end;
    if (start > 0)
        memmove(dst, dst + start, end - start);
    dst[end - start] = '\0';
}

static void notify_audio_route_change(bool bt_active, const char *bt_mac)
{
    bool was_bt = app_volume_is_bluetooth();
    app_on_audio_route_changed(bt_active, bt_mac);
    if (bt_active != was_bt && !app_exiting())
        backend_apply_route_dsee(bt_active);
    audio_out_set_bluetooth(bt_active ? bt_mac : "");
}

static void handle_line(wireless_proc_t *p, char *line)
{
    char *tab = strchr(line, '\t');
    const char *tag = line;
    const char *rest = "";
    if (tab) {
        *tab = '\0';
        rest = tab + 1;
    }

    if (!p->is_bt) {
        bool ready = false, conn = false;
        char ip[32], ssid[64];
        app_get_wifi_state(&ready, &conn, ip, sizeof(ip), ssid, sizeof(ssid));
        if (strcmp(tag, "READY") == 0) {
            app_set_wifi_state(true, conn, ip, ssid, NULL);
        } else if (strcmp(tag, "IP") == 0) {
            app_set_wifi_state(true, rest[0] != '\0', rest, ssid, NULL);
            app_logf("wireless", "Wi-Fi IP=%s", rest[0] ? rest : "(none)");
        } else if (strcmp(tag, "SSID") == 0) {
            char decoded[64];
            unescape_wpa_ssid(rest, decoded, sizeof(decoded));
            app_set_wifi_state(true, conn, ip, decoded, NULL);
            app_logf("wireless", "Wi-Fi SSID=%s", decoded[0] ? decoded : "(none)");
        } else if (strcmp(tag, "LINK") == 0) {
            if (rest[0] == '\0') {
                g_wifi_pm_state = -1;
                app_set_wifi_state(ready, false, "", "", "");
                app_logf("wireless", "Wi-Fi LINK down");
            } else {
                app_set_wifi_state(ready, true, ip, ssid, rest);
            }
        } else if (strcmp(tag, "INFO") == 0) {
            /* Suppress routine wl init/PM chatter */
        } else if (strcmp(tag, "ERROR") == 0 || strcmp(tag, "WARN") == 0) {
            app_logf("wireless", "Wi-Fi %s: %s", tag, rest);
        }
    } else {
        bool en = true, ready = false, conn = false;
        char addr[18], name[64];
        app_get_bt_state(&en, &ready, &conn, addr, sizeof(addr), name, sizeof(name));
        if (strcmp(tag, "READY") == 0) {
            app_set_bt_state(true, true, conn, addr, name);
        } else if (strcmp(tag, "CHECK_OK") == 0) {
            g_bt_check_inflight = false;
            return;
        } else if (strcmp(tag, "NAME") == 0) {
            app_set_bt_state(true, ready, conn, addr, rest);
        } else if (strcmp(tag, "LINK") == 0) {
            if (rest[0] == '\0') {
                g_bt_check_inflight = false;
                app_set_bt_state(true, ready, false, "", "");
                notify_audio_route_change(false, "");
                if (conn)
                    app_logf("wireless", "BT LINK disconnected");
            } else {
                app_set_bt_state(true, ready, true, rest, name);
                notify_audio_route_change(true, rest);
                app_logf("wireless", "BT LINK connected=%s", rest);
            }
        } else if (strcmp(tag, "INFO") == 0) {
            /* Suppress routine BT info chatter */
        } else if (strcmp(tag, "ERROR") == 0 || strcmp(tag, "WARN") == 0) {
            app_logf("wireless", "BT %s: %s", tag, rest);
        }
    }

    if (event_cb)
        event_cb(p->is_bt, tag, rest);
}

static void poll_proc(wireless_proc_t *p)
{
    if (p->fd >= 0) {
        char buf[512];
        for (;;) {
            ssize_t n = read(p->fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                    break;
                close(p->fd);
                p->fd = -1;
                break;
            }
            if (n == 0) {
                close(p->fd);
                p->fd = -1;
                break;
            }
            for (ssize_t i = 0; i < n; ++i) {
                char c = buf[i];
                if (c == '\n') {
                    if (!p->oversized) {
                        p->line[p->line_len] = '\0';
                        handle_line(p, p->line);
                    }
                    p->line_len = 0;
                    p->oversized = false;
                } else if (c != '\r' && !p->oversized) {
                    if (p->line_len + 1 < sizeof(p->line))
                        p->line[p->line_len++] = c;
                    else
                        p->oversized = true;
                }
            }
        }
    }

    if (p->pid > 0) {
        int status = 0;
        pid_t r = waitpid(p->pid, &status, WNOHANG);
        if (r == p->pid) {
            p->pid = -1;
            p->stopping = false;
            p->stop_at_ms = 0;
            if (p->fd >= 0) {
                close(p->fd);
                p->fd = -1;
            }
            if (!p->is_bt)
                app_set_wifi_state(false, false, "", "", "");
            else {
                app_set_bt_state(false, false, false, "", "");
                notify_audio_route_change(false, "");
            }
            app_logf("wireless", "%s helper exited (status=0x%x)", p->is_bt ? "BT" : "Wi-Fi", status);
            if (event_cb)
                event_cb(p->is_bt, "EXITED", "");
        } else if (p->stopping && (uint32_t)(wl_mono_ms() - p->stop_at_ms) >= 4500U) {
            (void)kill(-p->pid, SIGKILL);
            kill(p->pid, SIGKILL);
            p->stop_at_ms = wl_mono_ms();
        }
    }
}

int wireless_start_wifi(void)
{
    char saved_arg[PATH_MAX];
    snprintf(saved_arg, sizeof(saved_arg), "%s/wifi_saved.conf", app.data_dir);
    g_wifi_pm_state = -1;
    return start_proc(&wifi_proc, "wifi_ctl.sh", saved_arg, NULL);
}

void wireless_stop_wifi(void)
{
    stop_proc(&wifi_proc, 2500);
    g_wifi_pm_state = -1;
    app_set_wifi_state(false, false, "", "", "");
}

bool wireless_wifi_running(void) { return wifi_proc.pid > 0; }
bool wireless_send_wifi(const char *line) { return send_line(&wifi_proc, line); }

void wireless_set_wifi_powersave(bool enable)
{
    bool conn = false;
    app_get_wifi_state(NULL, &conn, NULL, 0, NULL, 0);
    if (!conn || wifi_proc.fd < 0)
        return;
    int target = enable ? 2 : 0;
    if (g_wifi_pm_state == target)
        return;
    const char *cmd = enable ? "pm\t2\n" : "pm\t0\n";
    if (send_line(&wifi_proc, cmd))
        g_wifi_pm_state = target;
}

int wireless_get_poll_fds(int *fds, int max_fds)
{
    int n = 0;
    if (!fds || max_fds <= 0)
        return 0;
    if (wifi_proc.fd >= 0 && n < max_fds)
        fds[n++] = wifi_proc.fd;
    if (bt_proc.fd >= 0 && n < max_fds)
        fds[n++] = bt_proc.fd;
    return n;
}

int wireless_start_bt(void)
{
    char bt_last_arg[PATH_MAX];
    snprintf(bt_last_arg, sizeof(bt_last_arg), "%s/bt_last.conf", app.data_dir);
    char codec[16];
    backend_get_bt_codec(codec, sizeof(codec));
    app_set_bt_state(true, false, false, "", "");
    return start_proc(&bt_proc, "bt_ctl.sh", bt_last_arg, codec);
}

void wireless_stop_bt(void)
{
    stop_proc(&bt_proc, 3000);
    notify_audio_route_change(false, "");
    app_set_bt_state(false, false, false, "", "");
}

void wireless_stop_bt_async(void)
{
    if (bt_proc.fd >= 0) {
        close(bt_proc.fd);
        bt_proc.fd = -1;
    }
    bt_proc.line_len = 0;
    bt_proc.oversized = false;
    g_bt_check_inflight = false;
    g_bt_check_sent_ms = 0;
    notify_audio_route_change(false, "");
    app_set_bt_state(false, false, false, "", "");
    if (bt_proc.pid > 0 && !bt_proc.stopping) {
        kill(bt_proc.pid, SIGTERM);
        bt_proc.stopping = true;
        bt_proc.stop_at_ms = wl_mono_ms();
    }
}

bool wireless_bt_stopping(void) { return bt_proc.pid > 0 && bt_proc.stopping; }
bool wireless_bt_running(void) { return bt_proc.pid > 0 && !bt_proc.stopping; }
bool wireless_send_bt(const char *line) { return send_line(&bt_proc, line); }

static void send_bt_check_locked_or_main(void)
{
    if (bt_proc.fd < 0 || bt_proc.stopping)
        return;
    uint32_t now = wl_mono_ms();
    if (g_bt_check_inflight && (uint32_t)(now - g_bt_check_sent_ms) < 10000U)
        return;
    if (send_line(&bt_proc, "check\n")) {
        g_bt_check_inflight = true;
        g_bt_check_sent_ms = now;
    }
}

void wireless_check_bt_link(void)
{
    bool ready = false, conn = false;
    app_get_bt_state(NULL, &ready, &conn, NULL, 0, NULL, 0);
    if (ready || conn)
        send_bt_check_locked_or_main();
}

void wireless_request_bt_check(void)
{
    atomic_store(&g_bt_check_pending, true);
}

void wireless_notify_bt_audio_lost(void)
{
    bool en = false, ready = false, conn = false;
    app_get_bt_state(&en, &ready, &conn, NULL, 0, NULL, 0);
    if (conn) {
        app_set_bt_state(en, ready, false, "", "");
        notify_audio_route_change(false, "");
        app_logf("wireless", "BT audio lost -> switched to wired");
    } else {
        notify_audio_route_change(false, "");
    }
    atomic_store(&g_bt_check_pending, true);
}

void wireless_poll(void)
{
    poll_proc(&wifi_proc);
    poll_proc(&bt_proc);
    if (atomic_exchange(&g_bt_check_pending, false))
        send_bt_check_locked_or_main();
}

void wireless_shutdown(void)
{
    wireless_stop_bt();
    wireless_stop_wifi();
}
