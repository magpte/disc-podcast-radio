#include "dsee_config.h"
#include "dsee_kern.h"
#include "dsee_math.h"
#include "dsee_prof.h"
#include "madd4_probe.h"
#include "msa_probe.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/auxv.h>
#endif

#define HWCAP_MIPS_MSA_BIT (1UL << 1)

#ifndef DSEE_BENCH_HOST
#include "disc_hw.h"
#include "evdev.h"
#include "fbdev.h"
#include "fbdev_msa.h"
#include "lvgl/lvgl.h"

#include <glob.h>
#include <libgen.h>
#include <limits.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#endif

#define DSEE_EXPECTED_MEM_SIZE 144768
#define DSEE_HEQ_RING 1589
#define DSEE_HEQ_HIST 42
#define DSEE_HOP_FRAMES 128
#define BENCH_CHUNK_HOPS 4
#define BATTERY_DIR "/sys/class/power_supply/cw221X-bat"

typedef struct {
    const char *label;
    int in_fs;
    int out_fs;
    const char *codec;
    int kbps;
    double secs_full;
    double secs_quick;
    bool gate_f76;
} bench_case_t;

typedef struct {
    char label[48];
    int mode;
    int f76;
    int f80;
    int upmode;
    int level;
    int src_rate;
    int dst_rate;
    double audio_s;
    double dsp_s;
    double xrt;
    double cpu_pct;
    uint64_t checksum;
    bool ok;
} bench_result_t;

typedef struct {
    const char *label;
    int in_fs;
    int out_fs;
    const char *codec;
    int kbps;
} delay_case_t;

typedef struct {
    char label[40];
    int src_rate;
    int dst_rate;
    int f76;
    int f80;
    int peak_frame;
    double peak_ms;
    int tail_last_frame;
    int tail_flush_hops;
    bool ok;
} delay_result_t;

typedef struct {
    int bat_cap;
    int bat_mv;
    int bat_ma;
    int bat_temp_decic;
} bat_snap_t;

typedef struct {
    char label[40];
    double audio_s;
    double wall_ms;
    double acct_ms;
    uint64_t hops;
    uint64_t ns[DSEE_PROF_COUNT];
    bool ok;
} stage_prof_result_t;

typedef struct {
    char cpu_model[64];
    char cpu_ases[128];
    bool cpu_has_msa_str;
    unsigned long hwcap;
    bool hwcap_msa_bit;
    int cpu_cores;
    double bogomips;
    unsigned long rss_kb;
    int mem_size;
    int mem_size_ok;
    int s32_f76_max_lsb;
    int s32_2x_max_lsb;
    int s32_heq_max_lsb;
    uint64_t timer_overhead_ns;
    bat_snap_t bat_before;
    bat_snap_t bat_after;
    bench_result_t benches[5];
    int bench_count;
    stage_prof_result_t profiles[4];
    int profile_count;
    msa_probe_result_t msa;
    fbdev_probe_result_t fbdev;
    madd4_probe_result_t madd4;
    delay_result_t delays[6];
    int delay_count;
    bool gate_pass;
    char report[16384];
} bench_suite_t;

typedef struct {
    uint8_t *mem;
    int mem_size;
    DseeSource source;
    DseeCfg cfg;
    int delay[7];
    double gain;
    float ring0[DSEE_HEQ_RING * 2];
    float ring1[DSEE_HEQ_RING * 2];
    float hist0[DSEE_HEQ_HIST];
    float hist1[DSEE_HEQ_HIST];
    int lag;
    int hidx;
    int n_in;
    int n_out;
    int level;
} dsee_sess_t;

/* Fixed-point 64-entry sine LUT (Q15) for cross-platform bit-identical test audio. */
static const int16_t k_sin64[64] = {
       0,   3212,   6393,   9512,  12539,  15446,  18204,  20787,
   23170,  25329,  27245,  28898,  30273,  31356,  32137,  32609,
   32767,  32609,  32137,  31356,  30273,  28898,  27245,  25329,
   23170,  20787,  18204,  15446,  12539,   9512,   6393,   3212,
       0,  -3212,  -6393,  -9512, -12539, -15446, -18204, -20787,
  -23170, -25329, -27245, -28898, -30273, -31356, -32137, -32609,
  -32767, -32609, -32137, -31356, -30273, -28898, -27245, -25329,
  -23170, -20787, -18204, -15446, -12539,  -9512,  -6393,  -3212,
};

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint64_t fnv1a_update(uint64_t h, const int32_t *data, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        uint32_t v = (uint32_t)data[i];
        h ^= (uint64_t)(v & 0xffu);
        h *= 1099511628211ULL;
        h ^= (uint64_t)((v >> 8) & 0xffu);
        h *= 1099511628211ULL;
        h ^= (uint64_t)((v >> 16) & 0xffu);
        h *= 1099511628211ULL;
        h ^= (uint64_t)((v >> 24) & 0xffu);
        h *= 1099511628211ULL;
    }
    return h;
}

static unsigned long read_rss_kb(void)
{
    FILE *fp = fopen("/proc/self/statm", "r");
    if (!fp)
        return 0;
    unsigned long sz = 0, rss = 0;
    if (fscanf(fp, "%lu %lu", &sz, &rss) != 2)
        rss = 0;
    fclose(fp);
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0)
        ps = 4096;
    return (rss * (unsigned long)ps) / 1024UL;
}

static bool token_present(const char *haystack, const char *tok)
{
    if (!haystack || !tok || !tok[0])
        return false;
    size_t tlen = strlen(tok);
    const char *p = haystack;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            ++p;
        if (!*p)
            break;
        const char *end = p;
        while (*end && *end != ' ' && *end != '\t')
            ++end;
        if ((size_t)(end - p) == tlen && strncasecmp(p, tok, tlen) == 0)
            return true;
        p = end;
    }
    return false;
}

static void read_cpuinfo(char *model, size_t msz, char *ases, size_t asz,
                         bool *has_msa_str, unsigned long *hwcap_out,
                         bool *hwcap_msa_out, int *cores, double *bogo)
{
    snprintf(model, msz, "unknown");
    if (ases && asz > 0)
        ases[0] = '\0';
    if (has_msa_str)
        *has_msa_str = false;
    *cores = 1;
    *bogo = 0.0;
    long on = sysconf(_SC_NPROCESSORS_ONLN);
    if (on > 0)
        *cores = (int)on;

    unsigned long hwcap = 0;
#if defined(__linux__)
    hwcap = getauxval(AT_HWCAP);
#endif
    if (hwcap_out)
        *hwcap_out = hwcap;
    if (hwcap_msa_out) {
#if defined(__mips__)
        *hwcap_msa_out = (hwcap & HWCAP_MIPS_MSA_BIT) != 0;
#else
        *hwcap_msa_out = false;
#endif
    }

    FILE *fp = fopen("/proc/cpuinfo", "r");
    if (!fp)
        return;
    char line[256];
    int parsed_cores = 0;
    bool got_model = false;
    bool got_ases = false;
    while (fgets(line, sizeof(line), fp)) {
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = '\0';
        char *val = colon + 1;
        while (*val == ' ' || *val == '\t')
            val++;
        size_t vl = strlen(val);
        while (vl > 0 && (val[vl - 1] == '\n' || val[vl - 1] == '\r' ||
                          val[vl - 1] == ' ' || val[vl - 1] == '\t'))
            val[--vl] = '\0';
        if (strstr(line, "processor") == line) {
            parsed_cores++;
        } else if (!got_model &&
                   (strstr(line, "cpu model") == line ||
                    strstr(line, "model name") == line ||
                    strstr(line, "system type") == line)) {
            snprintf(model, msz, "%s", val);
            got_model = true;
        } else if (!got_ases && strstr(line, "ASEs implemented") == line) {
            if (ases && asz > 0)
                snprintf(ases, asz, "%s", val);
            if (has_msa_str)
                *has_msa_str = token_present(val, "msa");
            got_ases = true;
        } else if (*bogo <= 0.0 &&
                   (strstr(line, "BogoMIPS") == line ||
                    strstr(line, "bogomips") == line)) {
            *bogo = atof(val);
        }
    }
    fclose(fp);
    if (parsed_cores > 0)
        *cores = parsed_cores;
}

static void read_battery(bat_snap_t *b)
{
    memset(b, 0, sizeof(*b));
    b->bat_cap = -1;
    b->bat_temp_decic = -999;

    FILE *fp = fopen(BATTERY_DIR "/capacity", "r");
    if (fp) {
        if (fscanf(fp, "%d", &b->bat_cap) != 1)
            b->bat_cap = -1;
        fclose(fp);
    }
#ifndef DSEE_BENCH_HOST
    int uv = 0, raw_ma = 0, temp = 0;
    if (disc_hw_battery_voltage_uv(&uv) == 0)
        b->bat_mv = uv / 1000;
    if (disc_hw_battery_current_raw(&raw_ma) == 0)
        b->bat_ma = raw_ma / 1000;
    if (disc_hw_battery_temperature_decic(&temp) == 0)
        b->bat_temp_decic = temp;
#endif
}

static void sess_close(dsee_sess_t *s)
{
    if (!s)
        return;
    free(s->mem);
    memset(s, 0, sizeof(*s));
}

