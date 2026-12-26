#include "wls_topbar.h"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void test_config_parser(void) {
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    assert(stb_config_load_file(&cfg, "config.conf"));
    assert(cfg.height == 30);
    assert(cfg.font_size == 13);
    assert(cfg.bg_color.r == 0x12 && cfg.bg_color.a == 0xE8);
    assert(cfg.accent_color.r == 0x7F && cfg.accent_color.g == 0xC8);
    assert(cfg.show_title && cfg.show_workspaces && cfg.show_cpu && cfg.show_ram);
    assert(cfg.show_brightness);
    assert(cfg.show_mic);
    assert(cfg.use_ipc);
    assert(!cfg.show_kb_layout);
    assert(cfg.output == NULL);
    assert(cfg.status_file == NULL);
    assert(cfg.on_click_wifi == NULL && cfg.on_click_cpu == NULL &&
           cfg.on_click_ram == NULL && cfg.on_click_battery == NULL &&
           cfg.on_click_clock == NULL && cfg.on_click_volume == NULL &&
           cfg.on_click_brightness == NULL && cfg.on_click_kb_layout == NULL &&
           cfg.on_click_status == NULL);

    /* v0.3.0..v0.8.0: show_kb_layout, show_brightness, show_mic, status_file, output & on_click_* hooks */
    const char *v04 = "/tmp/wls_topbar_v04.conf";
    FILE *fv = fopen(v04, "w");
    assert(fv);
    fprintf(fv,
            "ipc = false\n"
            "show_kb_layout = true\n"
            "show_brightness = false\n"
            "show_mic = false\n"
            "output = DP-1\n"
            "status_file = /tmp/wls_status.txt\n"
            "on_click_wifi = nm-connection-editor\n"
            "on_click_cpu = foot -e btop\n"
            "on_click_ram = foot -e htop\n"
            "on_click_battery = foot -e powertop\n"
            "on_click_clock = gsimplecal\n"
            "on_click_volume = pavucontrol\n"
            "on_click_brightness = brightnessctl set 50%%\n"
            "on_click_kb_layout = wls-wm-msg action switch-kb-layout\n"
            "on_click_status = notify-send status\n");
    fclose(fv);
    assert(stb_config_load_file(&cfg, v04));
    assert(!cfg.use_ipc);
    assert(cfg.show_kb_layout);
    assert(!cfg.show_brightness);
    assert(!cfg.show_mic);
    assert(cfg.output && strcmp(cfg.output, "DP-1") == 0);
    assert(cfg.status_file && strcmp(cfg.status_file, "/tmp/wls_status.txt") == 0);
    assert(cfg.on_click_wifi && strcmp(cfg.on_click_wifi, "nm-connection-editor") == 0);
    assert(cfg.on_click_cpu && strcmp(cfg.on_click_cpu, "foot -e btop") == 0);
    assert(cfg.on_click_ram && strcmp(cfg.on_click_ram, "foot -e htop") == 0);
    assert(cfg.on_click_battery && strcmp(cfg.on_click_battery, "foot -e powertop") == 0);
    assert(cfg.on_click_clock && strcmp(cfg.on_click_clock, "gsimplecal") == 0);
    assert(cfg.on_click_volume && strcmp(cfg.on_click_volume, "pavucontrol") == 0);
    assert(cfg.on_click_brightness && strcmp(cfg.on_click_brightness, "brightnessctl set 50%") == 0);
    assert(cfg.on_click_kb_layout && strcmp(cfg.on_click_kb_layout, "wls-wm-msg action switch-kb-layout") == 0);
    assert(cfg.on_click_status && strcmp(cfg.on_click_status, "notify-send status") == 0);
    unlink(v04);

    /* output = auto clears target output cleanly */
    const char *v04_auto = "/tmp/wls_topbar_v04_auto.conf";
    FILE *fa = fopen(v04_auto, "w");
    assert(fa);
    fprintf(fa, "output = auto\n");
    fclose(fa);
    assert(stb_config_load_file(&cfg, v04_auto));
    assert(cfg.output == NULL);
    assert(cfg.show_brightness);
    unlink(v04_auto);

    /* Reloading default config.conf clears hooks & resets show_kb_layout/show_mic/status_file cleanly */
    assert(stb_config_load_file(&cfg, "config.conf"));
    assert(cfg.use_ipc);
    assert(!cfg.show_kb_layout);
    assert(cfg.show_brightness);
    assert(cfg.show_mic);
    assert(cfg.output == NULL);
    assert(cfg.status_file == NULL);
    assert(cfg.on_click_wifi == NULL && cfg.on_click_volume == NULL &&
           cfg.on_click_brightness == NULL && cfg.on_click_kb_layout == NULL &&
           cfg.on_click_status == NULL);

    const char *bad = "/tmp/wls_topbar_bad.conf";
    FILE *f = fopen(bad, "w");
    assert(f);
    fprintf(f, "height = 5\n");
    fclose(f);
    assert(!stb_config_load_file(&cfg, bad));
    assert(cfg.height == 30); /* Transactional rollback preserved previous config */
    unlink(bad);

    /* v0.5.0: $WLS_TOPBAR_CONFIG takes precedence over $SCROLLTB_CONFIG fallback */
    const char *env_new = "/tmp/wls_topbar_env_new.conf";
    const char *env_old = "/tmp/wls_topbar_env_old.conf";
    FILE *fn = fopen(env_new, "w");
    assert(fn);
    fprintf(fn, "height = 34\n");
    fclose(fn);
    FILE *fo = fopen(env_old, "w");
    assert(fo);
    fprintf(fo, "height = 38\n");
    fclose(fo);

    setenv("SCROLLTB_CONFIG", env_old, 1);
    unsetenv("WLS_TOPBAR_CONFIG");
    stb_config_free(&cfg);
    assert(stb_config_load_auto(&cfg, NULL));
    assert(cfg.height == 38);

    setenv("WLS_TOPBAR_CONFIG", env_new, 1);
    stb_config_free(&cfg);
    assert(stb_config_load_auto(&cfg, NULL));
    assert(cfg.height == 34);

    unsetenv("WLS_TOPBAR_CONFIG");
    unsetenv("SCROLLTB_CONFIG");
    unlink(env_new);
    unlink(env_old);

    stb_config_free(&cfg);
    printf("[PASS] wls-topbar config parser, env precedence & hex color preservation\n");
}

