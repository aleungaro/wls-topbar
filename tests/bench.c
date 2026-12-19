#include "wls_topbar.h"

#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile uint64_t g_sink = 0;

static inline double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec * 1e-3;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

struct bench_stats {
    double mean;
    double median;
    double min;
    double p99;
};

static struct bench_stats compute_stats(double *samples, size_t n) {
    struct bench_stats st = {0};
    if (n == 0) return st;

    double sum = 0.0;
    for (size_t i = 0; i < n; i++) {
        sum += samples[i];
    }
    qsort(samples, n, sizeof(double), cmp_double);

    st.mean = sum / (double)n;
    st.min = samples[0];
    if ((n & 1u) != 0u) {
        st.median = samples[n / 2u];
    } else {
        st.median = 0.5 * (samples[n / 2u - 1u] + samples[n / 2u]);
    }
    size_t p99_idx = (size_t)ceil(0.99 * (double)n);
    if (p99_idx > 0) p99_idx--;
    if (p99_idx >= n) p99_idx = n - 1u;
    st.p99 = samples[p99_idx];
    return st;
}

static void init_realistic_bar(struct stb_config *cfg,
                               struct stb_wm_state *wm,
                               struct stb_sysinfo *sys) {
    stb_config_init_defaults(cfg);
    cfg->show_title = true;
    cfg->show_workspaces = true;
    cfg->show_cpu = true;
    cfg->show_ram = true;
    cfg->show_net = true;
    cfg->show_volume = true;
    cfg->show_mic = true;
    cfg->show_brightness = true;
    cfg->show_battery = true;
    cfg->battery_detailed = true;
    cfg->show_kb_layout = true;

    memset(wm, 0, sizeof(*wm));
    wm->connected = true;
    wm->overview = false;
    wm->fullscreen = false;
    wm->has_urgent = true;
    wm->workspace_index = 1;
    wm->workspace_count = 4;
    wm->has_focused = true;
    snprintf(wm->focused_app, sizeof(wm->focused_app), "org.mozilla.firefox");
    snprintf(wm->focused_title, sizeof(wm->focused_title),
             "Wayland Simple Topbar \xE2\x80\x94 Architecture & Benchmarks \xC2\xB7 GitHub");
    wm->focused_floating = false;
    wm->focused_sticky = false;
    wm->focused_maximized = false;
    wm->focused_column = 1;
    snprintf(wm->kb_layout, sizeof(wm->kb_layout), "us");
    wm->ws_len = 4;
    for (int i = 0; i < 4; i++) {
        wm->workspaces[i].index = i;
        wm->workspaces[i].active = (i == 1);
        wm->workspaces[i].urgent = (i == 2);
        wm->workspaces[i].columns = i + 1;
        wm->workspaces[i].focused_column = (i == 1) ? 1 : 0;
    }

    memset(sys, 0, sizeof(*sys));
    sys->cpu_pct = 37;
    sys->cpu_tier = stb_cpu_tier(sys->cpu_pct);
    sys->ram_used_gb = 11.4;
    sys->ram_total_gb = 32.0;
    sys->ram_pct = 36;
    sys->net_up = true;
    sys->net_wifi = true;
    sys->vpn_up = false;
    snprintf(sys->net_iface, sizeof(sys->net_iface), "wlan0");
    sys->has_battery = true;
    sys->ac_online = false;
    sys->bat_pct = 82;
    sys->bat_charging = false;
    sys->bat_state = STB_BAT_DISCHARGING;
    sys->bat_minutes = 245;
    sys->bat_watts = 11.8;
    sys->has_volume = true;
    sys->vol_pct = 65;
    sys->vol_muted = false;
    sys->has_mic = true;
    sys->mic_muted = true;
    sys->has_brightness = true;
    sys->brightness_pct = 75;
    sys->vol_fd = -1;
    sys->vol_pid = -1;
    sys->bri_fd = -1;
    sys->bri_pid = -1;
}

/* ---------- 1. Renderer Benchmarks ---------- */

struct res_case {
    const char *label;
    int phys_w;
    int phys_h;
    double scale;
};