static int sess_open(dsee_sess_t *s, int in_fs, int out_fs, const char *codec,
                     int kbps, int input_bits, int level_override)
{
    memset(s, 0, sizeof(*s));
    dsee_set_heq_enabled(1);
    dsee_set_f80_override(0);
    dsee_set_level_override(level_override);

    DseeMediaFacts f;
    memset(&f, 0, sizeof(f));
    f.rate = in_fs;
    f.channels = 2;
    f.bits = input_bits;
    f.bit_rate = kbps * 1000;
    f.path_has_cbr = 1;
    snprintf(f.codec_name, sizeof(f.codec_name), "%s", codec);

    int rc = dsee_fill_source(&f, out_fs, 24, 1, &s->source);
    if (rc != 0) {
        dsee_set_level_override(0);
        return -10 - rc;
    }
    s->mem_size = dsee_mem_size();
    s->mem = calloc(1, (size_t)s->mem_size);
    if (!s->mem) {
        dsee_set_level_override(0);
        return -2;
    }
    rc = dsee_open_source(s->mem, s->mem_size, &s->source, &s->cfg);
    dsee_set_level_override(0);
    if (rc != 0) {
        sess_close(s);
        return -30 - rc;
    }
    if (dsee_heq_delays(s->cfg.src, s->delay) != 0) {
        sess_close(s);
        return -4;
    }
    int heq_bits = (input_bits == 8 || input_bits == 16 || input_bits == 20 ||
                    input_bits == 24 || input_bits == 32) ? input_bits : 16;
    float gf = 0.f;
    if (dsee_heq_gain(heq_bits, &gf) != 0) {
        sess_close(s);
        return -5;
    }
    s->gain = (double)gf;
    s->n_in = s->cfg.rs_in * 2;
    s->n_out = s->cfg.rs_out * 2;
    uint32_t lv = 0;
    memcpy(&lv, s->mem + 64, 4);
    s->level = (int)lv;
    return 0;
}

typedef struct {
    uint32_t rng;
    int32_t lp0;
    int32_t lp1;
    uint32_t phase;
    uint32_t phase_step;
} sig_gen_t;

static void sig_gen_init(sig_gen_t *g, int rate)
{
    g->rng = 123456789u;
    g->lp0 = 0;
    g->lp1 = 0;
    g->phase = 0;
    /* ~440 Hz in 32-bit phase accumulator */
    uint64_t step = (440ULL << 32) / (uint64_t)(rate > 0 ? rate : 44100);
    g->phase_step = (uint32_t)step;
}

/* Pure integer generator: bit-identical PCM input on x86_64 and MIPS32r2. */
static void sig_gen_fill(sig_gen_t *g, int32_t *pcm, int frames)
{
    for (int i = 0; i < frames; ++i) {
        g->rng = g->rng * 1103515245u + 12345u;
        int32_t n0 = (int32_t)((g->rng >> 1) & 0x3fffffffu) - 0x20000000;
        g->rng = g->rng * 1103515245u + 12345u;
        int32_t n1 = (int32_t)((g->rng >> 1) & 0x3fffffffu) - 0x20000000;

        /* 1-pole integer low-pass for speech/music-like spectral tilt */
        g->lp0 += (n0 - g->lp0) >> 3;
        g->lp1 += (n1 - g->lp1) >> 3;

        int32_t sv = (int32_t)k_sin64[g->phase >> 26] * 2048; /* ~ -12 dBFS tone */
        g->phase += g->phase_step;

        int64_t l = (int64_t)(g->lp0 >> 2) + (int64_t)sv;
        int64_t r = (int64_t)(g->lp1 >> 2) + (int64_t)sv;
        if (l > 2147483520LL) l = 2147483520LL;
        if (l < -2147483647LL) l = -2147483647LL;
        if (r > 2147483520LL) r = 2147483520LL;
        if (r < -2147483647LL) r = -2147483647LL;
        pcm[2 * i] = (int32_t)l;
        pcm[2 * i + 1] = (int32_t)r;
    }
}

static int32_t ref_f32_to_q31(float v)
{
    float hi;
    uint32_t hib = 0x3f7fffffu;
    memcpy(&hi, &hib, 4);
    if (v >= hi)
        return 2147483520;
    if (v <= -1.f)
        return -2147483647 - 1;
    return (int32_t)((double)v * 2147483648.0);
}

static int check_s32_vs_f32(int in_fs, int out_fs, const char *codec, int kbps)
{
    dsee_sess_t a, b;
    if (sess_open(&a, in_fs, out_fs, codec, kbps, 16, 0) != 0)
        return -1;
    if (sess_open(&b, in_fs, out_fs, codec, kbps, 16, 0) != 0) {
        sess_close(&a);
        return -1;
    }

    int hops = 32;
    int32_t *in_pcm = malloc((size_t)hops * (size_t)a.n_in * sizeof(int32_t));
    float *out_f = malloc((size_t)hops * (size_t)a.n_out * sizeof(float));
    int32_t *out_s = malloc((size_t)hops * (size_t)b.n_out * sizeof(int32_t));
    int max_diff = -1;
    if (in_pcm && out_f && out_s) {
        sig_gen_t g;
        sig_gen_init(&g, a.cfg.src);
        sig_gen_fill(&g, in_pcm, hops * a.cfg.rs_in);

        int rc1 = dsee_process_i32(a.mem, a.ring0, a.ring1, a.hist0, a.hist1,
                                   &a.lag, &a.hidx, a.delay, a.gain, in_pcm,
                                   hops, a.n_in, a.n_out, a.cfg.rs_in, a.cfg.rs_out, out_f);
        int rc2 = dsee_process_i32_s32(b.mem, b.ring0, b.ring1, b.hist0, b.hist1,
                                       &b.lag, &b.hidx, b.delay, b.gain, in_pcm,
                                       hops, b.n_in, b.n_out, b.cfg.rs_in, b.cfg.rs_out, out_s);
        if (rc1 == 0 && rc2 == 0) {
            max_diff = 0;
            size_t total = (size_t)hops * (size_t)a.n_out;
            for (size_t i = 0; i < total; ++i) {
                int32_t qa = ref_f32_to_q31(out_f[i]);
                int64_t d = (int64_t)qa - (int64_t)out_s[i];
                if (d < 0)
                    d = -d;
                if (d > max_diff)
                    max_diff = (int)d;
            }
        }
    }
    free(in_pcm);
    free(out_f);
    free(out_s);
    sess_close(&a);
    sess_close(&b);
    return max_diff;
}

static void run_impulse_probe(const delay_case_t *dc, delay_result_t *res)
{
    memset(res, 0, sizeof(*res));
    snprintf(res->label, sizeof(res->label), "%s", dc->label);

    dsee_sess_t s;
    if (sess_open(&s, dc->in_fs, dc->out_fs, dc->codec, dc->kbps, 16, 0) != 0)
        return;

    int total_hops = 17;
    int in_frames = total_hops * s.cfg.rs_in;
    int out_frames = total_hops * s.cfg.rs_out;
    int32_t *in_pcm = calloc((size_t)in_frames * 2U, sizeof(int32_t));
    int32_t *out_pcm = calloc((size_t)out_frames * 2U, sizeof(int32_t));
    if (!in_pcm || !out_pcm) {
        free(in_pcm);
        free(out_pcm);
        sess_close(&s);
        return;
    }

    /* -6 dBFS unit impulse at frame 0 (L & R). */
    const int32_t amp = 1073741823;
    in_pcm[0] = amp;
    in_pcm[1] = amp;

    int rc = dsee_process_i32_s32(s.mem, s.ring0, s.ring1, s.hist0, s.hist1,
                                  &s.lag, &s.hidx, s.delay, s.gain, in_pcm,
                                  total_hops, s.n_in, s.n_out,
                                  s.cfg.rs_in, s.cfg.rs_out, out_pcm);
    if (rc == 0) {
        int peak_idx = 0;
        int64_t peak_abs = 0;
        for (int i = 0; i < out_frames; ++i) {
            int64_t v = (int64_t)out_pcm[2 * i];
            if (v < 0)
                v = -v;
            if (v > peak_abs) {
                peak_abs = v;
                peak_idx = i;
            }
        }
        /* -90 dB threshold relative to measured peak */
        double thr = (double)peak_abs * 3.162277660168379e-5;
        int last_idx = peak_idx;
        for (int i = 0; i < out_frames; ++i) {
            int64_t v = (int64_t)out_pcm[2 * i];
            if (v < 0)
                v = -v;
            if ((double)v >= thr)
                last_idx = i;
        }
        res->src_rate = s.cfg.src;
        res->dst_rate = s.cfg.dst;
        res->f76 = s.cfg.f76;
        res->f80 = s.cfg.f80;
        res->peak_frame = peak_idx;
        res->peak_ms = (double)peak_idx * 1000.0 / (double)s.cfg.dst;
        res->tail_last_frame = last_idx;
        /* Hops of trailing zeros needed after the hop containing frame 0 */
        res->tail_flush_hops = (last_idx / s.cfg.rs_out);
        if (res->tail_flush_hops < 1)
            res->tail_flush_hops = 1;
        res->ok = true;
    }

    free(in_pcm);
    free(out_pcm);
    sess_close(&s);
}

static void run_one_bench(const bench_case_t *bc, bool quick, bench_result_t *res)
{
    memset(res, 0, sizeof(*res));
    snprintf(res->label, sizeof(res->label), "%s", bc->label);

    dsee_sess_t s;
    if (sess_open(&s, bc->in_fs, bc->out_fs, bc->codec, bc->kbps, 16, 0) != 0)
        return;

    double secs = quick ? bc->secs_quick : bc->secs_full;
    int hops_total = (int)(secs * (double)s.cfg.src / (double)s.cfg.rs_in);
    int chunk = BENCH_CHUNK_HOPS;

    int32_t *in_pcm = malloc((size_t)chunk * (size_t)s.n_in * sizeof(int32_t));
    int32_t *out_pcm = malloc((size_t)chunk * (size_t)s.n_out * sizeof(int32_t));
    if (!in_pcm || !out_pcm) {
        free(in_pcm);
        free(out_pcm);
        sess_close(&s);
        return;
    }

    sig_gen_t g;
    sig_gen_init(&g, s.cfg.src);
    uint64_t hash = 14695981039346656037ULL;
    double t_dsp = 0.0;
    int done = 0;

    while (done + chunk <= hops_total) {
        sig_gen_fill(&g, in_pcm, chunk * s.cfg.rs_in);
        double t0 = now_sec();
        int rc = dsee_process_i32_s32(s.mem, s.ring0, s.ring1, s.hist0, s.hist1,
                                      &s.lag, &s.hidx, s.delay, s.gain, in_pcm,
                                      chunk, s.n_in, s.n_out,
                                      s.cfg.rs_in, s.cfg.rs_out, out_pcm);
        t_dsp += now_sec() - t0;
        if (rc != 0) {
            free(in_pcm);
            free(out_pcm);
            sess_close(&s);
            return;
        }
        hash = fnv1a_update(hash, out_pcm, (size_t)chunk * (size_t)s.n_out);
        done += chunk;
    }

    double audio_s = (double)done * (double)s.cfg.rs_in / (double)s.cfg.src;
    res->mode = s.source.mode;
    res->f76 = s.cfg.f76;
    res->f80 = s.cfg.f80;
    res->upmode = s.cfg.upmode;
    res->level = s.level;
    res->src_rate = s.cfg.src;
    res->dst_rate = s.cfg.dst;
    res->audio_s = audio_s;
    res->dsp_s = t_dsp;
    res->xrt = t_dsp > 0.0 ? (audio_s / t_dsp) : 0.0;
    res->cpu_pct = audio_s > 0.0 ? (100.0 * t_dsp / audio_s) : 0.0;
    res->checksum = hash;
    res->ok = true;

    free(in_pcm);
    free(out_pcm);
    sess_close(&s);
}