static void test_ipc_json_parser(void) {
    const char *sample =
        "{\"type\":\"state\",\"output\":{\"width\":3840,\"height\":2160,\"scale\":1.50,\"hz\":120,\"drm\":true},"
        "\"overview\":true,\"fullscreen\":false,\"workspace_index\":1,\"workspace_count\":3,"
        "\"focused\":{\"app_id\":\"org.mozilla.firefox\",\"title\":\"Docs \\\"v0.5\\\" \\\\ tab\","
        "\"floating\":true,\"sticky\":true,\"fullscreen\":false,\"maximized\":false,\"column\":2},"
        "\"workspaces\":[{\"index\":0,\"active\":false,\"columns\":2,\"focused_column\":0},"
        "{\"index\":1,\"active\":true,\"columns\":3,\"focused_column\":2}]}\n";

    struct stb_wm_state st;
    memset(&st, 0, sizeof(st));
    assert(stb_ipc_parse_state_json(sample, &st));
    assert(st.connected && st.overview && !st.fullscreen);
    assert(st.workspace_index == 1 && st.workspace_count == 3);
    assert(st.has_focused);
    assert(strcmp(st.focused_app, "org.mozilla.firefox") == 0);
    assert(strcmp(st.focused_title, "Docs \"v0.5\" \\ tab") == 0);
    assert(st.focused_floating && st.focused_sticky && st.focused_column == 2);
    assert(st.ws_len == 2);
    assert(st.workspaces[0].index == 0 && !st.workspaces[0].active && st.workspaces[0].columns == 2);
    assert(st.workspaces[1].index == 1 && st.workspaces[1].active &&
           st.workspaces[1].columns == 3 && st.workspaces[1].focused_column == 2);

    /* Identical state returns false (TB5) */
    assert(!stb_ipc_parse_state_json(sample, &st));

    /* Non-state and malformed/truncated messages are ignored without wiping state (TB7) */
    assert(!stb_ipc_parse_state_json("{\"ok\":true}", &st));
    assert(!stb_ipc_parse_state_json("garbage{\"type\":\"state\"}", &st));
    assert(!stb_ipc_parse_state_json("{\"type\":\"state\",\"workspace_index\":0", &st));
    assert(st.has_focused && st.ws_len == 2);

    /* Extreme ints are clamped cleanly (TB8) */
    const char *extreme =
        "{\"type\":\"state\",\"workspace_index\":2147483647,\"workspace_count\":-999999,"
        "\"workspaces\":[{\"index\":2147483647,\"active\":true,\"columns\":999999,\"focused_column\":-50}]}";
    assert(stb_ipc_parse_state_json(extreme, &st));
    assert(st.workspace_index == 65535);
    assert(st.workspace_count == -1);
    assert(st.ws_len == 1);
    assert(st.workspaces[0].index == 65535);
    assert(st.workspaces[0].columns == 65535);
    assert(st.workspaces[0].focused_column == -1);

    /* v0.3.0: kb_layout & focused_maximized parsing */
    const char *kb_sample =
        "{\"type\":\"state\",\"kb_layout\":\"br\",\"workspace_index\":0,\"workspace_count\":1,"
        "\"focused\":{\"app_id\":\"foot\",\"title\":\"zsh\",\"floating\":false,\"sticky\":false,\"maximized\":true,\"column\":0},"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"columns\":1,\"focused_column\":0}]}";
    assert(stb_ipc_parse_state_json(kb_sample, &st));
    assert(strcmp(st.kb_layout, "br") == 0);
    assert(st.focused_maximized);
    /* Identical state returns false */
    assert(!stb_ipc_parse_state_json(kb_sample, &st));
    /* Changing kb_layout triggers update */
    const char *kb_sample2 =
        "{\"type\":\"state\",\"kb_layout\":\"us\",\"workspace_index\":0,\"workspace_count\":1,"
        "\"focused\":{\"app_id\":\"foot\",\"title\":\"zsh\",\"floating\":false,\"sticky\":false,\"maximized\":false,\"column\":0},"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"columns\":1,\"focused_column\":0}]}";
    assert(stb_ipc_parse_state_json(kb_sample2, &st));
    assert(strcmp(st.kb_layout, "us") == 0);
    assert(!st.focused_maximized);
    assert(!st.has_urgent);

    /* v0.8.0: urgent indicator parsing (top-level & per-workspace) */
    const char *urg_top =
        "{\"type\":\"state\",\"urgent\":true,\"kb_layout\":\"us\",\"workspace_index\":0,\"workspace_count\":2,"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"columns\":1,\"focused_column\":0},"
        "{\"index\":1,\"active\":false,\"columns\":1,\"focused_column\":0}]}";
    assert(stb_ipc_parse_state_json(urg_top, &st));
    assert(st.has_urgent);
    assert(!stb_ipc_parse_state_json(urg_top, &st));

    const char *urg_false =
        "{\"type\":\"state\",\"urgent\":false,\"kb_layout\":\"us\",\"workspace_index\":0,\"workspace_count\":2,"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"columns\":1,\"focused_column\":0},"
        "{\"index\":1,\"active\":false,\"columns\":1,\"focused_column\":0}]}";
    assert(stb_ipc_parse_state_json(urg_false, &st));
    assert(!st.has_urgent);

    const char *urg_ws =
        "{\"type\":\"state\",\"urgent\":false,\"kb_layout\":\"us\",\"workspace_index\":0,\"workspace_count\":2,"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"urgent\":false,\"columns\":1,\"focused_column\":0},"
        "{\"index\":1,\"active\":false,\"urgent\":true,\"columns\":1,\"focused_column\":0}]}";
    assert(stb_ipc_parse_state_json(urg_ws, &st));
    assert(st.has_urgent);
    assert(!st.workspaces[0].urgent && st.workspaces[1].urgent);

    /* v0.10.2: window title containing JSON substrings must not spoof fields */
    const char *spoof =
        "{\"type\":\"state\",\"urgent\":false,\"kb_layout\":\"us\",\"workspace_index\":0,\"workspace_count\":1,"
        "\"focused\":{\"app_id\":\"wls-term\",\"title\":\"foo \\\"maximized\\\":true, \\\"urgent\\\":true\",\"floating\":false,\"sticky\":false,\"maximized\":false,\"column\":0},"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"urgent\":false,\"columns\":1,\"focused_column\":0}]}";
    assert(stb_ipc_parse_state_json(spoof, &st));
    assert(!st.focused_maximized);
    assert(!st.has_urgent);
    assert(st.ws_len == 1);

    printf("[PASS] wls-topbar NDJSON IPC state parser, kb_layout, urgent & unescaping\n");
}