static void bench_renderer(void) {
    struct stb_config cfg;
    struct stb_wm_state wm;
    struct stb_sysinfo sys;
    init_realistic_bar(&cfg, &wm, &sys);

    static const struct res_case cases[] = {
        { "1080p@1x",          1920, 30, 1.0 },
        { "1440p@1.5x",        2560, 45, 1.5 },
        { "MacBook Retina@2x", 3072, 60, 2.0 },
        { "4K@2x",             3840, 60, 2.0 },
    };
    const size_t n_cases = sizeof(cases) / sizeof(cases[0]);
    const char *clock_str = "Tue Dec 15  13:54:53";

    const size_t max_pixels = 3840u * 60u;
    uint32_t *pixels = malloc(max_pixels * sizeof(uint32_t));
    if (!pixels) {
        fprintf(stderr, "OOM allocating pixel buffer\n");
        exit(1);
    }

    struct stb_hitbox hits[STB_MAX_HITBOXES];
    int hit_count = 0;

    printf("=== 1. Renderer Frame Latency (stb_renderer_draw) ===\n");
    printf("%-20s %-6s %10s %10s %10s %10s %11s\n",
           "Profile", "Cache", "Mean (us)", "Med (us)", "Min (us)", "p99 (us)", "FPS (mean)");

    const size_t cold_warmup = 2;
    const size_t cold_iters = 25;
    const size_t warm_warmup = 30;
    const size_t warm_iters = 300;
    double cold_samples[25];
    double warm_samples[300];

    /* Suppress repeated "[wls-topbar] loaded fonts:" stderr chatter during cold loops */
    int saved_stderr = dup(STDERR_FILENO);
    int devnull = open("/dev/null", O_WRONLY);

    for (size_t c = 0; c < n_cases; c++) {
        const struct res_case *rc = &cases[c];

        /* Cold glyph cache: fresh stb_renderer_create per sample */
        for (size_t i = 0; i < cold_warmup + cold_iters; i++) {
            if (devnull >= 0 && saved_stderr >= 0 && !(c == 0 && i == 0)) {
                fflush(stderr);
                dup2(devnull, STDERR_FILENO);
            }
            struct stb_renderer *r = stb_renderer_create(&cfg);
            if (devnull >= 0 && saved_stderr >= 0 && !(c == 0 && i == 0)) {
                fflush(stderr);
                dup2(saved_stderr, STDERR_FILENO);
            }
            if (!r) {
                fprintf(stderr, "stb_renderer_create failed\n");
                exit(1);
            }
            double t0 = now_us();
            stb_renderer_draw(r, pixels, rc->phys_w, rc->phys_h, rc->scale,
                              &cfg, &wm, &sys, clock_str,
                              true, true, 2, hits, &hit_count);
            double t1 = now_us();
            g_sink ^= (uint64_t)pixels[0] ^ (uint64_t)pixels[(size_t)rc->phys_w * (size_t)rc->phys_h - 1u] ^ (uint64_t)hit_count;
            stb_renderer_destroy(r);
            if (i >= cold_warmup) {
                cold_samples[i - cold_warmup] = t1 - t0;
            }
        }
        struct bench_stats cs = compute_stats(cold_samples, cold_iters);
        printf("%-20s %-6s %10.2f %10.2f %10.2f %10.2f %11.0f\n",
               rc->label, "cold", cs.mean, cs.median, cs.min, cs.p99, 1e6 / cs.mean);

        /* Warm glyph cache: single renderer across warmup + timed frames */
        if (devnull >= 0 && saved_stderr >= 0) {
            fflush(stderr);
            dup2(devnull, STDERR_FILENO);
        }
        struct stb_renderer *r = stb_renderer_create(&cfg);
        if (devnull >= 0 && saved_stderr >= 0) {
            fflush(stderr);
            dup2(saved_stderr, STDERR_FILENO);
        }
        if (!r) {
            fprintf(stderr, "stb_renderer_create failed\n");
            exit(1);
        }
        for (size_t i = 0; i < warm_warmup; i++) {
            stb_renderer_draw(r, pixels, rc->phys_w, rc->phys_h, rc->scale,
                              &cfg, &wm, &sys, clock_str,
                              true, true, 2, hits, &hit_count);
        }
        for (size_t i = 0; i < warm_iters; i++) {
            double t0 = now_us();
            stb_renderer_draw(r, pixels, rc->phys_w, rc->phys_h, rc->scale,
                              &cfg, &wm, &sys, clock_str,
                              true, true, 2, hits, &hit_count);
            double t1 = now_us();
            g_sink ^= (uint64_t)pixels[0] ^ (uint64_t)pixels[(size_t)rc->phys_w * (size_t)rc->phys_h - 1u] ^ (uint64_t)hit_count;
            warm_samples[i] = t1 - t0;
        }
        stb_renderer_destroy(r);

        struct bench_stats ws = compute_stats(warm_samples, warm_iters);
        printf("%-20s %-6s %10.2f %10.2f %10.2f %10.2f %11.0f\n",
               rc->label, "warm", ws.mean, ws.median, ws.min, ws.p99, 1e6 / ws.mean);
    }

    /* Mixed-DPI alternating 2x (3072x60) / 1x (1920x30) on a single renderer */
    if (devnull >= 0 && saved_stderr >= 0) {
        fflush(stderr);
        dup2(devnull, STDERR_FILENO);
    }
    struct stb_renderer *r_mix = stb_renderer_create(&cfg);
    if (devnull >= 0 && saved_stderr >= 0) {
        fflush(stderr);
        dup2(saved_stderr, STDERR_FILENO);
    }
    if (devnull >= 0) close(devnull);
    if (saved_stderr >= 0) close(saved_stderr);
    if (!r_mix) {
        fprintf(stderr, "stb_renderer_create failed\n");
        exit(1);
    }
    const size_t mix_warmup = 30;
    const size_t mix_pairs = 250;
    double mix_2x[250];
    double mix_1x[250];
    double mix_all[500];

    for (size_t i = 0; i < mix_warmup; i++) {
        stb_renderer_draw(r_mix, pixels, 3072, 60, 2.0,
                          &cfg, &wm, &sys, clock_str,
                          true, true, 2, hits, &hit_count);
        stb_renderer_draw(r_mix, pixels, 1920, 30, 1.0,
                          &cfg, &wm, &sys, clock_str,
                          true, true, 2, hits, &hit_count);
    }
    for (size_t i = 0; i < mix_pairs; i++) {
        double t0 = now_us();
        stb_renderer_draw(r_mix, pixels, 3072, 60, 2.0,
                          &cfg, &wm, &sys, clock_str,
                          true, true, 2, hits, &hit_count);
        double t1 = now_us();
        g_sink ^= (uint64_t)pixels[0] ^ (uint64_t)hit_count;

        double t2 = now_us();
        stb_renderer_draw(r_mix, pixels, 1920, 30, 1.0,
                          &cfg, &wm, &sys, clock_str,
                          true, true, 2, hits, &hit_count);
        double t3 = now_us();
        g_sink ^= (uint64_t)pixels[0] ^ (uint64_t)hit_count;

        mix_2x[i] = t1 - t0;
        mix_1x[i] = t3 - t2;
        mix_all[2u * i] = mix_2x[i];
        mix_all[2u * i + 1u] = mix_1x[i];
    }
    stb_renderer_destroy(r_mix);

    struct bench_stats m2 = compute_stats(mix_2x, mix_pairs);
    struct bench_stats m1 = compute_stats(mix_1x, mix_pairs);
    struct bench_stats ma = compute_stats(mix_all, mix_pairs * 2u);

    printf("%-20s %-6s %10.2f %10.2f %10.2f %10.2f %11.0f\n",
           "Mixed-DPI (2x leg)", "warm", m2.mean, m2.median, m2.min, m2.p99, 1e6 / m2.mean);
    printf("%-20s %-6s %10.2f %10.2f %10.2f %10.2f %11.0f\n",
           "Mixed-DPI (1x leg)", "warm", m1.mean, m1.median, m1.min, m1.p99, 1e6 / m1.mean);
    printf("%-20s %-6s %10.2f %10.2f %10.2f %10.2f %11.0f\n\n",
           "Mixed-DPI (2x/1x)", "warm", ma.mean, ma.median, ma.min, ma.p99, 1e6 / ma.mean);

    free(pixels);
    stb_config_free(&cfg);
}

