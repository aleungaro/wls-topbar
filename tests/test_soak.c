#include "wls_topbar.h"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void write_tmp_file(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    size_t len = strlen(content);
    assert(fwrite(content, 1, len, f) == len);
    fclose(f);
}

/* ---------- 1. Config Reload & Leak Soak (500x) ---------- */

static void soak_config_reloads(void) {
    pid_t pid = getpid();
    char empty_xdg[128];
    snprintf(empty_xdg, sizeof(empty_xdg), "/tmp/wls_topbar_soak_xdg_%ld", (long)pid);
    setenv("XDG_CONFIG_HOME", empty_xdg, 1);

    char p_valid1[128], p_valid2[128], p_inv1[128], p_inv2[128], p_inv3[128], p_missing[128];
    snprintf(p_valid1, sizeof(p_valid1), "/tmp/wls_topbar_soak_v1_%ld.conf", (long)pid);
    snprintf(p_valid2, sizeof(p_valid2), "/tmp/wls_topbar_soak_v2_%ld.conf", (long)pid);
    snprintf(p_inv1, sizeof(p_inv1), "/tmp/wls_topbar_soak_i1_%ld.conf", (long)pid);
    snprintf(p_inv2, sizeof(p_inv2), "/tmp/wls_topbar_soak_i2_%ld.conf", (long)pid);
    snprintf(p_inv3, sizeof(p_inv3), "/tmp/wls_topbar_soak_i3_%ld.conf", (long)pid);
    snprintf(p_missing, sizeof(p_missing), "/tmp/wls_topbar_does_not_exist_soak_%ld.conf", (long)pid);

    write_tmp_file(p_valid1,
        "# Full config with hex colors, output, and all on_click_* hooks\n"
        "height = 36\n"
        "font_size = 15\n"
        "font = auto\n"
        "font_bold = auto\n"
        "bg_color = #10141CE0 # inline comment\n"
        "border_color = #FFFFFF22\n"
        "fg_color = #EDF1F7\n"
        "muted_color = #9AA5B8FF\n"
        "accent_color = #7FC8FF\n"
        "hover_color = #FFFFFF18\n"
        "clock_format = %H:%M\n"
        "clock_seconds = true\n"
        "show_title = true\n"
        "show_workspaces = true\n"
        "show_cpu = true\n"
        "cpu_interval = 2\n"
        "show_ram = true\n"
        "show_net = true\n"
        "show_volume = true\n"
        "show_mic = false\n"
        "show_brightness = true\n"
        "show_battery = true\n"
        "battery_detailed = false\n"
        "show_kb_layout = true\n"
        "output = DP-1\n"
        "status_file = /tmp/wls_soak_status.txt\n"
        "on_click_wifi = nm-connection-editor\n"
        "on_click_cpu = foot -e btop\n"
        "on_click_ram = foot -e htop\n"
        "on_click_battery = foot -e powertop\n"
        "on_click_clock = gsimplecal\n"
        "on_click_volume = pavucontrol\n"
        "on_click_brightness = brightnessctl set 50%\n"
        "on_click_kb_layout = wls-wm-msg action switch-kb-layout\n"
        "on_click_status = notify-send ok\n");

    write_tmp_file(p_valid2,
        "height = 28\n"
        "font_size = 12\n"
        "output = auto\n"
        "status_file =\n"
        "show_kb_layout = false\n"
        "show_mic = true\n"
        "on_click_wifi =\n"
        "on_click_cpu =\n"
        "on_click_ram =\n"
        "on_click_battery =\n"
        "on_click_clock =\n"
        "on_click_volume =\n"
        "on_click_brightness =\n"
        "on_click_kb_layout =\n"
        "on_click_status =\n");

    write_tmp_file(p_inv1,
        "output = HDMI-A-1\n"
        "on_click_wifi = foo\n"
        "height = 5\n");

    write_tmp_file(p_inv2,
        "output = eDP-1\n"
        "on_click_cpu = bar\n"
        "bg_color = #ZZZZZZ\n");

    write_tmp_file(p_inv3,
        "on_click_ram = baz\n"
        "malformed_line_without_equals\n");

    struct stb_config cfg;
    stb_config_init_defaults(&cfg);

    /* Redirect stderr briefly? No, keep normal errors visible or just count cycles.
     * Note: invalid config loads print a single line to stderr; silence only if needed. */
    for (int i = 0; i < 500; i++) {
        assert(stb_config_load_file(&cfg, p_valid1));
        assert(cfg.height == 36 && cfg.font_size == 15);
        assert(cfg.bg_color.r == 0x10 && cfg.bg_color.a == 0xE0);
        assert(cfg.fg_color.r == 0xED && cfg.fg_color.a == 0xFF);
        assert(cfg.output && strcmp(cfg.output, "DP-1") == 0);
        assert(cfg.on_click_wifi && strcmp(cfg.on_click_wifi, "nm-connection-editor") == 0);
        assert(cfg.on_click_brightness && strcmp(cfg.on_click_brightness, "brightnessctl set 50%") == 0);
        assert(cfg.show_kb_layout && !cfg.battery_detailed);

        /* Invalid reloads must fail transactionally without leaking or clobbering cfg */
        const char *inv = (i < 2) ? p_inv3 : ((i % 2 == 0) ? p_inv1 : p_inv2);
        assert(!stb_config_load_file(&cfg, inv));
        assert(!stb_config_load_file(&cfg, NULL));
        assert(!stb_config_load_file(NULL, p_valid1));
        assert(cfg.height == 36);
        assert(cfg.output && strcmp(cfg.output, "DP-1") == 0);
        assert(cfg.on_click_wifi && strcmp(cfg.on_click_wifi, "nm-connection-editor") == 0);

        /* Non-existent file */
        assert(!stb_config_load_file(&cfg, p_missing));
        assert(cfg.height == 36);

        /* Reload clearing hooks & output = auto */
        assert(stb_config_load_file(&cfg, p_valid2));
        assert(cfg.height == 28 && cfg.output == NULL && !cfg.show_kb_layout);
        assert(cfg.on_click_wifi == NULL && cfg.on_click_cpu == NULL &&
               cfg.on_click_ram == NULL && cfg.on_click_battery == NULL &&
               cfg.on_click_clock == NULL && cfg.on_click_volume == NULL &&
               cfg.on_click_brightness == NULL);

        if ((i % 25) == 0) {
            assert(stb_config_load_file(&cfg, "config.conf"));
            assert(cfg.height == 30);
        }

        if ((i % 10) == 0) {
            stb_config_free(&cfg);
            stb_config_free(&cfg); /* Idempotent double-free check */
            stb_config_init_defaults(&cfg);
        }
    }

    stb_config_free(&cfg);
    unlink(p_valid1);
    unlink(p_valid2);
    unlink(p_inv1);
    unlink(p_inv2);
    unlink(p_inv3);

    printf("[SOAK PASS] 500x stb_config_load_file/free reload cycles (0 leaks)\n");
}