static void test_sysinfo_probes(void) {
    struct stb_sysinfo si;
    stb_sysinfo_init(&si);
    assert(si.cpu_pct >= 0 && si.cpu_pct <= 100);
    assert(si.cpu_tier >= 0 && si.cpu_tier <= 3);
    assert(stb_cpu_tier(0) == 0 && stb_cpu_tier(24) == 0);
    assert(stb_cpu_tier(25) == 1 && stb_cpu_tier(49) == 1);
    assert(stb_cpu_tier(50) == 2 && stb_cpu_tier(74) == 2);
    assert(stb_cpu_tier(75) == 3 && stb_cpu_tier(100) == 3);
    assert(si.ram_total_gb > 0.0);

    /* Battery formatting across all 3 states */
    struct stb_sysinfo mock;
    memset(&mock, 0, sizeof(mock));
    mock.has_battery = true;
    mock.bat_pct = 23;
    mock.bat_state = STB_BAT_DISCHARGING;
    mock.bat_minutes = 75;
    mock.bat_watts = 17.1;
    char buf[40];
    stb_format_battery(&mock, true, buf, sizeof(buf));
    assert(strcmp(buf, "23% 1h15m 17W") == 0);
    stb_format_battery(&mock, false, buf, sizeof(buf));
    assert(strcmp(buf, "23%") == 0);

    mock.bat_state = STB_BAT_CHARGING;
    mock.bat_minutes = 42;
    mock.bat_watts = 45.4;
    stb_format_battery(&mock, true, buf, sizeof(buf));
    assert(strcmp(buf, "+23% 42m 45W") == 0);

    mock.bat_state = STB_BAT_ON_AC;
    mock.bat_pct = 80;
    stb_format_battery(&mock, true, buf, sizeof(buf));
    assert(strcmp(buf, "AC 80%") == 0);

    char live_bat[40] = "none";
    if (si.has_battery) stb_format_battery(&si, true, live_bat, sizeof(live_bat));
    printf("[PASS] wls-topbar native /proc + /sys probes (RAM %.1f/%.1fG, net=%s, bat=%s)\n",
           si.ram_used_gb, si.ram_total_gb, si.net_up ? "up" : "off", live_bat);
}