typedef void (*suite_progress_fn)(const char *msg, int pct, void *ud);
typedef void (*fbdev_probe_hook_fn)(bool quick, fbdev_probe_result_t *out, void *ud);

static void rep_append(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
{
    if (*pos + 1 >= cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    size_t rem = cap - *pos - 1;
    *pos += ((size_t)n < rem) ? (size_t)n : rem;
}

static const char *const k_prof_names[DSEE_PROF_COUNT] = {
    "heq",
    "cvt",
    "f76_biquad",
    "f76_energy",
    "f76_env",
    "f76_gain",
    "f76_synth",
    "f76_misc",
    "f80_up_low",
    "f80_up_high",
    "f80_bq_fir",
    "f80_gain_math",
    "f80_gain_conv",
    "f80_input_dec",
    "f80_misc",
};

static uint64_t measure_timer_overhead_ns(void)
{
#ifdef DSEE_PROFILE_STAGES
    volatile uint64_t sink = 0;
    const int n = 20000;
    uint64_t t0 = dsee_prof_now_ns();
    for (int i = 0; i < n; ++i)
        sink += dsee_prof_now_ns();
    uint64_t dt = dsee_prof_now_ns() - t0;
    (void)sink;
    return dt / (uint64_t)n;
#else
    return 0ULL;
#endif
}

static void run_one_stage_profile(const bench_case_t *bc, bool quick, stage_prof_result_t *res)
{
    memset(res, 0, sizeof(*res));
    snprintf(res->label, sizeof(res->label), "%s", bc->label);

    dsee_sess_t s;
    if (sess_open(&s, bc->in_fs, bc->out_fs, bc->codec, bc->kbps, 16, 0) != 0)
        return;

    double secs = quick ? 2.0 : 20.0;
    int hops_total = (int)(secs * (double)s.cfg.src / (double)s.cfg.rs_in);
    int chunk = BENCH_CHUNK_HOPS;

    int32_t *in_pcm = malloc((size_t)chunk * (size_t)s.n_in * sizeof(int32_t));
    int32_t *out_pcm = malloc((size_t)chunk * (size_t)s.n_out * sizeof(int32_t));
    if (!in_pcm || !out_pcm) {
        free(in_pcm);
        free(out_pcm);
        sess_close(&s);
        return;
    }

    sig_gen_t g;
    sig_gen_init(&g, s.cfg.src);
    double wall_s = 0.0;
    int done = 0;

#ifdef DSEE_PROFILE_STAGES
    dsee_prof_reset(1);
#endif
    while (done + chunk <= hops_total) {
        sig_gen_fill(&g, in_pcm, chunk * s.cfg.rs_in);
        double t0 = now_sec();
        int rc = dsee_process_i32_s32(s.mem, s.ring0, s.ring1, s.hist0, s.hist1,
                                      &s.lag, &s.hidx, s.delay, s.gain, in_pcm,
                                      chunk, s.n_in, s.n_out,
                                      s.cfg.rs_in, s.cfg.rs_out, out_pcm);
        wall_s += now_sec() - t0;
        if (rc != 0) {
#ifdef DSEE_PROFILE_STAGES
            dsee_prof_reset(0);
#endif
            free(in_pcm);
            free(out_pcm);
            sess_close(&s);
            return;
        }
        done += chunk;
    }

    uint64_t acct_ns = 0;
#ifdef DSEE_PROFILE_STAGES
    res->hops = g_dsee_prof.hops;
    for (int i = 0; i < DSEE_PROF_COUNT; ++i) {
        res->ns[i] = g_dsee_prof.ns[i];
        acct_ns += g_dsee_prof.ns[i];
    }
    dsee_prof_reset(0);
#endif

    res->audio_s = (double)done * (double)s.cfg.rs_in / (double)s.cfg.src;
    res->wall_ms = wall_s * 1000.0;
    res->acct_ms = (double)acct_ns * 1e-6;
    res->ok = true;

    free(in_pcm);
    free(out_pcm);
    sess_close(&s);
}

static __attribute__((noinline)) void nomadd4_probe_kernel(const float *in_l, const float *in_r,
                                                           const float *coefs, const float *sig,
                                                           int n, int iters,
                                                           float *out_buf, float out4[4])
{
    const double ec0 = (double)(-1.73472576f);
    const double ec1 = (double)(0.76600660f);
    const double ec2 = (double)(-1.73472576f);
    const double ec3 = (double)(0.76600660f);

    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    float wl1 = 0.0f, wl2 = 0.0f, wr1 = 0.0f, wr2 = 0.0f;

    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            float s = sig[k];
            const float *c = coefs + k * 4;
            a0 = dsee_fmaf(c[0], s, a0);
            a1 = dsee_fmaf(c[1], s, a1);
            a2 = dsee_fmaf(c[2], s, a2);
            a3 = dsee_fmaf(c[3], s, a3);
        }
        a0 *= 0.5f;
        a1 *= 0.5f;
        a2 *= 0.5f;
        a3 *= 0.5f;

        for (int i = 0; i < n; ++i) {
            float wfl = (float)((double)in_l[i] - ec2 * (double)wl1 - ec3 * (double)wl2);
            out_buf[i] = (float)(ec0 * (double)wl1 + (double)wfl + ec1 * (double)wl2);
            wl2 = wl1;
            wl1 = wfl;

            float wfr = (float)((double)in_r[i] - ec2 * (double)wr1 - ec3 * (double)wr2);
            out_buf[n + i] = (float)(ec0 * (double)wr1 + (double)wfr + ec1 * (double)wr2);
            wr2 = wr1;
            wr1 = wfr;
        }
    }

    out4[0] = a0;
    out4[1] = a1;
    out4[2] = a2;
    out4[3] = a3;
}

static int bench_float_ulp_diff(float a, float b)
{
    if (isnan(a) && isnan(b))
        return 0;
    if (isnan(a) || isnan(b))
        return 0x7fffffff;
    if (a == 0.0f && b == 0.0f)
        return 0;
    int32_t ia, ib;
    memcpy(&ia, &a, 4);
    memcpy(&ib, &b, 4);
    if (ia < 0)
        ia = (int32_t)(0x80000000u - (uint32_t)ia);
    if (ib < 0)
        ib = (int32_t)(0x80000000u - (uint32_t)ib);
    int64_t d = (int64_t)ia - (int64_t)ib;
    if (d < 0)
        d = -d;
    return (d > 0x7fffffffLL) ? 0x7fffffff : (int)d;
}

static volatile float g_madd4_sink;

__attribute__((noinline)) void msa_scalar_mac4_ref(const float *coefs, const float *sig,
                                                   int iters, float out[4])
{
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            float s = sig[k];
            const float *c = coefs + k * 4;
            a0 = dsee_fmaf(c[0], s, a0);
            a1 = dsee_fmaf(c[1], s, a1);
            a2 = dsee_fmaf(c[2], s, a2);
            a3 = dsee_fmaf(c[3], s, a3);
        }
        a0 *= 0.5f;
        a1 *= 0.5f;
        a2 *= 0.5f;
        a3 *= 0.5f;
    }
    out[0] = a0;
    out[1] = a1;
    out[2] = a2;
    out[3] = a3;
}

__attribute__((noinline)) void msa_scalar_f32_mac4_ref(const float *coefs, const float *sig,
                                                       int iters, float out[4])
{
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            float s = sig[k];
            const float *c = coefs + k * 4;
            float p0 = c[0] * s, p1 = c[1] * s, p2 = c[2] * s, p3 = c[3] * s;
            a0 = a0 + p0;
            a1 = a1 + p1;
            a2 = a2 + p2;
            a3 = a3 + p3;
        }
        a0 *= 0.5f;
        a1 *= 0.5f;
        a2 *= 0.5f;
        a3 *= 0.5f;
    }
    out[0] = a0;
    out[1] = a1;
    out[2] = a2;
    out[3] = a3;
}

__attribute__((noinline)) void msa_scalar_mac8_ref(const float *coefs8, const float *sig,
                                                   int iters, float out[8])
{
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    float a4 = 0.0f, a5 = 0.0f, a6 = 0.0f, a7 = 0.0f;
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            float s = sig[k];
            const float *c = coefs8 + k * 8;
            a0 = dsee_fmaf(c[0], s, a0);
            a1 = dsee_fmaf(c[1], s, a1);
            a2 = dsee_fmaf(c[2], s, a2);
            a3 = dsee_fmaf(c[3], s, a3);
            a4 = dsee_fmaf(c[4], s, a4);
            a5 = dsee_fmaf(c[5], s, a5);
            a6 = dsee_fmaf(c[6], s, a6);
            a7 = dsee_fmaf(c[7], s, a7);
        }
        a0 *= 0.5f; a1 *= 0.5f; a2 *= 0.5f; a3 *= 0.5f;
        a4 *= 0.5f; a5 *= 0.5f; a6 *= 0.5f; a7 *= 0.5f;
    }
    out[0] = a0; out[1] = a1; out[2] = a2; out[3] = a3;
    out[4] = a4; out[5] = a5; out[6] = a6; out[7] = a7;
}