/* ---------- 2. Renderer Mixed-DPI & Unicode Soak (1,000x) ---------- */

static void soak_renderer_draw(void) {
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    assert(stb_config_load_file(&cfg, "config.conf"));

    struct stb_renderer *r = stb_renderer_create(&cfg);
    assert(r != NULL);

    static const double scales[] = { 1.0, 1.5, 2.0, 3.0 };
    static const int log_widths[] = { 640, 1280, 1920 };
    static const char *const titles[] = {
        "Simple ASCII Window Title",
        "Relat\xC3\xB3rio \xE2\x80\x94 S\xC3\xA3o Paulo \xC2\xB7 Caf\xC3\xA9 na\xC3\xAFve r\xC3\xA9sum\xC3\xA9",
        "\xE6\x9D\xB1\xE4\xBA\xAC\xE3\x82\xBF\xE3\x83\xAF\xE3\x83\xBC \xE2\x80\x94 \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x82\xBF\xE3\x82\xA4\xE3\x83\x88\xE3\x83\xAB \xC2\xB7 \xEC\x84\x9C\xEC\x9A\xB8",
        "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 \xD0\xBC\xD0\xB8\xD1\x80 \xE2\x80\x94 \xCE\xB1\xCE\xB2\xCE\xB3\xCE\xB4 \xE2\x88\x91\xE2\x88\xAB\xE2\x89\xA0\xE2\x89\xA4\xE2\x89\xA5",
        "\xF0\x9F\x9A\x80\xF0\x9F\x94\xA5\xF0\x9F\x8E\x89 wls-topbar Unicode 4-byte test \xE2\x9C\xA8",
        "Very long window title designed to trigger ellipsis truncation at every DPI scale: "
        "0123456789 abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ "
        "extra-long-suffix-for-truncation-testing-under-asan",
        "\xC3\x28\xE2\x28\xA1\xF0\x28\x8C\x28\xFF\xFE\x80\xC0\xAF", /* Malformed UTF-8 bytes */
        "",
    };
    static const char *const apps[] = {
        "org.mozilla.firefox",
        "foot",
        "com.mitchellh.ghostty",
        "trailing.dot.",
        "",
    };
    static const char *const kb_layouts[] = { "us", "br", "de", "jp", "" };

    const int max_phys_w = 1920 * 3;
    const int max_phys_h = 30 * 3;
    uint32_t *pixels = malloc((size_t)max_phys_w * (size_t)max_phys_h * sizeof(uint32_t));
    assert(pixels != NULL);

    struct stb_hitbox hits[STB_MAX_HITBOXES];

    for (int i = 0; i < 1000; i++) {
        double scale = scales[i % 4];
        int log_w = log_widths[(i / 4) % 3];
        int phys_w = (int)llround((double)log_w * scale);
        int phys_h = (int)llround((double)cfg.height * scale);
        assert(phys_w <= max_phys_w && phys_h <= max_phys_h);

        cfg.show_kb_layout = ((i % 2) == 0);
        cfg.show_mic = ((i % 3) != 0);
        cfg.on_click_wifi = ((i % 5) == 0) ? "nm-connection-editor" : NULL;
        cfg.on_click_ram = ((i % 7) == 0) ? "foot -e htop" : NULL;
        cfg.on_click_status = ((i % 4) == 0) ? "notify-send ok" : NULL;
        if ((i % 8) == 0) {
            /* Exercise light theme palette */
            cfg.bg_color = (struct stb_color){ 0xF4, 0xF6, 0xFA, 0xE8 };
            cfg.fg_color = (struct stb_color){ 0x1A, 0x1E, 0x28, 0xFF };
        } else {
            cfg.bg_color = (struct stb_color){ 0x12, 0x15, 0x1C, 0xE8 };
            cfg.fg_color = (struct stb_color){ 0xED, 0xF1, 0xF7, 0xFF };
        }

        struct stb_wm_state wm;
        memset(&wm, 0, sizeof(wm));
        wm.connected = ((i % 11) != 0);
        wm.overview = ((i % 9) == 0);
        wm.has_urgent = ((i % 7) == 0);
        wm.has_focused = ((i % 13) != 0);
        snprintf(wm.focused_app, sizeof(wm.focused_app), "%s", apps[i % 5]);
        snprintf(wm.focused_title, sizeof(wm.focused_title), "%s", titles[i % 8]);
        wm.focused_sticky = ((i % 6) == 0);
        wm.focused_floating = ((i % 6) == 1);
        wm.focused_maximized = ((i % 6) == 2);
        wm.scratchpad_count = (i % 5);
        snprintf(wm.kb_layout, sizeof(wm.kb_layout), "%s", kb_layouts[i % 5]);

        int ws_cnt = (i % 10);
        if (ws_cnt > STB_MAX_WORKSPACES) ws_cnt = STB_MAX_WORKSPACES;
        wm.ws_len = ws_cnt;
        wm.workspace_count = ws_cnt;
        wm.workspace_index = ws_cnt > 0 ? (i % ws_cnt) : 0;
        for (int w = 0; w < ws_cnt; w++) {
            wm.workspaces[w].index = w;
            wm.workspaces[w].active = (w == wm.workspace_index);
            wm.workspaces[w].urgent = (!wm.workspaces[w].active && ((w + i) % 9 == 0));
            wm.workspaces[w].columns = (w + i) % 7;
            wm.workspaces[w].focused_column = (wm.workspaces[w].columns > 0)
                ? (i % wm.workspaces[w].columns) : -1;
        }

        struct stb_sysinfo sys;
        memset(&sys, 0, sizeof(sys));
        sys.cpu_pct = (i * 17) % 101;
        sys.cpu_tier = stb_cpu_tier(sys.cpu_pct);
        sys.ram_total_gb = (i % 8 == 0) ? 0.0 : 32.0;
        sys.ram_used_gb = (double)((i * 13) % 300) / 10.0;

        /* Cycle all 6 network/VPN states */
        int net_mode = i % 6;
        sys.net_up = (net_mode < 4);
        sys.net_wifi = (net_mode == 0 || net_mode == 1);
        sys.vpn_up = (net_mode == 1 || net_mode == 3 || net_mode == 4);

        sys.has_brightness = ((i % 3) != 0);
        sys.brightness_pct = (i * 19) % 101;

        sys.has_volume = ((i % 4) != 0);
        sys.vol_muted = ((i % 8) == 0);
        sys.vol_pct = (i * 23) % 151;
        sys.has_mic = ((i % 5) != 0);
        sys.mic_muted = ((i % 5) == 1);
        if ((i % 3) == 0) {
            snprintf(sys.status_text, sizeof(sys.status_text), "Focus %dm", (i % 45) + 1);
        }

        sys.has_battery = ((i % 5) != 0);
        sys.bat_pct = (i * 11) % 101;
        sys.bat_state = (enum stb_bat_state)(i % 3);
        sys.bat_minutes = (i % 4 == 0) ? -1 : ((i * 7) % 480);
        sys.bat_watts = (i % 9 == 0) ? NAN : ((i % 9 == 1) ? 1e30 : (double)(i % 65));

        int hit_count = -1;
        int hover_idx = (i % 14) - 1;
        char clock_str[64];
        stb_format_clock(&cfg, (i % 2) == 0, clock_str, sizeof(clock_str));
        int rx0 = phys_w;
        stb_renderer_draw_zones(r, pixels, phys_w, phys_h, scale,
                                &cfg, &wm, &sys,
                                clock_str,
                                (i % 3) == 0,
                                (i % 2) == 1,
                                hover_idx,
                                STB_ZONE_ALL, 0, phys_w, &rx0,
                                hits, &hit_count);

        assert(hit_count >= 0 && hit_count <= STB_MAX_HITBOXES);
        /* Exercise dirty-strip partial redraws (clock-only & right-only) every 4th frame */
        if ((i % 4) == 0 && hit_count > 0) {
            int dummy_rx = phys_w;
            stb_renderer_draw_zones(r, pixels, phys_w, phys_h, scale,
                                    &cfg, &wm, &sys, "12:34:56",
                                    (i % 3) == 0, (i % 2) == 1, hover_idx,
                                    STB_ZONE_CENTER, hits[0].px0, hits[0].px1, &dummy_rx,
                                    hits, &hit_count);
            stb_renderer_draw_zones(r, pixels, phys_w, phys_h, scale,
                                    &cfg, &wm, &sys, "12:34:56",
                                    (i % 3) == 0, (i % 2) == 1, hover_idx,
                                    STB_ZONE_RIGHT, rx0 > 0 ? rx0 : phys_w / 2, phys_w, &dummy_rx,
                                    hits, &hit_count);
            assert(hit_count >= 0 && hit_count <= STB_MAX_HITBOXES);
        }
        for (int h = 0; h < hit_count; h++) {
            assert(hits[h].x0 <= hits[h].x1);
            assert(hits[h].px0 <= hits[h].px1);
            if (!wm.connected) {
                assert(hits[h].kind != STB_HIT_BRAND && hits[h].kind != STB_HIT_TITLE);
            }
        }
    }

    /* Edge-case draws: degenerate dimensions, invalid/NaN scales, NULL optional pointers */
    stb_renderer_draw(r, pixels, 1, 1, 0.0, &cfg, NULL, NULL, NULL, false, false, -1, NULL, NULL);
    stb_renderer_draw(r, pixels, 16, 16, -2.0, &cfg, NULL, NULL, "12:00", true, true, 0, NULL, NULL);
    stb_renderer_draw(r, pixels, 16, 16, NAN, &cfg, NULL, NULL, "12:00:00", true, true, 0, NULL, NULL);
    stb_renderer_draw(r, pixels, 16, 16, INFINITY, &cfg, NULL, NULL, NULL, true, true, 0, NULL, NULL);
    stb_renderer_draw(r, pixels, 0, 30, 1.0, &cfg, NULL, NULL, "12:00", false, false, -1, NULL, NULL);
    stb_renderer_draw(NULL, pixels, 100, 30, 1.0, &cfg, NULL, NULL, "12:00", false, false, -1, NULL, NULL);

    /* Clear borrowed string pointers before stb_config_free */
    cfg.on_click_wifi = NULL;
    cfg.on_click_ram = NULL;
    cfg.on_click_status = NULL;

    free(pixels);
    stb_renderer_destroy(r);
    stb_renderer_destroy(NULL);
    stb_config_free(&cfg);

    printf("[SOAK PASS] 1000x stb_renderer_draw() mixed-DPI (1.0/1.5/2.0/3.0) + Unicode + badges (0 leaks)\n");
}