/* ---------- 2. IPC JSON Parser Benchmark ---------- */

static void bench_ipc_parser(void) {
    static const char *payload_4ws_a =
        "{\"type\":\"state\",\"output\":{\"width\":3072,\"height\":1920,\"scale\":2.00,\"hz\":60,\"drm\":true},"
        "\"overview\":false,\"fullscreen\":false,\"kb_layout\":\"us\",\"workspace_index\":1,\"workspace_count\":4,"
        "\"focused\":{\"app_id\":\"org.mozilla.firefox\",\"title\":\"Wayland Simple Topbar \\\"v0.9\\\" - GitHub\","
        "\"floating\":false,\"sticky\":false,\"fullscreen\":false,\"maximized\":false,\"column\":1},"
        "\"workspaces\":["
        "{\"index\":0,\"active\":false,\"urgent\":false,\"columns\":2,\"focused_column\":0},"
        "{\"index\":1,\"active\":true,\"urgent\":false,\"columns\":3,\"focused_column\":1},"
        "{\"index\":2,\"active\":false,\"urgent\":true,\"columns\":1,\"focused_column\":0},"
        "{\"index\":3,\"active\":false,\"urgent\":false,\"columns\":4,\"focused_column\":2}]}\n";

    static const char *payload_4ws_b =
        "{\"type\":\"state\",\"output\":{\"width\":3072,\"height\":1920,\"scale\":2.00,\"hz\":60,\"drm\":true},"
        "\"overview\":false,\"fullscreen\":false,\"kb_layout\":\"br\",\"workspace_index\":2,\"workspace_count\":4,"
        "\"focused\":{\"app_id\":\"wls-term\",\"title\":\"nvim src/render.c (wls-topbar)\","
        "\"floating\":false,\"sticky\":false,\"fullscreen\":false,\"maximized\":true,\"column\":0},"
        "\"workspaces\":["
        "{\"index\":0,\"active\":false,\"urgent\":false,\"columns\":2,\"focused_column\":0},"
        "{\"index\":1,\"active\":false,\"urgent\":false,\"columns\":3,\"focused_column\":1},"
        "{\"index\":2,\"active\":true,\"urgent\":false,\"columns\":1,\"focused_column\":0},"
        "{\"index\":3,\"active\":false,\"urgent\":false,\"columns\":4,\"focused_column\":2}]}\n";

    static const char *payload_8ws_a =
        "{\"type\":\"state\",\"output\":{\"width\":3840,\"height\":2160,\"scale\":2.00,\"hz\":120,\"drm\":true},"
        "\"overview\":true,\"fullscreen\":false,\"kb_layout\":\"us\",\"workspace_index\":3,\"workspace_count\":8,"
        "\"focused\":{\"app_id\":\"com.mitchellh.ghostty\",\"title\":\"Docs \\\"v0.9.0\\\" \\\\ Architecture & Benchmarks\","
        "\"floating\":true,\"sticky\":true,\"fullscreen\":false,\"maximized\":false,\"column\":2},"
        "\"workspaces\":["
        "{\"index\":0,\"active\":false,\"urgent\":false,\"columns\":2,\"focused_column\":0},"
        "{\"index\":1,\"active\":false,\"urgent\":false,\"columns\":3,\"focused_column\":1},"
        "{\"index\":2,\"active\":false,\"urgent\":true,\"columns\":1,\"focused_column\":0},"
        "{\"index\":3,\"active\":true,\"urgent\":false,\"columns\":4,\"focused_column\":2},"
        "{\"index\":4,\"active\":false,\"urgent\":false,\"columns\":2,\"focused_column\":1},"
        "{\"index\":5,\"active\":false,\"urgent\":false,\"columns\":5,\"focused_column\":3},"
        "{\"index\":6,\"active\":false,\"urgent\":false,\"columns\":1,\"focused_column\":0},"
        "{\"index\":7,\"active\":false,\"urgent\":false,\"columns\":3,\"focused_column\":2}]}\n";

    static const char *payload_8ws_b =
        "{\"type\":\"state\",\"output\":{\"width\":3840,\"height\":2160,\"scale\":2.00,\"hz\":120,\"drm\":true},"
        "\"overview\":false,\"fullscreen\":false,\"kb_layout\":\"de\",\"workspace_index\":4,\"workspace_count\":8,"
        "\"focused\":{\"app_id\":\"org.mozilla.firefox\",\"title\":\"Release Notes \\\"v0.9.0\\\" - Wayland Simple\","
        "\"floating\":false,\"sticky\":false,\"fullscreen\":false,\"maximized\":true,\"column\":1},"
        "\"workspaces\":["
        "{\"index\":0,\"active\":false,\"urgent\":false,\"columns\":2,\"focused_column\":0},"
        "{\"index\":1,\"active\":false,\"urgent\":false,\"columns\":3,\"focused_column\":1},"
        "{\"index\":2,\"active\":false,\"urgent\":false,\"columns\":1,\"focused_column\":0},"
        "{\"index\":3,\"active\":false,\"urgent\":false,\"columns\":4,\"focused_column\":2},"
        "{\"index\":4,\"active\":true,\"urgent\":false,\"columns\":2,\"focused_column\":1},"
        "{\"index\":5,\"active\":false,\"urgent\":true,\"columns\":5,\"focused_column\":3},"
        "{\"index\":6,\"active\":false,\"urgent\":false,\"columns\":1,\"focused_column\":0},"
        "{\"index\":7,\"active\":false,\"urgent\":false,\"columns\":3,\"focused_column\":2}]}\n";

    const size_t n_samples = 200;
    const size_t batch = 200;
    const size_t warmup = 30;
    double samples[200];
    struct stb_wm_state st;
    memset(&st, 0, sizeof(st));

    printf("=== 2. IPC State JSON Parser (stb_ipc_parse_state_json) ===\n");
    printf("%-24s %8s %10s %10s %10s %10s %12s %10s\n",
           "Workload", "Bytes", "Mean (us)", "Med (us)", "Min (us)", "p99 (us)", "Parses/s", "MB/s");

    struct {
        const char *label;
        const char *a;
        const char *b;
    } cases[] = {
        { "4-ws state (changed)",   payload_4ws_a, payload_4ws_b },
        { "4-ws state (unchanged)", payload_4ws_a, payload_4ws_a },
        { "8-ws state (changed)",   payload_8ws_a, payload_8ws_b },
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        size_t avg_bytes = (strlen(cases[c].a) + strlen(cases[c].b)) / 2u;
        for (size_t i = 0; i < warmup + n_samples; i++) {
            double t0 = now_us();
            uint64_t acc = 0;
            for (size_t b = 0; b < batch; b++) {
                const char *msg = ((b & 1u) == 0u) ? cases[c].a : cases[c].b;
                acc += (uint64_t)stb_ipc_parse_state_json(msg, &st);
            }
            double t1 = now_us();
            g_sink ^= acc ^ (uint64_t)st.workspace_index ^ (uint64_t)st.ws_len;
            if (i >= warmup) {
                samples[i - warmup] = (t1 - t0) / (double)batch;
            }
        }
        struct bench_stats s = compute_stats(samples, n_samples);
        double parses_per_s = 1e6 / s.mean;
        double mb_per_s = ((double)avg_bytes * parses_per_s) / 1e6;
        printf("%-24s %8zu %10.3f %10.3f %10.3f %10.3f %12.0f %10.1f\n",
               cases[c].label, avg_bytes, s.mean, s.median, s.min, s.p99,
               parses_per_s, mb_per_s);
    }
    printf("\n");
}