__attribute__((noinline)) void msa_scalar_mac8_pre_ref(const double *coefs8_d, const double *sig_d,
                                                       int iters, float out[8])
{
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    float a4 = 0.0f, a5 = 0.0f, a6 = 0.0f, a7 = 0.0f;
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            double s = sig_d[k];
            const double *c = coefs8_d + k * 8;
            a0 = (float)(c[0] * s + (double)a0);
            a1 = (float)(c[1] * s + (double)a1);
            a2 = (float)(c[2] * s + (double)a2);
            a3 = (float)(c[3] * s + (double)a3);
            a4 = (float)(c[4] * s + (double)a4);
            a5 = (float)(c[5] * s + (double)a5);
            a6 = (float)(c[6] * s + (double)a6);
            a7 = (float)(c[7] * s + (double)a7);
        }
        a0 *= 0.5f; a1 *= 0.5f; a2 *= 0.5f; a3 *= 0.5f;
        a4 *= 0.5f; a5 *= 0.5f; a6 *= 0.5f; a7 *= 0.5f;
    }
    out[0] = a0; out[1] = a1; out[2] = a2; out[3] = a3;
    out[4] = a4; out[5] = a5; out[6] = a6; out[7] = a7;
}

__attribute__((noinline)) void msa_scalar_f32_mac8_ref(const float *coefs8, const float *sig,
                                                       int iters, float out[8])
{
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    float a4 = 0.0f, a5 = 0.0f, a6 = 0.0f, a7 = 0.0f;
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            float s = sig[k];
            const float *c = coefs8 + k * 8;
            float p0 = c[0] * s, p1 = c[1] * s, p2 = c[2] * s, p3 = c[3] * s;
            float p4 = c[4] * s, p5 = c[5] * s, p6 = c[6] * s, p7 = c[7] * s;
            a0 = a0 + p0; a1 = a1 + p1; a2 = a2 + p2; a3 = a3 + p3;
            a4 = a4 + p4; a5 = a5 + p5; a6 = a6 + p6; a7 = a7 + p7;
        }
        a0 *= 0.5f; a1 *= 0.5f; a2 *= 0.5f; a3 *= 0.5f;
        a4 *= 0.5f; a5 *= 0.5f; a6 *= 0.5f; a7 *= 0.5f;
    }
    out[0] = a0; out[1] = a1; out[2] = a2; out[3] = a3;
    out[4] = a4; out[5] = a5; out[6] = a6; out[7] = a7;
}

__attribute__((noinline)) void msa_scalar_biquad_df1_ref(float *buf, int n,
                                                         double ec0, double ec1,
                                                         double ec2, double ec3,
                                                         float *w1, float *w2)
{
    float x1 = *w1;
    float x2 = *w2;
    for (int i = 0; i < n; ++i) {
        float wf = (float)((double)buf[i] - ec2 * (double)x1 - ec3 * (double)x2);
        if ((double)wf > -1.0e-40 && (double)wf < 1.0e-40)
            wf = 0.0f;
        buf[i] = (float)(ec0 * (double)x1 + (double)wf + ec1 * (double)x2);
        x2 = x1;
        x1 = wf;
    }
    *w1 = x1;
    *w2 = x2;
}

__attribute__((noinline)) void msa_scalar_rot180_ref(unsigned int *dst, const unsigned int *src)
{
    const size_t pixels = 360U * 360U;
    for (size_t i = 0; i < pixels; ++i)
        dst[pixels - 1U - i] = src[i];
}

static void run_madd4_probe(bool quick, madd4_probe_result_t *out)
{
    memset(out, 0, sizeof(*out));
#ifdef __mips__
    out->compiled_mips = true;
#else
    out->compiled_mips = false;
#endif
    const int n = 128;
    const int iters = quick ? 5000 : 50000;
    out->iters = iters;

    float in_l[128], in_r[128], coefs[80], sig[20];
    float out_ref[256], out_m4[256], a_ref[4], a_m4[4];
    uint32_t rng = 0x11223344u;
    for (int i = 0; i < n; ++i) {
        rng = rng * 1664525u + 1013904223u;
        in_l[i] = ((float)(int32_t)rng) * (0.5f / 2147483648.0f);
        rng = rng * 1664525u + 1013904223u;
        in_r[i] = ((float)(int32_t)rng) * (0.5f / 2147483648.0f);
    }
    for (int i = 0; i < 80; ++i) {
        rng = rng * 1664525u + 1013904223u;
        coefs[i] = ((float)(int32_t)rng) * (0.25f / 2147483648.0f);
    }
    for (int i = 0; i < 20; ++i) {
        rng = rng * 1664525u + 1013904223u;
        sig[i] = ((float)(int32_t)rng) * (0.75f / 2147483648.0f);
    }

    double t0 = now_sec();
    nomadd4_probe_kernel(in_l, in_r, coefs, sig, n, iters, out_ref, a_ref);
    out->nomadd4_ms = (now_sec() - t0) * 1000.0;
    g_madd4_sink = out_ref[0] + a_ref[0];

    t0 = now_sec();
    madd4_probe_kernel(in_l, in_r, coefs, sig, n, iters, out_m4, a_m4);
    out->madd4_ms = (now_sec() - t0) * 1000.0;
    g_madd4_sink += out_m4[0] + a_m4[0];

    int max_ulp = 0;
    for (int i = 0; i < 2 * n; ++i) {
        int u = bench_float_ulp_diff(out_ref[i], out_m4[i]);
        if (u > max_ulp)
            max_ulp = u;
    }
    for (int i = 0; i < 4; ++i) {
        int u = bench_float_ulp_diff(a_ref[i], a_m4[i]);
        if (u > max_ulp)
            max_ulp = u;
    }
    out->max_ulp = max_ulp;
    out->ok = (max_ulp == 0);
}