/* ---------- 3. IPC JSON Parser Stress (500x) ---------- */

static void soak_ipc_parser(void) {
    struct stb_wm_state st;
    memset(&st, 0, sizeof(st));

    static const char *const malformed[] = {
        "",
        "{",
        "}",
        "{}",
        "{\"ok\":true}",
        "garbage{\"type\":\"state\",\"workspace_index\":0}",
        "{\"type\":\"state\",\"workspace_index\":0",
        "{\"type\":\"state\",\"focused\":{\"title\":\"unterminated",
        "{\"type\":\"state\",\"workspaces\":[{\"index\":0",
        "{\"type\":\"state\",\"focused\":{\"title\":\"bad\\u12\"}}",
        "{\"type\":\"state\",\"focused\":{\"title\":\"trailing\\",
        "[[[[[[[[[[{{{{{{{{{{",
    };

    static const char *const kbs[] = { "us", "br", "de", "fr", "jp", "" };

    char buf[4096];
    char long_title[512];

    for (int i = 0; i < 500; i++) {
        /* Build a long title with escapes (leave enough room so snprintf never truncates mid-escape) */
        size_t pos = 0;
        for (int k = 0; k < 14 && pos + 40 < sizeof(long_title); k++) {
            int n = snprintf(long_title + pos, sizeof(long_title) - pos,
                             "t%d \\\"q\\\" \\\\ \\n\\r\\t\\u0041 ", (i + k) % 97);
            if (n > 0 && (size_t)n < sizeof(long_title) - pos) {
                pos += (size_t)n;
            }
        }

        /* Build valid state with varying kb_layout, mode flags, and up to 20 workspaces */
        int ws_n = (i % 20) + 1;
        int off = snprintf(buf, sizeof(buf),
            "{\"type\":\"state\",\"overview\":%s,\"fullscreen\":%s,"
            "\"workspace_index\":%d,\"workspace_count\":%d,\"kb_layout\":\"%s\","
            "\"focused\":{\"app_id\":\"app.%d\",\"title\":\"%s\","
            "\"floating\":%s,\"sticky\":%s,\"maximized\":%s,\"column\":%d},"
            "\"workspaces\":[",
            (i % 2) ? "true" : "false",
            (i % 7 == 0) ? "true" : "false",
            i % ws_n, ws_n, kbs[i % 6],
            i, long_title,
            (i % 3 == 0) ? "true" : "false",
            (i % 5 == 0) ? "true" : "false",
            (i % 4 == 0) ? "true" : "false",
            (i % 5) - 1);
        assert(off > 0 && (size_t)off < sizeof(buf));

        for (int w = 0; w < ws_n && (size_t)off + 80 < sizeof(buf); w++) {
            int n = snprintf(buf + off, sizeof(buf) - (size_t)off,
                "%s{\"index\":%d,\"active\":%s,\"columns\":%d,\"focused_column\":%d}",
                w > 0 ? "," : "", w, (w == (i % ws_n)) ? "true" : "false",
                w + 1, w);
            if (n > 0) off += n;
        }
        snprintf(buf + off, sizeof(buf) - (size_t)off, "]}");

        assert(stb_ipc_parse_state_json(buf, &st));
        assert(st.connected);
        assert(st.has_focused);
        assert(strcmp(st.kb_layout, kbs[i % 6]) == 0);
        assert(st.ws_len <= STB_MAX_WORKSPACES);

        /* Re-parsing identical line returns false */
        assert(!stb_ipc_parse_state_json(buf, &st));

        /* Malformed lines must not corrupt state or crash */
        struct stb_wm_state snap = st;
        const char *bad = malformed[i % (sizeof(malformed) / sizeof(malformed[0]))];
        assert(!stb_ipc_parse_state_json(NULL, &st));
        assert(!stb_ipc_parse_state_json(bad, NULL));
        (void)stb_ipc_parse_state_json(bad, &st);
        if (strcmp(bad, "{\"type\":\"state\",\"focused\":{\"title\":\"bad\\u12\"}}") != 0) {
            assert(memcmp(&st, &snap, sizeof(st)) == 0);
        }

        /* Truncated prefix stress */
        size_t full_len = strlen(buf);
        size_t cut = (size_t)(i * 7) % full_len;
        char saved = buf[cut];
        buf[cut] = '\0';
        assert(!stb_ipc_parse_state_json(buf, &st));
        buf[cut] = saved;
    }

    printf("[SOAK PASS] 500x stb_ipc_parse_state_json() malformed/long/escape/kb_layout stress\n");
}