/* ---------- 3. Dirty-Rect Union Benchmark ---------- */

static void bench_damage_union(void) {
    const size_t n_samples = 400;
    const size_t batch = 10000;
    const size_t warmup = 50;
    double samples[400];

    static const struct {
        int ax, aw, bx, bw, pad, max_w;
    } inputs[4] = {
        { 120, 88, 160, 96, 4, 3840 },   /* Overlapping hover transition */
        { 40,  72, 2890, 140, 4, 3840 }, /* Disjoint hover transition */
        { 1820, 196, 0, 0, 4, 3840 },    /* Single-span clock tick */
        { -2, 64, 3810, 60, 4, 3840 },   /* Edge-clamped span */
    };

    for (size_t i = 0; i < warmup + n_samples; i++) {
        double t0 = now_us();
        uint64_t acc = 0;
        for (size_t b = 0; b < batch; b++) {
            size_t idx = b & 3u;
            int ox = 0, ow = 0;
            bool ok = stb_damage_union_x(inputs[idx].ax + (int)(b & 7u),
                                         inputs[idx].aw,
                                         inputs[idx].bx,
                                         inputs[idx].bw,
                                         inputs[idx].pad,
                                         inputs[idx].max_w,
                                         &ox, &ow);
            acc += (uint64_t)(ok ? (ox + ow) : 0);
        }
        double t1 = now_us();
        g_sink ^= acc;
        if (i >= warmup) {
            /* Store in nanoseconds per call */
            samples[i - warmup] = ((t1 - t0) * 1000.0) / (double)batch;
        }
    }

    struct bench_stats s = compute_stats(samples, n_samples);
    printf("=== 3. Dirty-Rect Calculation (stb_damage_union_x) ===\n");
    printf("%-24s %10s %10s %10s %10s %12s\n",
           "Operation", "Mean (ns)", "Med (ns)", "Min (ns)", "p99 (ns)", "M ops/s");
    printf("%-24s %10.2f %10.2f %10.2f %10.2f %12.1f\n\n",
           "stb_damage_union_x", s.mean, s.median, s.min, s.p99, 1000.0 / s.mean);
}