static void test_sysinfo_safety_and_gating(void) {
    /* CPU delta unsigned-underflow guard (di > dt) */
    assert(stb_cpu_pct_delta(0, 0, 50, 100) == -1);
    assert(stb_cpu_pct_delta(100, 1000, 150, 1000) == -1);
    assert(stb_cpu_pct_delta(100, 1000, 250, 1100) == 0);   /* di=150 > dt=100 -> clamped to 0% */
    assert(stb_cpu_pct_delta(100, 1000, 150, 1100) == 50);  /* di=50, dt=100 -> 50% */
    assert(stb_cpu_pct_delta(100, 1000, 100, 1100) == 100); /* di=0, dt=100 -> 100% */
    assert(stb_cpu_pct_delta(200, 1000, 100, 1100) == 100); /* idle_all < prev_idle -> di=0 -> 100% */

    /* Battery LLONG_MIN guard before llabs() */
    long long abs_out = 123;
    assert(!stb_safe_llabs(LLONG_MIN, &abs_out));
    assert(abs_out == 123);
    assert(stb_safe_llabs(-5000000LL, &abs_out) && abs_out == 5000000LL);
    assert(stb_safe_llabs(0LL, &abs_out) && abs_out == 0LL);
    assert(stb_safe_llabs(LLONG_MAX, &abs_out) && abs_out == LLONG_MAX);

    /* Battery watts clamping to [0.0, 1000.0] */
    assert(stb_clamp_bat_watts(-10.0) == 0.0);
    assert(stb_clamp_bat_watts(NAN) == 0.0);
    assert(stb_clamp_bat_watts(INFINITY) == 0.0);
    assert(stb_clamp_bat_watts(-INFINITY) == 0.0);
    assert(stb_clamp_bat_watts(17.5) == 17.5);
    assert(stb_clamp_bat_watts(1000.0) == 1000.0);
    assert(stb_clamp_bat_watts(1e30) == 1000.0);

    /* stb_format_battery handles extreme/NaN bat_watts without UB */
    struct stb_sysinfo mock;
    memset(&mock, 0, sizeof(mock));
    mock.has_battery = true;
    mock.bat_pct = 50;
    mock.bat_state = STB_BAT_DISCHARGING;
    mock.bat_minutes = 90;
    mock.bat_watts = 1e30;
    char buf[40];
    stb_format_battery(&mock, true, buf, sizeof(buf));
    assert(strcmp(buf, "50% 1h30m 1000W") == 0);

    mock.bat_watts = NAN;
    stb_format_battery(&mock, true, buf, sizeof(buf));
    assert(strcmp(buf, "50% 1h30m") == 0);

    mock.bat_watts = -25.0;
    stb_format_battery(&mock, true, buf, sizeof(buf));
    assert(strcmp(buf, "50% 1h30m") == 0);

    /* Brightness percentage calculation & clamping (v0.4.0) */
    assert(stb_brightness_pct(50, 0) == -1);
    assert(stb_brightness_pct(0, 0) == -1);
    assert(stb_brightness_pct(50, -100) == -1);
    assert(stb_brightness_pct(-10, 100) == 0);
    assert(stb_brightness_pct(0, 100) == 0);
    assert(stb_brightness_pct(150, 100) == 100);
    assert(stb_brightness_pct(100, 100) == 100);
    assert(stb_brightness_pct(50, 100) == 50);
    assert(stb_brightness_pct(75, 100) == 75);
    assert(stb_brightness_pct(1, 3) == 33);
    assert(stb_brightness_pct(2, 3) == 67);
    assert(stb_brightness_pct(48000, 96000) == 50);
    assert(stb_brightness_pct(LLONG_MAX, LLONG_MAX) == 100);

    /* v0.6.0: Physical-vs-virtual NIC and VPN interface classification */
    assert(stb_classify_net_iface(NULL, false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface(".", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("lo", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("veth1a2b3c", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("docker0", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("br-abcdef01", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("virbr0", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("podman0", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("cni-podman0", false) == STB_NET_IGNORED);
    assert(stb_classify_net_iface("zt12345678", false) == STB_NET_IGNORED);

    assert(stb_classify_net_iface("wg0", false) == STB_NET_VPN);
    assert(stb_classify_net_iface("tun0", false) == STB_NET_VPN);
    assert(stb_classify_net_iface("tap0", false) == STB_NET_VPN);
    assert(stb_classify_net_iface("tailscale0", false) == STB_NET_VPN);
    assert(stb_classify_net_iface("ppp0", false) == STB_NET_VPN);

    assert(stb_classify_net_iface("wlan0", true) == STB_NET_PHYSICAL);
    assert(stb_classify_net_iface("enp0s31f6", true) == STB_NET_PHYSICAL);
    assert(stb_classify_net_iface("eth0", true) == STB_NET_PHYSICAL);
    assert(stb_classify_net_iface("dummy0", false) == STB_NET_VIRTUAL);
    assert(stb_classify_net_iface("eth0", false) == STB_NET_VIRTUAL);

    /* Config show_* gating skips disabled /proc & /sys probes */
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    cfg.show_cpu = false;
    cfg.show_ram = false;
    cfg.show_net = false;
    cfg.show_battery = false;
    cfg.show_brightness = false;
    cfg.show_volume = false;
    struct stb_sysinfo gated;
    stb_sysinfo_init_cfg(&gated, &cfg);
    assert(gated.last_cpu_ms == 0);
    assert(gated.ram_total_gb == 0.0);
    assert(!gated.net_up && !gated.vpn_up && gated.net_iface[0] == '\0');
    assert(!gated.power_scanned && gated.last_bat_ms == 0);
    assert(!gated.bri_scanned && gated.last_bri_ms == 0 && gated.bri_max == 0);
    stb_sysinfo_destroy(&gated);
    stb_config_free(&cfg);

    printf("[PASS] wls-topbar CPU/battery/brightness/net safety guards & config show_* probe gating\n");
}

static void test_clock_and_status_file(void) {
    char out[80];

    /* v0.8.0: clock_format seconds splicing */
    stb_splice_clock_seconds("%a %b %e  %H:%M", out, sizeof(out));
    assert(strcmp(out, "%a %b %e  %H:%M:%S") == 0);

    stb_splice_clock_seconds("%I:%M %p", out, sizeof(out));
    assert(strcmp(out, "%I:%M:%S %p") == 0);

    stb_splice_clock_seconds("%Y-%m-%d %H:%M", out, sizeof(out));
    assert(strcmp(out, "%Y-%m-%d %H:%M:%S") == 0);

    stb_splice_clock_seconds("%H:%M:%S", out, sizeof(out));
    assert(strcmp(out, "%H:%M:%S") == 0);

    stb_splice_clock_seconds("%T", out, sizeof(out));
    assert(strcmp(out, "%T") == 0);

    stb_splice_clock_seconds("%a %R", out, sizeof(out));
    assert(strcmp(out, "%a %H:%M:%S") == 0);

    stb_splice_clock_seconds("%%H:%M %H:%M", out, sizeof(out));
    assert(strcmp(out, "%%H:%M %H:%M:%S") == 0);

    stb_splice_clock_seconds("", out, sizeof(out));
    assert(strcmp(out, "%a %b %e  %H:%M:%S") == 0);

    stb_splice_clock_seconds(NULL, out, sizeof(out));
    assert(strcmp(out, "%a %b %e  %H:%M:%S") == 0);

    /* v0.8.0: status_file first-line reading, \r\n strip, 64-byte cap & UTF-8 safety */
    const char *st_path = "/tmp/wls_topbar_status_test.txt";
    char st_buf[65] = { 0 };

    FILE *f = fopen(st_path, "w");
    assert(f);
    fprintf(f, "Focus 25m\r\nsecond line ignored\n");
    fclose(f);
    assert(stb_read_status_file(st_path, st_buf, sizeof(st_buf)));
    assert(strcmp(st_buf, "Focus 25m") == 0);
    /* Re-reading identical content returns false */
    assert(!stb_read_status_file(st_path, st_buf, sizeof(st_buf)));

    /* 62 ASCII chars + 3-byte UTF-8 Euro sign (0xE2 0x82 0xAC) -> split at byte 64 must trim back to 62 */
    f = fopen(st_path, "wb");
    assert(f);
    for (int i = 0; i < 62; i++) fputc('a', f);
    fputc(0xE2, f);
    fputc(0x82, f);
    fputc(0xAC, f);
    fputc('\n', f);
    fclose(f);
    assert(stb_read_status_file(st_path, st_buf, sizeof(st_buf)));
    assert(strlen(st_buf) == 62);

    /* 61 ASCII chars + 3-byte UTF-8 Euro sign fits completely in 64 bytes */
    f = fopen(st_path, "wb");
    assert(f);
    for (int i = 0; i < 61; i++) fputc('b', f);
    fputc(0xE2, f);
    fputc(0x82, f);
    fputc(0xAC, f);
    fclose(f);
    assert(stb_read_status_file(st_path, st_buf, sizeof(st_buf)));
    assert(strlen(st_buf) == 64);
    assert((unsigned char)st_buf[61] == 0xE2 &&
           (unsigned char)st_buf[62] == 0x82 &&
           (unsigned char)st_buf[63] == 0xAC);

    unlink(st_path);
    /* Missing file clears status cleanly */
    assert(stb_read_status_file(st_path, st_buf, sizeof(st_buf)));
    assert(st_buf[0] == '\0');
    assert(!stb_read_status_file(st_path, st_buf, sizeof(st_buf)));

    printf("[PASS] wls-topbar clock_format seconds splicing & UTF-8 safe status_file reader\n");
}

static void test_damage_union_x(void) {
    int x = -1, w = -1;

    /* Both spans empty -> false */
    assert(!stb_damage_union_x(10, 0, 20, 0, 2, 1920, &x, &w));
    assert(x == 0 && w == 0);
    assert(!stb_damage_union_x(10, -5, 20, -3, 2, 1920, &x, &w));

    /* Zero / negative max_w -> false */
    assert(!stb_damage_union_x(10, 50, 0, 0, 2, 0, &x, &w));
    assert(!stb_damage_union_x(10, 50, 0, 0, 2, -100, &x, &w));

    /* Single span (hover enter / leave or clock-only damage) with AA pad */
    assert(stb_damage_union_x(100, 60, 0, 0, 2, 1920, &x, &w));
    assert(x == 98 && w == 64);
    assert(stb_damage_union_x(0, 0, 880, 160, 2, 1920, &x, &w));
    assert(x == 878 && w == 164);

    /* Disjoint union (left -> right and right -> left) */
    assert(stb_damage_union_x(100, 50, 300, 80, 2, 1920, &x, &w));
    assert(x == 98 && w == 284); /* [98, 382) */
    assert(stb_damage_union_x(300, 80, 100, 50, 2, 1920, &x, &w));
    assert(x == 98 && w == 284);

    /* Overlapping spans */
    assert(stb_damage_union_x(100, 80, 140, 80, 0, 1920, &x, &w));
    assert(x == 100 && w == 120);

    /* Clamping at left (0) and right (max_w) boundaries */
    assert(stb_damage_union_x(1, 20, 0, 0, 4, 1920, &x, &w));
    assert(x == 0 && w == 25);
    assert(stb_damage_union_x(1900, 20, 0, 0, 4, 1920, &x, &w));
    assert(x == 1896 && w == 24);
    assert(stb_damage_union_x(-10, 30, 1910, 40, 2, 1920, &x, &w));
    assert(x == 0 && w == 1920);

    /* Completely out-of-bounds spans -> false */
    assert(!stb_damage_union_x(-100, 20, 0, 0, 2, 1920, &x, &w));
    assert(!stb_damage_union_x(2000, 50, 0, 0, 2, 1920, &x, &w));

    /* Negative pad treated as 0; INT_MAX/INT_MIN overflow-safe */
    assert(stb_damage_union_x(50, 30, 0, 0, -5, 1920, &x, &w));
    assert(x == 50 && w == 30);
    assert(stb_damage_union_x(INT_MAX - 5, 20, 10, 20, 4, 1920, &x, &w));
    assert(x == 6 && w == 1914);
    assert(stb_damage_union_x(INT_MIN + 2, 10, 0, 20, 4, 1920, &x, &w));
    assert(x == 0 && w == 24);

    printf("[PASS] wls-topbar horizontal dirty-rect union & clamping helper\n");
}

static void test_ipc_socketpair_and_security(void) {
    /* 1. Real AF_UNIX socketpair streaming + clean disconnect state clear */
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) == 0);
    struct stb_ipc ipc;
    stb_ipc_init(&ipc);
    ipc.fd = fds[0];
    ipc.state.connected = true;

    const char *msg =
        "{\"type\":\"state\",\"urgent\":false,\"kb_layout\":\"us\",\"workspace_index\":0,\"workspace_count\":1,"
        "\"focused\":{\"app_id\":\"wls-term\",\"title\":\"hello\",\"floating\":false,\"sticky\":false,\"maximized\":true,\"column\":0},"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"urgent\":false,\"columns\":1,\"focused_column\":0}]}\n";
    ssize_t wn = write(fds[1], msg, strlen(msg));
    assert(wn == (ssize_t)strlen(msg));
    assert(stb_ipc_poll_read(&ipc));
    assert(ipc.state.has_focused && ipc.state.focused_maximized);
    assert(strcmp(ipc.state.focused_title, "hello") == 0);

    /* Peer EOF clears state cleanly */
    close(fds[1]);
    assert(stb_ipc_poll_read(&ipc));
    assert(ipc.fd == -1);
    assert(!ipc.state.connected && !ipc.state.has_focused && ipc.state.focused_title[0] == '\0');

    /* 2. FIFO config rejection (non-blocking, no hang) & symlink status_file rejection */
    const char *fifo_p = "/tmp/wls_topbar_test_fifo.conf";
    unlink(fifo_p);
    assert(mkfifo(fifo_p, 0600) == 0);
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    assert(!stb_config_load_file(&cfg, fifo_p));
    stb_config_free(&cfg);
    unlink(fifo_p);

    const char *target_p = "/tmp/wls_topbar_status_tgt.txt";
    const char *link_p = "/tmp/wls_topbar_status_lnk.txt";
    unlink(link_p);
    unlink(target_p);
    FILE *tf = fopen(target_p, "w");
    assert(tf != NULL);
    fprintf(tf, "secret\n");
    fclose(tf);
    assert(symlink(target_p, link_p) == 0);
    char sbuf[65] = "init";
    (void)stb_read_status_file(link_p, sbuf, sizeof(sbuf));
    assert(sbuf[0] == '\0'); /* O_NOFOLLOW rejects symlink */
    unlink(link_p);
    unlink(target_p);

    /* 3. Tier 3: AF_NETLINK socket & dirty-strip zone rendering */
    struct stb_config ncfg;
    stb_config_init_defaults(&ncfg);
    ncfg.show_volume = false;
    ncfg.show_mic = false;
    struct stb_sysinfo nsi;
    stb_sysinfo_init_cfg(&nsi, &ncfg);
    int nlfd = stb_sysinfo_netlink_fd(&nsi);
    /* AF_NETLINK may succeed or be restricted in some containers; poll_netlink must handle both safely */
    if (nlfd >= 0) {
        (void)stb_sysinfo_poll_netlink(&nsi);
    }
    /* Sync netlink off/on (SIGHUP show_net toggle) */
    stb_sysinfo_sync_netlink(&nsi, false);
    assert(stb_sysinfo_netlink_fd(&nsi) == -1);
    stb_sysinfo_sync_netlink(&nsi, true);
    stb_sysinfo_destroy(&nsi);
    assert(stb_sysinfo_netlink_fd(&nsi) == -1);
    assert(!stb_sysinfo_poll_netlink(&nsi));

    /* Malformed \u escape in IPC JSON must not read past NUL terminator */
    struct stb_wm_state bad_u;
    memset(&bad_u, 0, sizeof(bad_u));
    assert(stb_ipc_parse_state_json("{\"type\":\"state\",\"focused\":{\"app_id\":\"x\",\"title\":\"hi\\u12\"}}", &bad_u));
    assert(bad_u.has_focused);
    assert(strcmp(bad_u.focused_app, "x") == 0);

    /* Dirty-strip zone rendering preserves hitboxes cleanly */
    struct stb_renderer *r = stb_renderer_create(&ncfg);
    assert(r != NULL);
    const int pw = 1280, ph = 30;
    uint32_t *px = calloc((size_t)pw * (size_t)ph, sizeof(uint32_t));
    assert(px != NULL);
    struct stb_wm_state wm;
    memset(&wm, 0, sizeof(wm));
    wm.connected = true;
    wm.has_focused = true;
    snprintf(wm.focused_app, sizeof(wm.focused_app), "wls-term");
    snprintf(wm.focused_title, sizeof(wm.focused_title), "shell");
    wm.ws_len = 2;
    wm.workspaces[0].index = 0; wm.workspaces[0].active = true; wm.workspaces[0].columns = 1;
    wm.workspaces[1].index = 1; wm.workspaces[1].active = false; wm.workspaces[1].columns = 1;
    struct stb_sysinfo rsi;
    memset(&rsi, 0, sizeof(rsi));
    rsi.cpu_pct = 20; rsi.cpu_tier = 0;
    rsi.ram_total_gb = 16.0; rsi.ram_used_gb = 4.2;
    rsi.net_up = true; rsi.net_wifi = true;
    struct stb_hitbox hits[STB_MAX_HITBOXES];
    int hit_count = 0;
    int rx0 = pw;
    stb_renderer_draw_zones(r, px, pw, ph, 1.0, &ncfg, &wm, &rsi, "12:00", false, true, -1,
                            STB_ZONE_ALL, 0, pw, &rx0, hits, &hit_count);
    assert(hit_count >= 5);
    assert(rx0 > pw / 2 && rx0 < pw);
    int full_hits = hit_count;
    int rx1 = pw;
    stb_renderer_draw_zones(r, px, pw, ph, 1.0, &ncfg, &wm, &rsi, "12:01", false, true, -1,
                            STB_ZONE_CENTER, hits[0].px0 - 8, hits[0].px1 + 8, &rx1, hits, &hit_count);
    assert(hit_count == full_hits);
    rsi.cpu_pct = 82; rsi.cpu_tier = 3;
    stb_renderer_draw_zones(r, px, pw, ph, 1.0, &ncfg, &wm, &rsi, "12:01", true, true, -1,
                            STB_ZONE_RIGHT, rx0 - 16, pw, &rx1, hits, &hit_count);
    assert(hit_count == full_hits);
    assert(rx1 > pw / 2 && rx1 < pw);
    free(px);
    stb_renderer_destroy(r);
    stb_config_free(&ncfg);

    printf("[PASS] wls-topbar socketpair IPC, AF_NETLINK, dirty-strip & FIFO/symlink security tests\n");
}

int main(void) {
    test_config_parser();
    test_ipc_json_parser();
    test_sysinfo_probes();
    test_sysinfo_safety_and_gating();
    test_clock_and_status_file();
    test_damage_union_x();
    test_ipc_socketpair_and_security();
    printf("All wls-topbar v%s tests passed!\n", WLS_TOPBAR_VERSION);
    return 0;
}