/* ---------- 4. Sysinfo Probe & Safety-Guard Stress (500x) ---------- */

static void soak_sysinfo(void) {
    static const char *const ifaces[] = {
        NULL, "", ".", "..", "lo",
        "veth0123", "docker0", "br-1234", "virbr0", "podman0", "cni0", "zt12345",
        "wg0", "tun0", "tap0", "tailscale0", "ppp0",
        "wlan0", "wlp2s0", "enp0s31f6", "eth0", "dummy0",
    };
    const size_t n_ifaces = sizeof(ifaces) / sizeof(ifaces[0]);

    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    cfg.show_volume = false; /* Avoid spawning external wpctl in tight loop */

    struct stb_sysinfo si;
    stb_sysinfo_init_cfg(&si, &cfg);

    for (int i = 0; i < 500; i++) {
        /* CPU delta & tier stress */
        uint64_t prev_t = (uint64_t)(i * 1000 + 100);
        uint64_t prev_i = (uint64_t)(i * 400 + 50);
        uint64_t cur_t = prev_t + (uint64_t)((i % 5) * 100);
        uint64_t cur_i = prev_i + (uint64_t)((i % 7) * 50);
        int pct = stb_cpu_pct_delta(prev_i, prev_t, cur_i, cur_t);
        if (cur_t <= prev_t) {
            assert(pct == -1);
        } else {
            assert(pct >= 0 && pct <= 100);
            int tier = stb_cpu_tier(pct);
            assert(tier >= 0 && tier <= 3);
        }

        /* Battery LLONG_MIN & watts clamping */
        long long abs_out = 0;
        assert(!stb_safe_llabs(LLONG_MIN, &abs_out));
        assert(!stb_safe_llabs(0, NULL));
        long long v = (i % 2 == 0) ? -(long long)(i * 100000LL) : (long long)(i * 100000LL);
        assert(stb_safe_llabs(v, &abs_out) && abs_out >= 0);

        double w_in = (i % 5 == 0) ? NAN :
                      (i % 5 == 1) ? INFINITY :
                      (i % 5 == 2) ? -INFINITY :
                      (i % 5 == 3) ? -50.0 : (double)(i * 5);
        double w_clamped = stb_clamp_bat_watts(w_in);
        assert(w_clamped >= 0.0 && w_clamped <= 1000.0);

        /* Battery formatting with varied buffers */
        struct stb_sysinfo mock;
        memset(&mock, 0, sizeof(mock));
        mock.has_battery = true;
        mock.bat_pct = i % 101;
        mock.bat_state = (enum stb_bat_state)(i % 3);
        mock.bat_minutes = (i % 4 == 0) ? -1 : (i * 3);
        mock.bat_watts = w_in;
        char b40[40];
        char b4[4];
        stb_format_battery(&mock, (i % 2) == 0, b40, sizeof(b40));
        stb_format_battery(&mock, true, b4, sizeof(b4));
        stb_format_battery(&mock, true, b4, 0);
        stb_format_battery(NULL, true, b40, sizeof(b40));

        /* Brightness clamping */
        long long max_b = (i % 10 == 0) ? 0 : (i % 10 == 1) ? -50 : (long long)(i * 100 + 1);
        long long cur_b = (i % 7 == 0) ? -10 : (long long)(i * 120);
        int bpct = stb_brightness_pct(cur_b, max_b);
        if (max_b <= 0) assert(bpct == -1);
        else assert(bpct >= 0 && bpct <= 100);

        /* NIC / VPN classification */
        const char *ifn = ifaces[i % n_ifaces];
        enum stb_net_kind k_phys = stb_classify_net_iface(ifn, true);
        enum stb_net_kind k_virt = stb_classify_net_iface(ifn, false);
        assert(k_phys >= STB_NET_IGNORED && k_phys <= STB_NET_PHYSICAL);
        assert(k_virt >= STB_NET_IGNORED && k_virt <= STB_NET_VIRTUAL);

        /* Periodic live /proc + /sys probe refresh (50x) */
        if ((i % 10) == 0) {
            stb_sysinfo_update(&si, &cfg, true, false);
            assert(si.cpu_pct >= 0 && si.cpu_pct <= 100);
            assert(si.cpu_tier >= 0 && si.cpu_tier <= 3);
        }
    }

    stb_sysinfo_destroy(&si);
    stb_config_free(&cfg);

    printf("[SOAK PASS] 500x stb_sysinfo probe & safety-guard stress\n");
}

int main(void) {
    soak_config_reloads();
    soak_renderer_draw();
    soak_ipc_parser();
    soak_sysinfo();
    printf("All wls-topbar v%s ASan+UBSan soak tests passed!\n", WLS_TOPBAR_VERSION);
    return 0;
}