static void format_suite_report(bench_suite_t *su, bool quick)
{
    size_t pos = 0;
    const size_t cap = sizeof(su->report);
    su->report[0] = '\0';

    rep_append(su->report, cap, &pos,
               "=== DSEE HX Stage 2A + 3 Bench (%s) ===\n"
               "CPU : %s (%d cores, BogoMIPS %.2f)\n"
               "ISA : ASEs=[%s] (cpuinfo_msa=%d)  AT_HWCAP=0x%lx (hwcap_msa_bit=%d)\n"
               "MEM : dsee_mem_size=%d (%s) | RSS=%lu KiB\n"
               "CHK : s32_vs_f32 max_lsb: f76=%d  2x=%d  heq_q31_vs_f32=%d\n",
               quick ? "quick 4s" : "full 60s/30s",
               su->cpu_model, su->cpu_cores, su->bogomips,
               su->cpu_ases[0] ? su->cpu_ases : "none",
               su->cpu_has_msa_str ? 1 : 0,
               su->hwcap, su->hwcap_msa_bit ? 1 : 0,
               su->mem_size, su->mem_size_ok ? "OK" : "MISMATCH", su->rss_kb,
               su->s32_f76_max_lsb, su->s32_2x_max_lsb, su->s32_heq_max_lsb);

    if (su->bat_before.bat_cap >= 0 || su->bat_before.bat_mv > 0 ||
        su->bat_before.bat_temp_decic > -500) {
        rep_append(su->report, cap, &pos,
                   "BAT0: %d%% %dmV %dmA %.1fC -> BAT1: %d%% %dmV %dmA %.1fC\n",
                   su->bat_before.bat_cap, su->bat_before.bat_mv, su->bat_before.bat_ma,
                   su->bat_before.bat_temp_decic > -500 ? su->bat_before.bat_temp_decic * 0.1 : 0.0,
                   su->bat_after.bat_cap, su->bat_after.bat_mv, su->bat_after.bat_ma,
                   su->bat_after.bat_temp_decic > -500 ? su->bat_after.bat_temp_decic * 0.1 : 0.0);
    }

    rep_append(su->report, cap, &pos, "\n[DSP Speed (0-LSB v2f64)]\n");
    for (int i = 0; i < su->bench_count; ++i) {
        const bench_result_t *r = &su->benches[i];
        if (!r->ok) {
            rep_append(su->report, cap, &pos, "  %s: FAILED\n", r->label);
        } else {
            rep_append(su->report, cap, &pos,
                       "  %-22s lv=%2d %.2fs->%.3fs  %5.1fxRT  CPU=%5.1f%%  chk=%016llx\n",
                       r->label, r->level, r->audio_s, r->dsp_s, r->xrt, r->cpu_pct,
                       (unsigned long long)r->checksum);
        }
    }

    rep_append(su->report, cap, &pos,
               "\n[Stage Profile (0-LSB)] (timer_overhead=%lluns/call, separate pass)\n",
               (unsigned long long)su->timer_overhead_ns);
    for (int i = 0; i < su->profile_count; ++i) {
        const stage_prof_result_t *pr = &su->profiles[i];
        if (!pr->ok) {
            rep_append(su->report, cap, &pos, "  %s: FAILED\n", pr->label);
            continue;
        }
        double denom = (pr->acct_ms > 0.0) ? pr->acct_ms : 1.0;
        rep_append(su->report, cap, &pos,
                   "  %s (%.2fs, %llu hops, wall=%.1fms acct=%.1fms):\n",
                   pr->label, pr->audio_s, (unsigned long long)pr->hops,
                   pr->wall_ms, pr->acct_ms);
        for (int s = 0; s < DSEE_PROF_COUNT; ++s) {
            if (pr->ns[s] == 0)
                continue;
            double ms = (double)pr->ns[s] * 1e-6;
            rep_append(su->report, cap, &pos, "    %-13s %8.2fms  (%5.1f%%)\n",
                       k_prof_names[s], ms, 100.0 * ms / denom);
        }
    }

    const msa_probe_result_t *m = &su->msa;
    rep_append(su->report, cap, &pos, "\n[MSA 128-bit & FB Probe]\n");
    if (!m->compiled_with_msa) {
        rep_append(su->report, cap, &pos,
                   "  MSA Probe: SKIP (non-MSA build)\n"
                   "  mac4 (%d iters): fma_sc=%.2fms  f32_sc=%.2fms\n"
                   "  mac8 (%d iters): fma_sc=%.2fms  sc_pre=%.2fms (%.2fx)  f32_sc=%.2fms\n"
                   "  scalar_bq=%.2fms (%d hops)\n"
                   "  fb_memcpy=%.2fms  fb_scalar_rot180=%.2fms (%d x 518400B)\n",
                   m->mac_iters, m->scalar_mac4_ms, m->scalar_f32_mac4_ms,
                   m->mac8_iters, m->scalar_mac8_ms, m->scalar_pre_mac8_ms,
                   m->scalar_pre_mac8_ms > 0.0 ? m->scalar_mac8_ms / m->scalar_pre_mac8_ms : 0.0,
                   m->scalar_f32_mac8_ms,
                   m->scalar_bq_ms, m->bq_hops,
                   m->fb_memcpy_ms, m->fb_scalar_rot180_ms, m->fb_iters);
    } else if (m->sigill) {
        rep_append(su->report, cap, &pos, "  MSA Probe: SIGILL (CPU rejected MSA instruction)\n");
    } else {
        bool msa_pass = m->executed && m->int_ok && m->f32_ok && m->f64_ok &&
                        m->bq_ok && m->fb_ok && m->mac8_f64_ok &&
                        m->mac8_f64_ma_ok && m->mac8_f32_ok;
        const char *f32_mode = m->f32_is_fused ? "fused" :
                               m->f32_is_unfused ? "unfused" : "unknown";
        rep_append(su->report, cap, &pos,
                   "  MSA Probe: %s (int=%d f32=%s(uulp=%d,fma_ulp=%d) f64=%d(ulp=%d) mac8_f64=%d(ulp=%d) mac8_ma=%d(ulp=%d) mac8_f32=%d(uulp=%d,fma_ulp=%d) bq=%d(ulp=%d) fb=%d)\n",
                   msa_pass ? "PASS" : "FAIL",
                   m->int_ok ? 1 : 0,
                   f32_mode, m->f32_unfused_max_ulp, m->f32_max_ulp,
                   m->f64_ok ? 1 : 0, m->f64_max_ulp,
                   m->mac8_f64_ok ? 1 : 0, m->mac8_f64_max_ulp,
                   m->mac8_f64_ma_ok ? 1 : 0, m->mac8_f64_ma_max_ulp,
                   m->mac8_f32_ok ? 1 : 0, m->mac8_f32_unfused_ulp, m->mac8_f32_fused_ulp,
                   m->bq_ok ? 1 : 0, m->bq_max_ulp,
                   m->fb_ok ? 1 : 0);
        rep_append(su->report, cap, &pos,
                   "  mac4 (%d iters): fma_sc=%.2fms  f32_sc=%.2fms (%.2fx)  fmadd.w=%.2fms (%.2fx vs fma, %.2fx vs f32)  fmadd.d=%.2fms (%.2fx)\n",
                   m->mac_iters, m->scalar_mac4_ms,
                   m->scalar_f32_mac4_ms,
                   m->scalar_f32_mac4_ms > 0.0 ? m->scalar_mac4_ms / m->scalar_f32_mac4_ms : 0.0,
                   m->msa_f32_mac4_ms,
                   m->msa_f32_mac4_ms > 0.0 ? m->scalar_mac4_ms / m->msa_f32_mac4_ms : 0.0,
                   m->msa_f32_mac4_ms > 0.0 ? m->scalar_f32_mac4_ms / m->msa_f32_mac4_ms : 0.0,
                   m->msa_f64_mac4_ms,
                   m->msa_f64_mac4_ms > 0.0 ? m->scalar_mac4_ms / m->msa_f64_mac4_ms : 0.0);
        rep_append(su->report, cap, &pos,
                   "  mac8 (%d iters): fma_sc=%.2fms  sc_pre=%.2fms (%.2fx)  v2f64_ma(0ulp)=%.2fms (%.2fx vs fma, %.2fx vs pre)  v2f64_fma(0ulp)=%.2fms (%.2fx)  v2f64_end(ma)=%.2fms (%.2fx)  v2f64_end(fma)=%.2fms (%.2fx)  f32_sc=%.2fms  fmadd.w=%.2fms\n",
                   m->mac8_iters, m->scalar_mac8_ms,
                   m->scalar_pre_mac8_ms,
                   m->scalar_pre_mac8_ms > 0.0 ? m->scalar_mac8_ms / m->scalar_pre_mac8_ms : 0.0,
                   m->msa_f64_ma_mac8_ms,
                   m->msa_f64_ma_mac8_ms > 0.0 ? m->scalar_mac8_ms / m->msa_f64_ma_mac8_ms : 0.0,
                   m->msa_f64_ma_mac8_ms > 0.0 ? m->scalar_pre_mac8_ms / m->msa_f64_ma_mac8_ms : 0.0,
                   m->msa_f64_mac8_ms,
                   m->msa_f64_mac8_ms > 0.0 ? m->scalar_mac8_ms / m->msa_f64_mac8_ms : 0.0,
                   m->msa_f64_ma_endrnd_mac8_ms,
                   m->msa_f64_ma_endrnd_mac8_ms > 0.0 ? m->scalar_mac8_ms / m->msa_f64_ma_endrnd_mac8_ms : 0.0,
                   m->msa_f64_endrnd_mac8_ms,
                   m->msa_f64_endrnd_mac8_ms > 0.0 ? m->scalar_mac8_ms / m->msa_f64_endrnd_mac8_ms : 0.0,
                   m->scalar_f32_mac8_ms,
                   m->msa_f32_mac8_ms);
        rep_append(su->report, cap, &pos,
                   "  bq_v2f64(w/cvt, %d hops): scalar=%.2fms  msa=%.2fms (%.2fx)\n",
                   m->bq_hops, m->scalar_bq_ms, m->msa_bq_v2f64_ms,
                   m->msa_bq_v2f64_ms > 0.0 ? m->scalar_bq_ms / m->msa_bq_v2f64_ms : 0.0);
        rep_append(su->report, cap, &pos,
                   "  fb_ram (%d x 518400B): memcpy=%.2fms  msa_copy=%.2fms (%.2fx)  rot180_sc=%.2fms  rot180_msa=%.2fms (%.2fx)\n",
                   m->fb_iters, m->fb_memcpy_ms, m->fb_msa_copy_ms,
                   m->fb_msa_copy_ms > 0.0 ? m->fb_memcpy_ms / m->fb_msa_copy_ms : 0.0,
                   m->fb_scalar_rot180_ms, m->fb_msa_rot180_ms,
                   m->fb_msa_rot180_ms > 0.0 ? m->fb_scalar_rot180_ms / m->fb_msa_rot180_ms : 0.0);
    }

    const fbdev_probe_result_t *fb = &su->fbdev;
    rep_append(su->report, cap, &pos, "\n[Real /dev/fb0 mmap Probe]\n");
    if (!fb->available) {
        rep_append(su->report, cap, &pos, "  FB0 Probe: SKIP (unavailable or not 360x360x32 double-buffered)\n");
    } else if (fb->sigill) {
        rep_append(su->report, cap, &pos, "  FB0 Probe: SIGILL\n");
    } else if (!fb->executed_msa) {
        rep_append(su->report, cap, &pos,
                   "  FB0 Probe: SKIP-MSA (%d x 518400B)\n"
                   "  ram->fb0: memcpy=%.2fms  rot180_sc=%.2fms  fb0->fb0: memcpy=%.2fms\n",
                   fb->iters, fb->ram_memcpy_ms, fb->ram_scalar_rot180_ms, fb->fb2fb_memcpy_ms);
    } else {
        rep_append(su->report, cap, &pos,
                   "  FB0 Probe: %s (%d x 518400B)\n"
                   "  ram->fb0: memcpy=%.2fms  msa_copy=%.2fms (%.2fx)  rot180_sc=%.2fms  rot180_msa=%.2fms (%.2fx)\n"
                   "  fb0->fb0: memcpy=%.2fms  msa_copy=%.2fms (%.2fx)\n",
                   fb->ok ? "PASS" : "FAIL", fb->iters,
                   fb->ram_memcpy_ms, fb->ram_msa_copy_ms,
                   fb->ram_msa_copy_ms > 0.0 ? fb->ram_memcpy_ms / fb->ram_msa_copy_ms : 0.0,
                   fb->ram_scalar_rot180_ms, fb->ram_msa_rot180_ms,
                   fb->ram_msa_rot180_ms > 0.0 ? fb->ram_scalar_rot180_ms / fb->ram_msa_rot180_ms : 0.0,
                   fb->fb2fb_memcpy_ms, fb->fb2fb_msa_copy_ms,
                   fb->fb2fb_msa_copy_ms > 0.0 ? fb->fb2fb_memcpy_ms / fb->fb2fb_msa_copy_ms : 0.0);
    }

    const madd4_probe_result_t *m4 = &su->madd4;
    rep_append(su->report, cap, &pos, "\n[MIPS32r2 madd4 Probe]\n");
    if (!m4->compiled_mips) {
        rep_append(su->report, cap, &pos,
                   "  MADD4 Probe: SKIP (non-MIPS build, ref=%.2fms %d iters)\n",
                   m4->nomadd4_ms, m4->iters);
    } else {
        rep_append(su->report, cap, &pos,
                   "  MADD4 Probe: %s (max_ulp=%d, %d iters: nomadd4=%.2fms  madd4=%.2fms  %.2fx)\n",
                   m4->ok ? "PASS" : "FAIL", m4->max_ulp, m4->iters,
                   m4->nomadd4_ms, m4->madd4_ms,
                   m4->madd4_ms > 0.0 ? m4->nomadd4_ms / m4->madd4_ms : 0.0);
    }

    rep_append(su->report, cap, &pos, "\n[Impulse Group Delay (-90dB re peak)]\n");

    for (int i = 0; i < su->delay_count; ++i) {
        const delay_result_t *d = &su->delays[i];
        if (!d->ok) {
            rep_append(su->report, cap, &pos, "  %s: FAILED\n", d->label);
        } else {
            rep_append(su->report, cap, &pos,
                       "  %-22s peak=%4df (%.2fms) tail=%4df flush=%dhops\n",
                       d->label, d->peak_frame, d->peak_ms,
                       d->tail_last_frame, d->tail_flush_hops);
        }
    }

    rep_append(su->report, cap, &pos,
               "\n[Stage 2A+3 Gate: F76 <= 50%% 1-core & 0-LSB bit-exact]\n"
               "Result: %s\n",
               su->gate_pass ? "PASS" : "FAIL");
}