/* ---------- 4. Live /proc + /sys Probe Latency ---------- */

static void bench_sysinfo_probes(void) {
    struct stb_config base;
    stb_config_init_defaults(&base);
    base.show_cpu = false;
    base.show_ram = false;
    base.show_net = false;
    base.show_battery = false;
    base.show_brightness = false;
    base.show_volume = false;
    base.show_mic = false;

    struct stb_sysinfo si;
    stb_sysinfo_init(&si);

    /* Prime discovery caches (power_supply / backlight names) once */
    struct stb_config all_cfg = base;
    all_cfg.show_cpu = true;
    all_cfg.show_ram = true;
    all_cfg.show_net = true;
    all_cfg.show_battery = true;
    all_cfg.show_brightness = true;
    stb_sysinfo_update(&si, &all_cfg, true, false);

    printf("=== 4. Live /proc + /sys Probe Latency (stb_sysinfo_update) ===\n");
    printf("Detected live hardware: net=%s (%s), bat=%s, mains=%s, backlight=%s\n",
           si.net_up ? si.net_iface : "none",
           si.net_wifi ? "wifi" : "wired/other",
           si.has_battery ? si.bat_name : "none",
           si.mains_name[0] ? si.mains_name : "none",
           si.has_brightness ? si.bri_name : "none");
    printf("%-26s %10s %10s %10s %10s\n",
           "Probe", "Mean (us)", "Med (us)", "Min (us)", "p99 (us)");

    struct {
        const char *label;
        bool cpu, ram, net, bat, bri;
    } probes[] = {
        { "CPU (/proc/stat)",           true,  false, false, false, false },
        { "RAM (/proc/meminfo)",        false, true,  false, false, false },
        { "Net (/sys/class/net)",       false, false, true,  false, false },
        { "Battery (/sys/power_supply)",false, false, false, true,  false },
        { "Backlight (/sys/backlight)", false, false, false, false, true  },
        { "All combined (force=true)",  true,  true,  true,  true,  true  },
    };

    const size_t warmup = 20;
    const size_t iters = 200;
    double samples[200];

    for (size_t p = 0; p < sizeof(probes) / sizeof(probes[0]); p++) {
        struct stb_config cfg = base;
        cfg.show_cpu = probes[p].cpu;
        cfg.show_ram = probes[p].ram;
        cfg.show_net = probes[p].net;
        cfg.show_battery = probes[p].bat;
        cfg.show_brightness = probes[p].bri;

        for (size_t i = 0; i < warmup + iters; i++) {
            double t0 = now_us();
            stb_sysinfo_update(&si, &cfg, true, false);
            double t1 = now_us();
            g_sink ^= (uint64_t)si.cpu_pct ^ (uint64_t)si.ram_pct ^
                      (uint64_t)si.bat_pct ^ (uint64_t)si.brightness_pct ^
                      (uint64_t)si.net_up;
            if (i >= warmup) {
                samples[i - warmup] = t1 - t0;
            }
        }
        struct bench_stats s = compute_stats(samples, iters);
        printf("%-26s %10.2f %10.2f %10.2f %10.2f\n",
               probes[p].label, s.mean, s.median, s.min, s.p99);
    }

    printf("\n(sink=0x%llx)\n", (unsigned long long)g_sink);
    stb_sysinfo_destroy(&si);
    stb_config_free(&base);
}

int main(void) {
    bench_renderer();
    bench_ipc_parser();
    bench_damage_union();
    bench_sysinfo_probes();
    return 0;
}