static void run_suite(bench_suite_t *su, bool quick, suite_progress_fn prog,
                      fbdev_probe_hook_fn fb_hook, void *ud)
{
    static const bench_case_t k_benches[5] = {
        {"F76 MP3 128k 44.1k",   44100,  44100, "mp3", 128, 60.0, 4.0, true},
        {"F76 AAC  64k 48.0k",   48000,  48000, "aac",  64, 60.0, 4.0, true},
        {"2x  MP3 128k 88.2k",   44100,  88200, "mp3", 128, 60.0, 4.0, false},
        {"2x  AAC  64k 96.0k",   48000,  96000, "aac",  64, 60.0, 4.0, false},
        {"4x  MP3 128k 176.4k",  44100, 176400, "mp3", 128, 30.0, 4.0, false},
    };
    static const delay_case_t k_delays[6] = {
        {"HEQ 44.1k",            44100,  44100, "flac", 900},
        {"HEQ 48.0k",            48000,  48000, "flac", 900},
        {"F76 44.1k MP3 128k",   44100,  44100, "mp3",  128},
        {"F76 48.0k AAC  64k",   48000,  48000, "aac",   64},
        {"2x  88.2k MP3 128k",   44100,  88200, "mp3",  128},
        {"2x  96.0k AAC  64k",   48000,  96000, "aac",   64},
    };

    memset(su, 0, sizeof(*su));
#ifdef DSEE_PROFILE_STAGES
    dsee_prof_reset(0);
#endif
    read_cpuinfo(su->cpu_model, sizeof(su->cpu_model),
                 su->cpu_ases, sizeof(su->cpu_ases), &su->cpu_has_msa_str,
                 &su->hwcap, &su->hwcap_msa_bit,
                 &su->cpu_cores, &su->bogomips);
    read_battery(&su->bat_before);

    su->mem_size = dsee_mem_size();
    su->mem_size_ok = (su->mem_size == DSEE_EXPECTED_MEM_SIZE);

    if (prog)
        prog("Self-checking s32 vs f32 (0-LSB)...", 4, ud);
    su->s32_f76_max_lsb = check_s32_vs_f32(44100, 44100, "mp3", 128);
    su->s32_2x_max_lsb = check_s32_vs_f32(44100, 88200, "mp3", 128);
    su->s32_heq_max_lsb = check_s32_vs_f32(44100, 44100, "flac", 900);

    su->bench_count = 5;
    for (int i = 0; i < 5; ++i) {
        if (prog)
            prog(k_benches[i].label, 8 + i * 10, ud);
        run_one_bench(&k_benches[i], quick, &su->benches[i]);
    }

    if (prog)
        prog("Profiling DSEE stages (0-LSB)...", 60, ud);
    su->timer_overhead_ns = measure_timer_overhead_ns();
    su->profile_count = 4;
    for (int i = 0; i < 4; ++i) {
        if (prog)
            prog(k_benches[i].label, 62 + i * 5, ud);
        run_one_stage_profile(&k_benches[i], quick, &su->profiles[i]);
    }

    if (prog)
        prog("Running MSA 128-bit & FB probe...", 82, ud);
    msa_probe_run(quick, &su->msa);

    if (prog)
        prog("Probing real /dev/fb0 mmap...", 88, ud);
    if (fb_hook)
        fb_hook(quick, &su->fbdev, ud);
    else
        msa_fbdev_probe_run(quick, &su->fbdev);

    if (prog)
        prog("Running MIPS32r2 madd4 probe...", 92, ud);
    run_madd4_probe(quick, &su->madd4);

    if (prog)
        prog("Measuring impulse delays...", 96, ud);
    su->delay_count = 6;
    for (int i = 0; i < 6; ++i)
        run_impulse_probe(&k_delays[i], &su->delays[i]);

    read_battery(&su->bat_after);
    su->rss_kb = read_rss_kb();

    bool gate = su->mem_size_ok && (su->s32_f76_max_lsb == 0) &&
                (su->s32_2x_max_lsb == 0);
    for (int i = 0; i < 5; ++i) {
        if (k_benches[i].gate_f76) {
            if (!su->benches[i].ok || su->benches[i].cpu_pct > 50.0)
                gate = false;
        }
    }
    su->gate_pass = gate;
    format_suite_report(su, quick);
    if (prog)
        prog("Done", 100, ud);
}

static bool write_report_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return false;
    size_t len = strlen(text);
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        ssize_t w = write(fd, text + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR)
                continue;
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    if (ok)
        (void)fsync(fd);
    close(fd);
    return ok;
}

/* ---- Minimal RIFF/WAVE reader/writer for offline verification ---- */

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static int run_wav_mode(const char *in_path, const char *out_path, const char *mode,
                        const char *codec, int kbps, int level_ov)
{
    FILE *fi = fopen(in_path, "rb");
    if (!fi) {
        fprintf(stderr, "open input failed: %s\n", in_path);
        return 1;
    }

    uint8_t hdr[12];
    if (fread(hdr, 1, 12, fi) != 12 || memcmp(hdr, "RIFF", 4) != 0 ||
        memcmp(hdr + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "not a RIFF/WAVE file: %s\n", in_path);
        fclose(fi);
        return 1;
    }

    bool have_fmt = false, have_data = false;
    uint16_t fmt_tag = 0, ch = 0, bits = 0;
    uint32_t sr = 0, data_bytes = 0;
    long data_off = 0;

    while (!have_data) {
        uint8_t chdr[8];
        if (fread(chdr, 1, 8, fi) != 8)
            break;
        uint32_t csz = rd_le32(chdr + 4);
        if (memcmp(chdr, "fmt ", 4) == 0 && csz >= 16) {
            uint8_t fbuf[40];
            uint32_t read_sz = csz > sizeof(fbuf) ? (uint32_t)sizeof(fbuf) : csz;
            if (fread(fbuf, 1, read_sz, fi) != read_sz)
                break;
            fmt_tag = rd_le16(fbuf);
            ch = rd_le16(fbuf + 2);
            sr = rd_le32(fbuf + 4);
            bits = rd_le16(fbuf + 14);
            if (fmt_tag == 0xfffeu && read_sz >= 26)
                fmt_tag = rd_le16(fbuf + 24);
            if (csz > read_sz)
                fseek(fi, (long)(csz - read_sz), SEEK_CUR);
            have_fmt = true;
        } else if (memcmp(chdr, "data", 4) == 0) {
            data_off = ftell(fi);
            data_bytes = csz;
            have_data = true;
            break;
        } else {
            fseek(fi, (long)csz, SEEK_CUR);
        }
        if (csz & 1u)
            fseek(fi, 1, SEEK_CUR);
    }

    if (!have_fmt || !have_data || fmt_tag != 1 || (ch != 1 && ch != 2) ||
        (bits != 16 && bits != 24 && bits != 32)) {
        fprintf(stderr, "unsupported WAV (fmt=%u ch=%u bits=%u sr=%u)\n",
                fmt_tag, ch, bits, sr);
        fclose(fi);
        return 1;
    }
    if (sr != 44100 && sr != 48000) {
        fprintf(stderr, "WAV sample rate must be 44100 or 48000 (got %u)\n", sr);
        fclose(fi);
        return 1;
    }

    int out_fs = (int)sr;
    const char *use_codec = codec;
    int use_kbps = (ch == 1) ? (kbps * 2) : kbps;
    if (strcmp(mode, "heq") == 0) {
        use_codec = "flac";
        use_kbps = 900;
        out_fs = (int)sr;
    } else if (strcmp(mode, "f76") == 0) {
        out_fs = (int)sr;
    } else if (strcmp(mode, "2x") == 0) {
        out_fs = (int)sr * 2;
    } else {
        fprintf(stderr, "invalid --mode: %s (expected heq|f76|2x)\n", mode);
        fclose(fi);
        return 1;
    }

    dsee_sess_t s;
    int orc = sess_open(&s, (int)sr, out_fs, use_codec, use_kbps, (int)bits, level_ov);
    if (orc != 0) {
        fprintf(stderr, "dsee sess_open failed: %d\n", orc);
        fclose(fi);
        return 1;
    }

    FILE *fo = fopen(out_path, "wb");
    if (!fo) {
        fprintf(stderr, "open output failed: %s\n", out_path);
        sess_close(&s);
        fclose(fi);
        return 1;
    }

    uint8_t whdr[44];
    memset(whdr, 0, sizeof(whdr));
    if (fwrite(whdr, 1, sizeof(whdr), fo) != sizeof(whdr)) {
        fclose(fo);
        sess_close(&s);
        fclose(fi);
        return 1;
    }

    fseek(fi, data_off, SEEK_SET);
    uint32_t frame_bytes = (uint32_t)ch * (uint32_t)(bits / 8);
    uint32_t total_in_frames = data_bytes / frame_bytes;
    uint32_t rem_frames = total_in_frames;

    uint8_t raw[DSEE_HOP_FRAMES * 8];
    int32_t in_hop[DSEE_HOP_FRAMES * 2];
    int32_t out_hop[512 * 2];
    uint8_t out_raw[512 * 6];
    uint64_t total_out_frames = 0;

    int flush_hops = 2;
    while (rem_frames > 0 || flush_hops > 0) {
        uint32_t take = 0;
        memset(in_hop, 0, sizeof(in_hop));
        if (rem_frames > 0) {
            take = rem_frames > DSEE_HOP_FRAMES ? DSEE_HOP_FRAMES : rem_frames;
            size_t need = (size_t)take * frame_bytes;
            size_t got = fread(raw, 1, need, fi);
            take = (uint32_t)(got / frame_bytes);
            if (take == 0) {
                rem_frames = 0;
                continue;
            }
            for (uint32_t i = 0; i < take; ++i) {
                const uint8_t *fp = raw + (size_t)i * frame_bytes;
                int32_t smp[2];
                for (uint16_t c = 0; c < ch; ++c) {
                    const uint8_t *sp = fp + (size_t)c * (bits / 8);
                    int32_t v = 0;
                    if (bits == 16) {
                        uint16_t u16 = rd_le16(sp);
                        v = (int32_t)((uint32_t)u16 << 16);
                    } else if (bits == 24) {
                        uint32_t u24 = (uint32_t)sp[0] |
                                       ((uint32_t)sp[1] << 8) |
                                       ((uint32_t)sp[2] << 16);
                        v = (int32_t)(u24 << 8);
                    } else {
                        v = (int32_t)rd_le32(sp);
                    }
                    smp[c] = v;
                }
                in_hop[2 * i] = smp[0];
                in_hop[2 * i + 1] = (ch == 1) ? smp[0] : smp[1];
            }
            rem_frames -= take;
        } else {
            flush_hops--;
        }

        int rc = dsee_process_i32_s32(s.mem, s.ring0, s.ring1, s.hist0, s.hist1,
                                      &s.lag, &s.hidx, s.delay, s.gain, in_hop,
                                      1, s.n_in, s.n_out, s.cfg.rs_in, s.cfg.rs_out, out_hop);
        if (rc != 0) {
            fprintf(stderr, "dsee_process_i32_s32 rc=%d\n", rc);
            fclose(fo);
            sess_close(&s);
            fclose(fi);
            return 1;
        }

        for (int i = 0; i < s.cfg.rs_out; ++i) {
            int32_t l24 = out_hop[2 * i] >> 8;
            int32_t r24 = out_hop[2 * i + 1] >> 8;
            out_raw[6 * i + 0] = (uint8_t)(l24 & 0xff);
            out_raw[6 * i + 1] = (uint8_t)((l24 >> 8) & 0xff);
            out_raw[6 * i + 2] = (uint8_t)((l24 >> 16) & 0xff);
            out_raw[6 * i + 3] = (uint8_t)(r24 & 0xff);
            out_raw[6 * i + 4] = (uint8_t)((r24 >> 8) & 0xff);
            out_raw[6 * i + 5] = (uint8_t)((r24 >> 16) & 0xff);
        }
        fwrite(out_raw, 6, (size_t)s.cfg.rs_out, fo);
        total_out_frames += (uint64_t)s.cfg.rs_out;
    }

    uint32_t out_data_bytes = (uint32_t)(total_out_frames * 6ULL);
    memcpy(whdr + 0, "RIFF", 4);
    wr_le32(whdr + 4, 36U + out_data_bytes);
    memcpy(whdr + 8, "WAVE", 4);
    memcpy(whdr + 12, "fmt ", 4);
    wr_le32(whdr + 16, 16U);
    wr_le16(whdr + 20, 1U);
    wr_le16(whdr + 22, 2U);
    wr_le32(whdr + 24, (uint32_t)s.cfg.dst);
    wr_le32(whdr + 28, (uint32_t)s.cfg.dst * 6U);
    wr_le16(whdr + 32, 6U);
    wr_le16(whdr + 34, 24U);
    memcpy(whdr + 36, "data", 4);
    wr_le32(whdr + 40, out_data_bytes);
    fseek(fo, 0, SEEK_SET);
    fwrite(whdr, 1, sizeof(whdr), fo);

    printf("WAV OK: in=%uHz/%uch/%ubit (%u frames) -> out=%dHz/2ch/24bit (%llu frames) "
           "mode=%d f76=%d f80=%d up=%d lv=%d\n",
           sr, ch, bits, total_in_frames, s.cfg.dst, (unsigned long long)total_out_frames,
           s.source.mode, s.cfg.f76, s.cfg.f80, s.cfg.upmode, s.level);

    fclose(fo);
    sess_close(&s);
    fclose(fi);
    return 0;
}

#ifndef DSEE_BENCH_HOST
#define SCREEN_SIZE 360
#define TOUCH_NAME "cst816t"

static lv_color_t g_fb_pixels[SCREEN_SIZE * SCREEN_SIZE];
static atomic_bool g_exit_req;
static atomic_bool g_worker_running;
static atomic_bool g_report_ready;
static atomic_int g_prog_pct;
static pthread_mutex_t g_ui_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_fbdev_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_fbdev_cond = PTHREAD_COND_INITIALIZER;
static bool g_fbdev_req = false;
static bool g_fbdev_done = false;
static bool g_fbdev_quick = false;
static fbdev_probe_result_t g_fbdev_res;
static char g_prog_msg[96] = "Initializing...";
static bench_suite_t g_suite;
static char g_app_dir[PATH_MAX];
static pthread_t g_worker_thr;
static bool g_worker_joined = true;
static bool g_worker_quick;

static void on_sig(int sig)
{
    (void)sig;
    atomic_store(&g_exit_req, true);
}

static void resolve_app_dir(void)
{
    char exe[PATH_MAX] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        snprintf(g_app_dir, sizeof(g_app_dir), "%s", dirname(exe));
    } else {
        snprintf(g_app_dir, sizeof(g_app_dir), ".");
    }
}

static void gui_progress(const char *msg, int pct, void *ud)
{
    (void)ud;
    atomic_store(&g_prog_pct, pct);
    pthread_mutex_lock(&g_ui_lock);
    snprintf(g_prog_msg, sizeof(g_prog_msg), "%s", msg ? msg : "");
    pthread_mutex_unlock(&g_ui_lock);
}

static void gui_fbdev_probe_hook(bool quick, fbdev_probe_result_t *out, void *ud)
{
    (void)ud;
    pthread_mutex_lock(&g_fbdev_lock);
    g_fbdev_quick = quick;
    g_fbdev_done = false;
    g_fbdev_req = true;
    while (!g_fbdev_done && !atomic_load(&g_exit_req)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_fbdev_cond, &g_fbdev_lock, &ts);
    }
    if (g_fbdev_done)
        *out = g_fbdev_res;
    else
        memset(out, 0, sizeof(*out));
    g_fbdev_req = false;
    pthread_mutex_unlock(&g_fbdev_lock);
}

static void *bench_worker(void *arg)
{
    (void)arg;
    run_suite(&g_suite, g_worker_quick, gui_progress, gui_fbdev_probe_hook, NULL);

    char app_rep[PATH_MAX + 32];
    snprintf(app_rep, sizeof(app_rep), "%s/report.txt", g_app_dir);
    (void)write_report_file(app_rep, g_suite.report);
    (void)write_report_file("/tmp/sdcard/dsee_bench_report.txt", g_suite.report);

    atomic_store(&g_report_ready, true);
    atomic_store(&g_worker_running, false);
    return NULL;
}

static void start_bench_worker(bool quick)
{
    if (atomic_load(&g_worker_running))
        return;
    if (!g_worker_joined) {
        pthread_join(g_worker_thr, NULL);
        g_worker_joined = true;
    }
    g_worker_quick = quick;
    atomic_store(&g_report_ready, false);
    atomic_store(&g_prog_pct, 0);
    atomic_store(&g_worker_running, true);
    if (pthread_create(&g_worker_thr, NULL, bench_worker, NULL) == 0) {
        g_worker_joined = false;
    } else {
        atomic_store(&g_worker_running, false);
    }
}

static void on_rerun_btn(lv_event_t *e)
{
    (void)e;
    start_bench_worker(false);
}

static void on_exit_btn(lv_event_t *e)
{
    (void)e;
    atomic_store(&g_exit_req, true);
}

static bool open_touch(void)
{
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

static uint32_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u);
}

static int run_gui(void)
{
    resolve_app_dir();
    int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb < 0) {
        perror("open /dev/fb0");
        return 1;
    }
    struct fb_var_screeninfo orig;
    if (ioctl(fb, FBIOGET_VSCREENINFO, &orig) < 0) {
        perror("FBIOGET_VSCREENINFO");
        close(fb);
        return 1;
    }
    if (orig.xres != SCREEN_SIZE || orig.yres != SCREEN_SIZE ||
        orig.bits_per_pixel != 32 || orig.yres_virtual < 2 * SCREEN_SIZE) {
        fprintf(stderr, "Expected 360x360 32-bit double-buffered fb\n");
        close(fb);
        return 1;
    }
    if (!open_touch()) {
        fprintf(stderr, "Cannot open touch device\n");
        close(fb);
        return 1;
    }

    lv_init();
    fbdev_init();
    if (!fbdev_is_ready()) {
        evdev_close();
        close(fb);
        return 1;
    }

    lv_disp_draw_buf_t dbuf;
    lv_disp_draw_buf_init(&dbuf, g_fb_pixels, NULL, SCREEN_SIZE * SCREEN_SIZE);
    lv_disp_drv_t disp;
    lv_disp_drv_init(&disp);
    disp.draw_buf = &dbuf;
    disp.flush_cb = fbdev_flush;
    disp.hor_res = SCREEN_SIZE;
    disp.ver_res = SCREEN_SIZE;
    disp.rotated = LV_DISP_ROT_180;
    disp.sw_rotate = 0;
    lv_disp_drv_register(&disp);

    lv_indev_drv_t indev;
    lv_indev_drv_init(&indev);
    indev.type = LV_INDEV_TYPE_POINTER;
    indev.read_cb = read_touch;
    lv_indev_drv_register(&indev);

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0f172a), 0);
    lv_obj_set_style_text_color(scr, lv_color_white(), 0);
    lv_obj_set_style_text_font(scr, &lv_font_montserrat_14, 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "DSEE HX Stage 2+3 Bench");
    lv_obj_set_style_text_color(title, lv_color_hex(0x38bdf8), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);

    lv_obj_t *bar = lv_bar_create(scr);
    lv_obj_set_size(bar, 320, 12);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 42);
    lv_bar_set_range(bar, 0, 100);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x1e293b), 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x38bdf8), LV_PART_INDICATOR);

    lv_obj_t *status = lv_label_create(scr);
    lv_obj_set_width(status, 332);
    lv_obj_set_style_text_color(status, lv_color_hex(0xf8fafc), 0);
    lv_obj_align(status, LV_ALIGN_TOP_LEFT, 14, 62);
    lv_label_set_text(status, "Starting...");

    lv_obj_t *body = lv_label_create(scr);
    lv_obj_set_width(body, 332);
    lv_obj_set_style_text_color(body, lv_color_hex(0xe2e8f0), 0);
    lv_obj_set_style_text_font(body, &lv_font_montserrat_12, 0);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_align(body, LV_ALIGN_TOP_LEFT, 14, 86);
    lv_label_set_text(body, "Running DSP speed (60s/30s), stage profile,\nMSA/madd4 & FB probes. Wait ~2-3 minutes...");

    lv_obj_t *btn_rerun = lv_btn_create(scr);
    lv_obj_set_size(btn_rerun, 130, 40);
    lv_obj_align(btn_rerun, LV_ALIGN_BOTTOM_LEFT, 32, -16);
    lv_obj_set_style_bg_color(btn_rerun, lv_color_hex(0x0284c7), 0);
    lv_obj_add_event_cb(btn_rerun, on_rerun_btn, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lr = lv_label_create(btn_rerun);
    lv_label_set_text(lr, "Re-run");
    lv_obj_center(lr);

    lv_obj_t *btn_exit = lv_btn_create(scr);
    lv_obj_set_size(btn_exit, 130, 40);
    lv_obj_align(btn_exit, LV_ALIGN_BOTTOM_RIGHT, -32, -16);
    lv_obj_set_style_bg_color(btn_exit, lv_color_hex(0x475569), 0);
    lv_obj_add_event_cb(btn_exit, on_exit_btn, LV_EVENT_CLICKED, NULL);
    lv_obj_t *le = lv_label_create(btn_exit);
    lv_label_set_text(le, "Exit");
    lv_obj_center(le);

    int key_fd = disc_hw_keys_open();
    start_bench_worker(false);

    int last_pct = -1;
    bool shown_report = false;
    uint32_t prev = monotonic_ms();

    while (!atomic_load(&g_exit_req) && fbdev_is_ready()) {
        uint32_t now = monotonic_ms();
        lv_tick_inc(now - prev);
        prev = now;

        if (key_fd >= 0) {
            unsigned int code = 0;
            int val = 0;
            while (disc_hw_keys_read(key_fd, &code, &val) == 1) {
                if (val == 1 && disc_hw_key_from_code(code) == DISC_HW_KEY_PLAY) {
                    if (!atomic_load(&g_worker_running))
                        start_bench_worker(false);
                }
            }
        }

        int pct = atomic_load(&g_prog_pct);
        if (pct != last_pct) {
            last_pct = pct;
            shown_report = false;
            lv_bar_set_value(bar, pct, LV_ANIM_OFF);
            char m[96];
            pthread_mutex_lock(&g_ui_lock);
            snprintf(m, sizeof(m), "%s", g_prog_msg);
            pthread_mutex_unlock(&g_ui_lock);
            lv_label_set_text_fmt(status, "[%d%%] %s", pct, m);
        }

        if (atomic_load(&g_report_ready) && !shown_report) {
            shown_report = true;
            lv_label_set_text_fmt(status, "Gate: %s  (saved to TF card)",
                                  g_suite.gate_pass ? "PASS" : "FAIL");
            lv_obj_set_style_text_color(status,
                g_suite.gate_pass ? lv_color_hex(0x4ade80) : lv_color_hex(0xf87171), 0);
            const msa_probe_result_t *mp = &g_suite.msa;
            const char *msa_st = !mp->compiled_with_msa ? "SKIP" :
                                 mp->sigill ? "SIGILL" :
                                 (mp->executed && mp->int_ok && mp->f32_ok &&
                                  mp->f64_ok && mp->bq_ok && mp->fb_ok &&
                                  mp->mac8_f64_ok && mp->mac8_f64_ma_ok &&
                                  mp->mac8_f32_ok) ? "PASS" : "FAIL";
            const char *m4_st = !g_suite.madd4.compiled_mips ? "SKIP" :
                                g_suite.madd4.ok ? "PASS" : "FAIL";
            double mac8_ma = (mp->msa_f64_ma_mac8_ms > 0.0) ? (mp->scalar_mac8_ms / mp->msa_f64_ma_mac8_ms) : 0.0;
            double sc_pre = (mp->scalar_pre_mac8_ms > 0.0) ? (mp->scalar_mac8_ms / mp->scalar_pre_mac8_ms) : 0.0;
            double bq_sp = (mp->msa_bq_v2f64_ms > 0.0) ? (mp->scalar_bq_ms / mp->msa_bq_v2f64_ms) : 0.0;
            const fbdev_probe_result_t *fbp = &g_suite.fbdev;
            double fb_sp = (fbp->available && fbp->executed_msa && fbp->ram_msa_rot180_ms > 0.0)
                               ? (fbp->ram_scalar_rot180_ms / fbp->ram_msa_rot180_ms)
                               : 0.0;
            char summary[1280];
            snprintf(summary, sizeof(summary),
                     "0-LSB F76: %.1f%% / %.1f%%\n"
                     "0-LSB 2x:  %.1f%% / %.1f%%\n"
                     "0-LSB 4x:  %.1f%%\n"
                     "MSA:%s (m8ma:%.2fx pre:%.2fx bq:%.2fx)\n"
                     "FB0:%s rot:%.1fx  MADD4:%s (%.2fx)\n"
                     "s32==f32 lsb: f76=%d 2x=%d RSS:%luK\n"
                     "BAT: %d%% %dmA %.1fC -> %dmA %.1fC\n"
                     "Report: /tmp/sdcard/dsee_bench_report.txt",
                     g_suite.benches[0].cpu_pct,
                     g_suite.benches[1].cpu_pct,
                     g_suite.benches[2].cpu_pct,
                     g_suite.benches[3].cpu_pct,
                     g_suite.benches[4].cpu_pct,
                     msa_st, mac8_ma, sc_pre, bq_sp,
                     fbp->available ? (fbp->ok ? "OK" : "BAD") : "N/A",
                     fb_sp,
                     m4_st,
                     g_suite.madd4.madd4_ms > 0.0 ? g_suite.madd4.nomadd4_ms / g_suite.madd4.madd4_ms : 0.0,
                     g_suite.s32_f76_max_lsb, g_suite.s32_2x_max_lsb, g_suite.rss_kb,
                     g_suite.bat_before.bat_cap, g_suite.bat_before.bat_ma,
                     g_suite.bat_before.bat_temp_decic > -500 ? g_suite.bat_before.bat_temp_decic * 0.1 : 0.0,
                     g_suite.bat_after.bat_ma,
                     g_suite.bat_after.bat_temp_decic > -500 ? g_suite.bat_after.bat_temp_decic * 0.1 : 0.0);
            lv_label_set_text(body, summary);
        }

        {
            bool do_fb_probe = false;
            bool fb_quick = false;
            pthread_mutex_lock(&g_fbdev_lock);
            if (g_fbdev_req && !g_fbdev_done) {
                do_fb_probe = true;
                fb_quick = g_fbdev_quick;
            }
            pthread_mutex_unlock(&g_fbdev_lock);
            if (do_fb_probe) {
                fbdev_probe_result_t tmp;
                msa_fbdev_probe_run(fb_quick, &tmp);
                fbdev_mark_all_dirty();
                pthread_mutex_lock(&g_fbdev_lock);
                g_fbdev_res = tmp;
                g_fbdev_done = true;
                pthread_cond_signal(&g_fbdev_cond);
                pthread_mutex_unlock(&g_fbdev_lock);
            }
        }

        lv_timer_handler();
        usleep(10000);
    }

    pthread_mutex_lock(&g_fbdev_lock);
    pthread_cond_broadcast(&g_fbdev_cond);
    pthread_mutex_unlock(&g_fbdev_lock);
    if (!g_worker_joined) {
        pthread_join(g_worker_thr, NULL);
        g_worker_joined = true;
    }
    if (key_fd >= 0)
        close(key_fd);
    evdev_close();
    fbdev_exit();
    if (ioctl(fb, FBIOPAN_DISPLAY, &orig) < 0)
        perror("FBIOPAN_DISPLAY restore");
    close(fb);
    return 0;
}
#endif /* DSEE_BENCH_HOST */

static void usage(FILE *fp)
{
    fputs("Usage:\n"
          "  dsee_bench [--cli] [--quick] [--out report.txt]\n"
          "  dsee_bench --wav <in.wav> <out.wav> --mode heq|f76|2x [--codec mp3|aac] [--kbps 128] [--level 0|8..16]\n",
          fp);
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        {"cli",   no_argument,       NULL, 'c'},
        {"quick", no_argument,       NULL, 'q'},
        {"out",   required_argument, NULL, 'o'},
        {"wav",   no_argument,       NULL, 'w'},
        {"mode",  required_argument, NULL, 'm'},
        {"codec", required_argument, NULL, 'C'},
        {"kbps",  required_argument, NULL, 'k'},
        {"level", required_argument, NULL, 'l'},
        {"help",  no_argument,       NULL, 'h'},
        {0}
    };

    bool cli_mode = false;
    bool quick = false;
    bool wav_mode = false;
    const char *out_path = NULL;
    const char *mode = "f76";
    const char *codec = "mp3";
    int kbps = 128;
    int level = 0;

    int opt;
    while ((opt = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (opt) {
        case 'c': cli_mode = true; break;
        case 'q': cli_mode = true; quick = true; break;
        case 'o': out_path = optarg; break;
        case 'w': wav_mode = true; break;
        case 'm': mode = optarg; break;
        case 'C': codec = optarg; break;
        case 'k': kbps = atoi(optarg); break;
        case 'l': level = atoi(optarg); break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }

    if (wav_mode) {
        if (optind + 2 > argc) {
            usage(stderr);
            return 2;
        }
        return run_wav_mode(argv[optind], argv[optind + 1], mode, codec, kbps, level);
    }

#ifdef DSEE_BENCH_HOST
    cli_mode = true;
#endif
    if (cli_mode) {
        bench_suite_t *su = calloc(1, sizeof(*su));
        if (!su)
            return 1;
        run_suite(su, quick, NULL, NULL, NULL);
        fputs(su->report, stdout);
        if (out_path && !write_report_file(out_path, su->report))
            fprintf(stderr, "warning: failed to write %s\n", out_path);
        bool pass = su->gate_pass;
        free(su);
        return pass ? 0 : 1;
    }

#ifndef DSEE_BENCH_HOST
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    return run_gui();
#endif
}
