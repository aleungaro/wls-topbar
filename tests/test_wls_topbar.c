#define _POSIX_C_SOURCE 200809L
#include "wls_topbar.h"
#include "ext-workspace-v1-client-protocol.h"

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static char g_tmp_dir[128];

static void make_tmp_path(char *buf, size_t cap, const char *name) {
    int n = snprintf(buf, cap, "%s/%s", g_tmp_dir, name);
    assert(n > 0 && (size_t)n < cap);
}

static void write_file_str(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    size_t len = strlen(content);
    assert(fwrite(content, 1, len, f) == len);
    fclose(f);
}

static void test_config_parser(void) {
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    assert(stb_config_load_file(&cfg, "config.conf"));
    assert(cfg.height == 30);
    assert(cfg.font_size == 13);
    assert(cfg.bg_color.r == 0x14 && cfg.bg_color.g == 0x17 &&
           cfg.bg_color.b == 0x1E && cfg.bg_color.a == 0xE8);
    assert(cfg.border_color.r == 0x2C && cfg.border_color.g == 0x34 &&
           cfg.border_color.b == 0x44 && cfg.border_color.a == 0xFF);
    assert(cfg.fg_color.r == 0xDC && cfg.fg_color.g == 0xE3 &&
           cfg.fg_color.b == 0xF0 && cfg.fg_color.a == 0xFF);
    assert(cfg.muted_color.r == 0x7A && cfg.muted_color.g == 0x85 &&
           cfg.muted_color.b == 0x99 && cfg.muted_color.a == 0xFF);
    assert(cfg.accent_color.r == 0x7F && cfg.accent_color.g == 0xC8);
    assert(cfg.show_title && cfg.show_workspaces && cfg.show_cpu && cfg.show_ram);
    assert(cfg.show_brightness);
    assert(cfg.show_mic);
    assert(cfg.use_ipc);
    assert(!cfg.show_kb_layout);
    assert(!cfg.show_output);
    assert(cfg.output == NULL);
    assert(cfg.status_file == NULL);
    assert(cfg.on_click_wifi == NULL && cfg.on_click_cpu == NULL &&
           cfg.on_click_ram == NULL && cfg.on_click_battery == NULL &&
           cfg.on_click_clock == NULL && cfg.on_click_volume == NULL &&
           cfg.on_click_brightness == NULL && cfg.on_click_kb_layout == NULL &&
           cfg.on_click_status == NULL);

    /* v0.3.0..v0.8.0: show_kb_layout, show_brightness, show_mic, status_file, output & on_click_* hooks */
    char v04[256];
    make_tmp_path(v04, sizeof(v04), "v04.conf");
    FILE *fv = fopen(v04, "w");
    assert(fv);
    fprintf(fv,
            "ipc = false\n"
            "show_kb_layout = true\n"
            "show_brightness = false\n"
            "show_mic = false\n"
            "output = DP-1\n"
            "status_file = %s/status.txt\n"
            "on_click_wifi = nm-connection-editor\n"
            "on_click_cpu = foot -e btop\n"
            "on_click_ram = foot -e htop\n"
            "on_click_battery = foot -e powertop\n"
            "on_click_clock = gsimplecal\n"
            "on_click_volume = pavucontrol\n"
            "on_click_brightness = brightnessctl set 50%%\n"
            "on_click_kb_layout = wls-wm-msg action switch-kb-layout\n"
            "on_click_status = notify-send status\n", g_tmp_dir);
    fclose(fv);
    assert(stb_config_load_file(&cfg, v04));
    assert(!cfg.use_ipc);
    assert(cfg.show_kb_layout);
    assert(!cfg.show_brightness);
    assert(!cfg.show_mic);
    assert(cfg.output && strcmp(cfg.output, "DP-1") == 0);
    char expected_status[256];
    make_tmp_path(expected_status, sizeof(expected_status), "status.txt");
    assert(cfg.status_file && strcmp(cfg.status_file, expected_status) == 0);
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
    char v04_auto[256];
    make_tmp_path(v04_auto, sizeof(v04_auto), "v04_auto.conf");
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

    char bad[256];
    make_tmp_path(bad, sizeof(bad), "bad.conf");
    FILE *f = fopen(bad, "w");
    assert(f);
    fprintf(f, "height = 5\n");
    fclose(f);
    assert(!stb_config_load_file(&cfg, bad));
    assert(cfg.height == 30); /* Transactional rollback preserved previous config */

    /* strtol rejects trailing garbage & non-numeric integers */
    write_file_str(bad, "height = 30px\n");
    assert(!stb_config_load_file(&cfg, bad));
    assert(cfg.height == 30);

    write_file_str(bad, "font_size = 99\n");
    assert(!stb_config_load_file(&cfg, bad));
    assert(cfg.font_size == 13);

    write_file_str(bad, "cpu_interval = abc\n");
    assert(!stb_config_load_file(&cfg, bad));
    assert(cfg.cpu_interval == 5);

    write_file_str(bad, "bg_color = #GGGGGG\n");
    assert(!stb_config_load_file(&cfg, bad));

    write_file_str(bad, "missing_equals_line\n");
    assert(!stb_config_load_file(&cfg, bad));

    write_file_str(bad, "unknown_option = 123\n");
    assert(!stb_config_load_file(&cfg, bad));

    /* Overlong line (>511 bytes) rejected transactionally instead of splitting comments */
    {
        char big_line[600];
        big_line[0] = '#';
        memset(big_line + 1, 'A', sizeof(big_line) - 2);
        big_line[sizeof(big_line) - 1] = '\0';
        write_file_str(bad, big_line);
        assert(!stb_config_load_file(&cfg, bad));
    }

    /* Unified booleans: on/off/yes/no/true/false/1/0 (case-insensitive) + show_output */
    write_file_str(bad,
            "show_title = ON\n"
            "show_cpu = Off\n"
            "show_ram = YES\n"
            "show_net = No\n"
            "show_output = on\n"
            "ipc = 0\n");
    assert(stb_config_load_file(&cfg, bad));
    assert(cfg.show_title && !cfg.show_cpu && cfg.show_ram && !cfg.show_net);
    assert(cfg.show_output && !cfg.use_ipc);

    /* Invalid boolean rejected transactionally */
    write_file_str(bad, "show_output = maybe\n");
    assert(!stb_config_load_file(&cfg, bad));
    assert(cfg.show_output);
    unlink(bad);

    /* WLS_TOPBAR_LOG level parsing */
    setenv("WLS_TOPBAR_LOG", "error", 1);
    stb_log_init();
    assert(stb_log_get_level() == STB_LOG_ERROR);
    setenv("WLS_TOPBAR_LOG", "WARN", 1);
    stb_log_init();
    assert(stb_log_get_level() == STB_LOG_WARN);
    setenv("WLS_TOPBAR_LOG", "debug", 1);
    stb_log_init();
    assert(stb_log_get_level() == STB_LOG_DEBUG);
    unsetenv("WLS_TOPBAR_LOG");
    stb_log_init();
    assert(stb_log_get_level() == STB_LOG_INFO);

    /* v0.5.0: $WLS_TOPBAR_CONFIG takes precedence over $SCROLLTB_CONFIG fallback */
    char env_new[256], env_old[256];
    make_tmp_path(env_new, sizeof(env_new), "env_new.conf");
    make_tmp_path(env_old, sizeof(env_old), "env_old.conf");
    write_file_str(env_new, "height = 34\n");
    write_file_str(env_old, "height = 38\n");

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
    assert(st.connected && st.overview && !st.fullscreen && !st.locked);
    assert(st.has_output_info && st.output_width == 3840 && st.output_height == 2160 &&
           st.output_scale_100 == 150 && st.output_hz == 120);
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

    /* Wave 1: locked, output.name, and top-level output_name/scale fallbacks */
    const char *out_obj =
        "{\"type\":\"state\",\"locked\":true,"
        "\"output\":{\"name\":\"DP-2\",\"width\":2560,\"height\":1440,\"scale\":1.25,\"hz\":144,\"drm\":true},"
        "\"output_name\":\"DP-2\",\"scale\":1.25,"
        "\"workspace_index\":0,\"workspace_count\":1,"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"columns\":1,\"focused_column\":0}]}";
    assert(stb_ipc_parse_state_json(out_obj, &st));
    assert(st.locked && st.has_output_info);
    assert(strcmp(st.output_name, "DP-2") == 0);
    assert(st.output_width == 2560 && st.output_height == 1440 && st.output_scale_100 == 125 && st.output_hz == 144);

    const char *out_top =
        "{\"type\":\"state\",\"locked\":false,\"output_name\":\"eDP-1\",\"scale\":2.0,"
        "\"workspace_index\":0,\"workspace_count\":1,"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"columns\":1,\"focused_column\":0}]}";
    assert(stb_ipc_parse_state_json(out_top, &st));
    assert(!st.locked && st.has_output_info);
    assert(strcmp(st.output_name, "eDP-1") == 0 && st.output_scale_100 == 200);

    printf("[PASS] wls-topbar NDJSON IPC state parser, kb_layout, urgent, output/scale & unescaping\n");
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
    char st_path[256];
    make_tmp_path(st_path, sizeof(st_path), "status_test.txt");
    char st_buf[65] = { 0 };

    FILE *f = fopen(st_path, "w");
    assert(f);
    fprintf(f, "Focus 25m\r\nsecond line ignored\n");
    fclose(f);
    assert(stb_read_status_file(st_path, st_buf, sizeof(st_buf)));
    assert(strcmp(st_buf, "Focus 25m") == 0);
    /* Re-reading identical content returns false */
    assert(!stb_read_status_file(st_path, st_buf, sizeof(st_buf)));

    /* ASCII control chars (\x1b, \x07, \t, \x7f) stripped cleanly for defense-in-depth */
    write_file_str(st_path, "A\x1b" "[31mB\x07\tC\x7f" "D\n");
    assert(stb_read_status_file(st_path, st_buf, sizeof(st_buf)));
    assert(strcmp(st_buf, "A[31mBCD") == 0);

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
    char fifo_p[256];
    make_tmp_path(fifo_p, sizeof(fifo_p), "test_fifo.conf");
    unlink(fifo_p);
    assert(mkfifo(fifo_p, 0600) == 0);
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    assert(!stb_config_load_file(&cfg, fifo_p));
    stb_config_free(&cfg);
    unlink(fifo_p);

    char target_p[256], link_p[256];
    make_tmp_path(target_p, sizeof(target_p), "status_tgt.txt");
    make_tmp_path(link_p, sizeof(link_p), "status_lnk.txt");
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

static void test_wave1_resilience_and_narrow_layout(void) {
    /* 1. Stale .sock skipping in scan_socket_dir(): dead socket must not shadow a live one */
    char dir_tmpl[] = "/tmp/wls_topbar_socktest_XXXXXX";
    char *sdir = mkdtemp(dir_tmpl);
    assert(sdir != NULL);

    char stale_sock[96], live_sock[96];
    snprintf(stale_sock, sizeof(stale_sock), "%s/wls-wm-aaa-stale.sock", sdir);
    snprintf(live_sock, sizeof(live_sock), "%s/wls-wm-zzz-live.sock", sdir);

    int s_dead = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(s_dead >= 0);
    struct sockaddr_un ua;
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    assert(strlen(stale_sock) < sizeof(ua.sun_path));
    memcpy(ua.sun_path, stale_sock, strlen(stale_sock) + 1);
    assert(bind(s_dead, (struct sockaddr *)&ua, sizeof(ua)) == 0);
    close(s_dead); /* Unlistening stale socket file left on disk */

    int s_live = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    assert(s_live >= 0);
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    assert(strlen(live_sock) < sizeof(ua.sun_path));
    memcpy(ua.sun_path, live_sock, strlen(live_sock) + 1);
    assert(bind(s_live, (struct sockaddr *)&ua, sizeof(ua)) == 0);
    assert(listen(s_live, 4) == 0);

    const char *old_xdg = getenv("XDG_RUNTIME_DIR");
    char saved_xdg[256] = { 0 };
    if (old_xdg) snprintf(saved_xdg, sizeof(saved_xdg), "%s", old_xdg);
    setenv("XDG_RUNTIME_DIR", sdir, 1);
    unsetenv("WLS_WM_SOCKET");
    unsetenv("SCROLLWM_SOCKET");
    unsetenv("WAYLAND_DISPLAY");

    struct stb_ipc ipc;
    stb_ipc_init(&ipc);
    assert(stb_ipc_connect(&ipc, NULL));
    assert(strcmp(ipc.sock_path, live_sock) == 0);
    stb_ipc_disconnect(&ipc);

    if (saved_xdg[0] != '\0') setenv("XDG_RUNTIME_DIR", saved_xdg, 1);
    else unsetenv("XDG_RUNTIME_DIR");
    close(s_live);
    unlink(stale_sock);
    unlink(live_sock);
    rmdir(sdir);

    /* 2. IPC poll_read 64-line cap + stb_ipc_has_pending() drain */
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) == 0);
    stb_ipc_init(&ipc);
    ipc.fd = fds[0];
    ipc.state.connected = true;
    for (int i = 0; i < 80; i++) {
        char line[96];
        int ln = snprintf(line, sizeof(line),
                          "{\"type\":\"state\",\"workspace_index\":%d,\"workspace_count\":80}\n", i);
        assert(ln > 0 && write(fds[1], line, (size_t)ln) == ln);
    }
    assert(stb_ipc_poll_read(&ipc));
    assert(ipc.state.workspace_index == 63);
    assert(stb_ipc_has_pending(&ipc));
    assert(stb_ipc_poll_read(&ipc));
    assert(ipc.state.workspace_index == 79);
    assert(!stb_ipc_has_pending(&ipc));
    stb_ipc_disconnect(&ipc);
    close(fds[1]);

    /* 3. Trailing-edge AF_NETLINK net_dirty & bounded timeout (<= 100ms, -1 when clean) */
    struct stb_sysinfo nsi;
    memset(&nsi, 0, sizeof(nsi));
    nsi.vol_fd = -1; nsi.vol_pid = -1;
    nsi.bri_fd = -1; nsi.bri_pid = -1;
    nsi.netlink_fd = -1;
    assert(stb_sysinfo_next_timeout_ms(&nsi) == -1);
    nsi.net_dirty = true;
    nsi.last_net_ms = stb_monotonic_ms();
    int t_ms = stb_sysinfo_next_timeout_ms(&nsi);
    assert(t_ms >= 0 && t_ms <= 100);
    nsi.last_net_ms = (nsi.last_net_ms > 200u) ? (nsi.last_net_ms - 200u) : 1u;
    assert(stb_sysinfo_next_timeout_ms(&nsi) == 0);
    (void)stb_sysinfo_flush_netlink(&nsi);
    assert(!nsi.net_dirty);
    assert(stb_sysinfo_next_timeout_ms(&nsi) == -1);

    /* 4. Narrow-bar badge priority (PiP + status_file prioritized over RAM/CPU) & standalone hitbox suppression */
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    cfg.show_output = true;
    cfg.show_kb_layout = true;
    cfg.on_click_status = strdup("notify-send ok");
    struct stb_renderer *r = stb_renderer_create(&cfg);
    assert(r != NULL);

    const int nw = 640, nh = 30;
    uint32_t *px = calloc((size_t)nw * (size_t)nh, sizeof(uint32_t));
    assert(px != NULL);

    struct stb_wm_state wm;
    memset(&wm, 0, sizeof(wm));
    wm.connected = true;
    wm.has_focused = true;
    wm.focused_sticky = true; /* PiP badge */
    wm.has_output_info = true;
    snprintf(wm.output_name, sizeof(wm.output_name), "DP-1");
    wm.output_scale_100 = 150;
    snprintf(wm.focused_app, sizeof(wm.focused_app), "firefox");
    snprintf(wm.kb_layout, sizeof(wm.kb_layout), "us");
    wm.ws_len = 2;
    wm.workspaces[0].index = 0; wm.workspaces[0].active = true; wm.workspaces[0].columns = 1;
    wm.workspaces[1].index = 1; wm.workspaces[1].active = false; wm.workspaces[1].columns = 1;

    struct stb_sysinfo rsi;
    memset(&rsi, 0, sizeof(rsi));
    rsi.cpu_pct = 42; rsi.cpu_tier = 1;
    rsi.ram_total_gb = 32.0; rsi.ram_used_gb = 12.4;
    rsi.net_up = true; rsi.net_wifi = true; rsi.vpn_up = true;
    rsi.has_battery = true; rsi.bat_pct = 75; rsi.bat_minutes = 180; rsi.bat_watts = 14.0;
    rsi.has_volume = true; rsi.vol_pct = 80;
    rsi.has_brightness = true; rsi.brightness_pct = 70;
    snprintf(rsi.status_text, sizeof(rsi.status_text), "Focus 25m");

    struct stb_hitbox hits[STB_MAX_HITBOXES];
    int hcnt = 0;
    stb_renderer_draw(r, px, nw, nh, 1.0, &cfg, &wm, &rsi, "Sat Dec 27  12:00",
                      true, true, -1, hits, &hcnt);
    bool saw_status = false;
    bool saw_brand = false;
    bool saw_title = false;
    for (int i = 0; i < hcnt; i++) {
        if (hits[i].kind == STB_HIT_STATUS) saw_status = true;
        if (hits[i].kind == STB_HIT_BRAND) saw_brand = true;
        if (hits[i].kind == STB_HIT_TITLE) saw_title = true;
    }
    assert(saw_status); /* Status pill prioritized ahead of low-priority telemetry on 640px */
    assert(saw_brand && saw_title);

    /* Standalone mode (ext-workspace/foreign-toplevel without IPC) suppresses dead BRAND/TITLE hitboxes */
    wm.standalone = true;
    hcnt = 0;
    stb_renderer_draw(r, px, nw, nh, 1.0, &cfg, &wm, &rsi, "12:00",
                      false, false, -1, hits, &hcnt);
    bool saw_ws = false;
    saw_brand = false;
    saw_title = false;
    for (int i = 0; i < hcnt; i++) {
        if (hits[i].kind == STB_HIT_WORKSPACE) saw_ws = true;
        if (hits[i].kind == STB_HIT_BRAND) saw_brand = true;
        if (hits[i].kind == STB_HIT_TITLE) saw_title = true;
    }
    assert(saw_ws);
    assert(!saw_brand && !saw_title);

    free(px);
    stb_renderer_destroy(r);
    stb_config_free(&cfg);

    printf("[PASS] wls-topbar Wave 1 stale-socket skip, IPC 64-line cap, net_dirty, narrow priority & standalone hitboxes\n");
}

static int g_wl_wm_changes = 0;

static void on_test_wl_wm_change(void *userdata) {
    (void)userdata;
    g_wl_wm_changes++;
}

static void test_wl_wm_standalone_state(void) {
    g_wl_wm_changes = 0;
    struct stb_wl_wm *wm = stb_wl_wm_create(on_test_wl_wm_change, NULL);
    assert(wm != NULL);

    /* Bounds & NULL safety before any manager is bound */
    assert(!stb_wl_wm_activate_workspace(NULL, 0));
    assert(!stb_wl_wm_activate_workspace(wm, -1));
    assert(!stb_wl_wm_activate_workspace(wm, 0));

    /* Numeric name sorting, HIDDEN filtering, active/urgent tracking, control-char sanitization */
    stb_wl_wm_test_set_ws(wm, 0, "3", EXT_WORKSPACE_HANDLE_V1_STATE_URGENT, false, 0);
    stb_wl_wm_test_set_ws(wm, 1, "1", 0, false, 0);
    stb_wl_wm_test_set_ws(wm, 2, "2", EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE, false, 0);
    stb_wl_wm_test_set_ws(wm, 3, "99", EXT_WORKSPACE_HANDLE_V1_STATE_HIDDEN, false, 0);
    stb_wl_wm_test_set_toplevel(wm, 0, "org.test.\x01\x1F" "App", "Hello\x07\x7F" "World", true, true, false);
    stb_wl_wm_test_rebuild(wm);

    const struct stb_wm_state *st = stb_wl_wm_state(wm);
    assert(st != NULL && st->connected && st->standalone);
    assert(st->ws_len == 3 && st->workspace_count == 3);
    assert(st->workspace_index == 1); /* "2" sorted to position 1 */
    assert(!st->workspaces[0].active && st->workspaces[1].active && !st->workspaces[2].active);
    assert(st->workspaces[2].urgent && st->has_urgent);
    assert(st->has_focused && st->focused_maximized && !st->fullscreen);
    assert(strcmp(st->focused_app, "org.test.App") == 0);
    assert(strcmp(st->focused_title, "HelloWorld") == 0);
    assert(g_wl_wm_changes == 1);

    /* Identical rebuild must not fire duplicate on_change */
    stb_wl_wm_test_rebuild(wm);
    assert(g_wl_wm_changes == 1);

    /* Coordinate-based sorting takes precedence over numeric names */
    stb_wl_wm_test_set_ws(wm, 0, "1", 0, true, 300);
    stb_wl_wm_test_set_ws(wm, 1, "2", EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE, true, 100);
    stb_wl_wm_test_set_ws(wm, 2, NULL, 0, false, 0);
    stb_wl_wm_test_set_toplevel(wm, 0, "term", "vim", true, false, true);
    stb_wl_wm_test_rebuild(wm);
    assert(st->ws_len == 2);
    assert(st->workspace_index == 0); /* coord_x 100 sorted before 300 */
    assert(st->workspaces[0].active && !st->workspaces[1].active);
    assert(!st->has_urgent && !st->focused_maximized && st->fullscreen);
    assert(g_wl_wm_changes == 2);

    stb_wl_wm_destroy(wm);
    stb_wl_wm_destroy(NULL);
    printf("[PASS] wls-topbar standalone wl_wm state tracking, sorting & control-char sanitization\n");
}

static void test_theme_include_and_multi_output(void) {
    /* 1. Shared theme = <path> with #RRGGBB (0xE8 bg alpha, 0xFF others), #RRGGBBAA, ~/ expansion, overrides, & depth-1 error */
    char theme_p[256], theme_aa[256], theme_nested[256], theme_bad[256], cfg_p[256];
    make_tmp_path(theme_p, sizeof(theme_p), "theme.conf");
    make_tmp_path(theme_aa, sizeof(theme_aa), "theme_aa.conf");
    make_tmp_path(theme_nested, sizeof(theme_nested), "theme_nested.conf");
    make_tmp_path(theme_bad, sizeof(theme_bad), "theme_bad.conf");
    make_tmp_path(cfg_p, sizeof(cfg_p), "with_theme.conf");

    write_file_str(theme_p,
        "# Shared wls suite theme\n"
        "bg = #1E222A\n"
        "fg = #E5E9F0\n"
        "accent = #88C0D0\n"
        "muted = #6C7A89\n"
        "border = #3B4252\n");

    char cfg_body[512];
    snprintf(cfg_body, sizeof(cfg_body),
             "theme = %s\n"
             "accent_color = #FF8800FF\n", theme_p);
    write_file_str(cfg_p, cfg_body);

    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    assert(stb_config_load_file(&cfg, cfg_p));
    assert(cfg.bg_color.r == 0x1E && cfg.bg_color.g == 0x22 &&
           cfg.bg_color.b == 0x2A && cfg.bg_color.a == 0xE8); /* Preserves E8 alpha */
    assert(cfg.fg_color.r == 0xE5 && cfg.fg_color.g == 0xE9 &&
           cfg.fg_color.b == 0xF0 && cfg.fg_color.a == 0xFF);
    assert(cfg.muted_color.r == 0x6C && cfg.muted_color.g == 0x7A &&
           cfg.muted_color.b == 0x89 && cfg.muted_color.a == 0xFF);
    assert(cfg.border_color.r == 0x3B && cfg.border_color.g == 0x42 &&
           cfg.border_color.b == 0x52 && cfg.border_color.a == 0xFF);
    /* Explicit key after theme = ... overrides theme token */
    assert(cfg.accent_color.r == 0xFF && cfg.accent_color.g == 0x88 &&
           cfg.accent_color.b == 0x00 && cfg.accent_color.a == 0xFF);

    /* Explicit #RRGGBBAA in theme file honors alpha + ~/ expansion */
    write_file_str(theme_aa, "bg = #102030C0\nfg = #AABBCCDD\n");
    const char *old_home = getenv("HOME");
    char saved_home[256] = { 0 };
    if (old_home) snprintf(saved_home, sizeof(saved_home), "%s", old_home);
    setenv("HOME", g_tmp_dir, 1);
    write_file_str(cfg_p, "theme = ~/theme_aa.conf\n");
    assert(stb_config_load_file(&cfg, cfg_p));
    assert(cfg.bg_color.r == 0x10 && cfg.bg_color.a == 0xC0);
    assert(cfg.fg_color.r == 0xAA && cfg.fg_color.a == 0xDD);
    if (saved_home[0] != '\0') setenv("HOME", saved_home, 1);
    else unsetenv("HOME");

    /* Nested theme include (depth > 1), invalid theme hex, and missing theme fail transactionally */
    snprintf(cfg_body, sizeof(cfg_body), "theme = %s\n", theme_p);
    write_file_str(theme_nested, cfg_body);
    snprintf(cfg_body, sizeof(cfg_body), "theme = %s\n", theme_nested);
    write_file_str(cfg_p, cfg_body);
    assert(!stb_config_load_file(&cfg, cfg_p));
    assert(cfg.bg_color.r == 0x10 && cfg.bg_color.a == 0xC0); /* Rollback preserved */

    write_file_str(theme_bad, "bg = #NOTHEX\n");
    snprintf(cfg_body, sizeof(cfg_body), "theme = %s\n", theme_bad);
    write_file_str(cfg_p, cfg_body);
    assert(!stb_config_load_file(&cfg, cfg_p));

    write_file_str(cfg_p, "theme = /nonexistent/wls_theme_missing.conf\n");
    assert(!stb_config_load_file(&cfg, cfg_p));

    unlink(theme_p);
    unlink(theme_aa);
    unlink(theme_nested);
    unlink(theme_bad);
    unlink(cfg_p);

    /* 2. Multi-monitor "outputs" IPC JSON parsing + per-output filtering + rendering */
    const char *multi_json =
        "{\"type\":\"state\",\"output\":{\"name\":\"DP-1\",\"width\":3840,\"height\":2160,\"scale\":1.50,\"hz\":120,\"drm\":true},"
        "\"output_name\":\"DP-1\",\"scale\":1.50,\"locked\":false,"
        "\"outputs\":["
        "{\"name\":\"DP-1\",\"active\":true,\"active_workspace\":1,\"scale\":1.50,\"width\":3840,\"height\":2160,\"x\":0,\"y\":0},"
        "{\"name\":\"HDMI-A-1\",\"active\":false,\"active_workspace\":0,\"scale\":1.00,\"width\":1920,\"height\":1080,\"x\":-1920,\"y\":0}],"
        "\"workspace_index\":1,\"workspace_count\":2,"
        "\"focused\":{\"app_id\":\"wls-term\",\"title\":\"shell\",\"floating\":false,\"sticky\":false,\"maximized\":false,\"column\":0},"
        "\"workspaces\":["
        "{\"index\":0,\"active\":false,\"columns\":2,\"focused_column\":0},"
        "{\"index\":1,\"active\":true,\"columns\":1,\"focused_column\":0}]}";

    struct stb_wm_state global_st;
    memset(&global_st, 0, sizeof(global_st));
    assert(stb_ipc_parse_state_json(multi_json, &global_st));
    assert(global_st.output_len == 2);
    assert(strcmp(global_st.outputs[0].name, "DP-1") == 0 && global_st.outputs[0].active &&
           global_st.outputs[0].active_workspace == 1 && global_st.outputs[0].scale_100 == 150);
    assert(strcmp(global_st.outputs[1].name, "HDMI-A-1") == 0 && !global_st.outputs[1].active &&
           global_st.outputs[1].active_workspace == 0 && global_st.outputs[1].scale_100 == 100 &&
           global_st.outputs[1].x == -1920);

    struct stb_wm_state dp1_st, hdmi_st, fallback_st;
    stb_wm_state_for_output(&global_st, "DP-1", &dp1_st);
    assert(!dp1_st.output_unfocused);
    assert(dp1_st.workspace_index == 1 && !dp1_st.workspaces[0].active && dp1_st.workspaces[1].active);
    assert(strcmp(dp1_st.output_name, "DP-1") == 0 && dp1_st.output_scale_100 == 150);

    stb_wm_state_for_output(&global_st, "HDMI-A-1", &hdmi_st);
    assert(hdmi_st.output_unfocused);
    assert(hdmi_st.workspace_index == 0 && hdmi_st.workspaces[0].active && !hdmi_st.workspaces[1].active);
    assert(strcmp(hdmi_st.output_name, "HDMI-A-1") == 0 && hdmi_st.output_scale_100 == 100);

    /* Unknown output falls back cleanly to global state */
    stb_wm_state_for_output(&global_st, "eDP-1", &fallback_st);
    assert(!fallback_st.output_unfocused && fallback_st.workspace_index == 1);

    /* Unnamed outputs[] entries must not pollute subsequent slots or defeat memcmp dedup */
    const char *unnamed_out_json =
        "{\"type\":\"state\",\"outputs\":["
        "{\"active\":true,\"active_workspace\":3,\"width\":999,\"scale\":2.0},"
        "{\"name\":\"DP-1\",\"active\":false},"
        "{\"active\":true,\"width\":888}],\"workspace_index\":0,\"workspace_count\":1}";
    struct stb_wm_state clean_st;
    memset(&clean_st, 0, sizeof(clean_st));
    assert(stb_ipc_parse_state_json(unnamed_out_json, &clean_st));
    assert(clean_st.output_len == 1);
    assert(strcmp(clean_st.outputs[0].name, "DP-1") == 0);
    assert(!clean_st.outputs[0].active && clean_st.outputs[0].active_workspace == -1 &&
           clean_st.outputs[0].width == 0 && clean_st.outputs[0].scale_100 == 0);
    assert(clean_st.outputs[1].width == 0 && !clean_st.outputs[1].active);
    /* Re-parsing equivalent JSON without trailing unnamed garbage must compare equal (false) */
    const char *clean_equiv_json =
        "{\"type\":\"state\",\"outputs\":[{\"name\":\"DP-1\",\"active\":false}],"
        "\"workspace_index\":0,\"workspace_count\":1}";
    assert(!stb_ipc_parse_state_json(clean_equiv_json, &clean_st));

    /* Render both focused and unfocused multi-output bars and confirm distinct visuals */
    cfg.show_output = true;
    struct stb_renderer *r = stb_renderer_create(&cfg);
    assert(r != NULL);
    const int pw = 1280, ph = 30;
    uint32_t *px1 = calloc((size_t)pw * (size_t)ph, sizeof(uint32_t));
    uint32_t *px2 = calloc((size_t)pw * (size_t)ph, sizeof(uint32_t));
    assert(px1 && px2);
    struct stb_sysinfo si;
    memset(&si, 0, sizeof(si));
    int hc1 = 0, hc2 = 0;
    struct stb_hitbox h1[STB_MAX_HITBOXES], h2[STB_MAX_HITBOXES];
    stb_renderer_draw(r, px1, pw, ph, 1.0, &cfg, &dp1_st, &si, "12:00", false, false, -1, h1, &hc1);
    stb_renderer_draw(r, px2, pw, ph, 1.0, &cfg, &hdmi_st, &si, "12:00", false, false, -1, h2, &hc2);
    assert(hc1 >= 4 && hc2 >= 4);
    assert(memcmp(px1, px2, (size_t)pw * (size_t)ph * sizeof(uint32_t)) != 0);

    free(px1);
    free(px2);
    stb_renderer_destroy(r);
    stb_config_free(&cfg);
    printf("[PASS] wls-topbar shared theme include, override precedence & multi-output per-output rendering\n");
}

static void wait_wpctl_done(struct stb_sysinfo *si) {
    for (int tries = 0; tries < 50 && (si->vol_pid > 0 || si->vol_fd >= 0); tries++) {
        if (si->vol_fd >= 0) {
            struct pollfd p = { .fd = si->vol_fd, .events = POLLIN };
            (void)poll(&p, 1, 50);
        } else {
            struct pollfd p = { .fd = -1, .events = 0 };
            (void)poll(&p, 0, 10);
        }
        (void)stb_sysinfo_poll_volume(si);
    }
    assert(si->vol_pid <= 0 && si->vol_fd < 0);
}

static void test_ipc_edge_cases_and_async_wpctl(void) {
    /* 1. Fragmented IPC read across multiple recv() calls */
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) == 0);
    struct stb_ipc ipc;
    stb_ipc_init(&ipc);
    ipc.fd = fds[0];
    ipc.state.connected = true;

    const char *p1 = "{\"type\":\"state\",\"workspace_index\":";
    const char *p2 = "2,\"workspace_count\":4,\"focused\":{\"app_id\":\"foot\",";
    const char *p3 = "\"title\":\"frag\"}}\n";
    assert(write(fds[1], p1, strlen(p1)) == (ssize_t)strlen(p1));
    assert(!stb_ipc_poll_read(&ipc));
    assert(write(fds[1], p2, strlen(p2)) == (ssize_t)strlen(p2));
    assert(!stb_ipc_poll_read(&ipc));
    assert(write(fds[1], p3, strlen(p3)) == (ssize_t)strlen(p3));
    assert(stb_ipc_poll_read(&ipc));
    assert(ipc.state.workspace_index == 2 && strcmp(ipc.state.focused_title, "frag") == 0);

    /* 2. Oversized IPC line (>8192B) triggers discard_line cleanly and recovers on next valid line */
    char junk[9000];
    memset(junk, 'x', sizeof(junk) - 1);
    junk[sizeof(junk) - 1] = '\n';
    size_t sent = 0;
    while (sent < sizeof(junk)) {
        ssize_t w = write(fds[1], junk + sent, sizeof(junk) - sent);
        if (w > 0) {
            sent += (size_t)w;
        }
        (void)stb_ipc_poll_read(&ipc);
    }
    const char *after = "{\"type\":\"state\",\"workspace_index\":3,\"workspace_count\":4}\n";
    assert(write(fds[1], after, strlen(after)) == (ssize_t)strlen(after));
    assert(stb_ipc_poll_read(&ipc));
    assert(ipc.state.workspace_index == 3 && !ipc.discard_line);

    /* 3. stb_ipc_send_action() disconnect detection when peer closes */
    close(fds[1]);
    assert(!stb_ipc_send_action(&ipc, "toggle-overview"));
    assert(ipc.fd == -1 && !ipc.state.connected);

    /* 4. Real async wpctl pipe probe + error/empty/127 clearing has_volume = false */
    char bin_dir[200], fake_wpctl[256];
    make_tmp_path(bin_dir, sizeof(bin_dir), "bin");
    assert(mkdir(bin_dir, 0755) == 0);
    int wn = snprintf(fake_wpctl, sizeof(fake_wpctl), "%s/wpctl", bin_dir);
    assert(wn > 0 && (size_t)wn < sizeof(fake_wpctl));

    const char *old_path = getenv("PATH");
    char saved_path[2048] = { 0 };
    if (old_path) snprintf(saved_path, sizeof(saved_path), "%s", old_path);
    char new_path[2304];
    snprintf(new_path, sizeof(new_path), "%s:%s", bin_dir, saved_path);
    setenv("PATH", new_path, 1);

    struct stb_sysinfo si;
    memset(&si, 0, sizeof(si));
    si.vol_fd = -1; si.vol_pid = -1;
    si.bri_fd = -1; si.bri_pid = -1;
    si.netlink_fd = -1;

    /* Valid volume */
    write_file_str(fake_wpctl, "#!/bin/sh\nprintf 'Volume: 0.65\\n'\n");
    assert(chmod(fake_wpctl, 0755) == 0);
    stb_sysinfo_probe_volume_async(&si);
    wait_wpctl_done(&si);
    assert(si.has_volume && si.vol_pct == 65 && !si.vol_muted);

    /* Non-zero exit clears has_volume = false */
    write_file_str(fake_wpctl, "#!/bin/sh\nexit 1\n");
    assert(chmod(fake_wpctl, 0755) == 0);
    stb_sysinfo_probe_volume_async(&si);
    wait_wpctl_done(&si);
    assert(!si.has_volume && si.vol_pct == 0);

    /* Muted volume */
    write_file_str(fake_wpctl, "#!/bin/sh\nprintf 'Volume: 0.40 [MUTED]\\n'\n");
    assert(chmod(fake_wpctl, 0755) == 0);
    stb_sysinfo_probe_volume_async(&si);
    wait_wpctl_done(&si);
    assert(si.has_volume && si.vol_pct == 40 && si.vol_muted);

    /* Empty stdout (exit 0) clears has_volume = false */
    write_file_str(fake_wpctl, "#!/bin/sh\nexit 0\n");
    assert(chmod(fake_wpctl, 0755) == 0);
    stb_sysinfo_probe_volume_async(&si);
    wait_wpctl_done(&si);
    assert(!si.has_volume && !si.vol_muted);

    /* Exit 127 sets wpctl_missing = true */
    write_file_str(fake_wpctl, "#!/bin/sh\nexit 127\n");
    assert(chmod(fake_wpctl, 0755) == 0);
    stb_sysinfo_probe_volume_async(&si);
    wait_wpctl_done(&si);
    assert(si.wpctl_missing && !si.has_volume);

    if (saved_path[0] != '\0') setenv("PATH", saved_path, 1);
    else unsetenv("PATH");
    unlink(fake_wpctl);
    rmdir(bin_dir);

    /* 5. Real socketpair-fed netlink trailing-edge debounce */
    int nl_fds[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, nl_fds) == 0);
    si.netlink_fd = nl_fds[0];
    si.last_net_ms = stb_monotonic_ms();
    si.net_dirty = false;
    assert(write(nl_fds[1], "x", 1) == 1);
    assert(!stb_sysinfo_poll_netlink(&si));
    assert(si.net_dirty);
    int rem = stb_sysinfo_next_timeout_ms(&si);
    assert(rem >= 0 && rem <= 100);
    si.last_net_ms = (si.last_net_ms > 200u) ? (si.last_net_ms - 200u) : 1u;
    (void)stb_sysinfo_flush_netlink(&si);
    assert(!si.net_dirty);
    assert(stb_sysinfo_next_timeout_ms(&si) == -1);
    close(nl_fds[1]);
    stb_sysinfo_destroy(&si);

    printf("[PASS] wls-topbar fragmented/oversized IPC, send disconnect, async wpctl & netlink debounce tests\n");
}

static void test_v014_waves123(void) {
    /* 1. One-shot wall-clock-aligned timer helper */
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);
    cfg.cpu_interval = 7;
    assert(stb_effective_poll_interval(&cfg, false) == 7);
    assert(stb_effective_poll_interval(&cfg, true) == 1);

    cfg.show_cpu = false;
    cfg.show_ram = false;
    cfg.show_battery = false;
    cfg.show_brightness = false;
    cfg.show_volume = false;
    cfg.show_mic = false;
    cfg.show_net = false;
    assert(stb_effective_poll_interval(&cfg, false) == 60);
    assert(stb_effective_poll_interval(&cfg, true) == 1);

    struct timespec now, d;
    /* cpu_interval = 7 at :56.000 -> 4.000s to :00 boundary */
    now = (struct timespec){ .tv_sec = 100 * 60 + 56, .tv_nsec = 0 };
    stb_compute_next_timer_delay(&now, false, 7, &d);
    assert(d.tv_sec == 4 && d.tv_nsec == 0);

    /* cpu_interval = 7 at :00.000 -> 7.000s */
    now = (struct timespec){ .tv_sec = 100 * 60 + 0, .tv_nsec = 0 };
    stb_compute_next_timer_delay(&now, false, 7, &d);
    assert(d.tv_sec == 7 && d.tv_nsec == 0);

    /* cpu_interval = 45 at :45.250 -> 14.750s to :00 boundary */
    now = (struct timespec){ .tv_sec = 100 * 60 + 45, .tv_nsec = 250000000L };
    stb_compute_next_timer_delay(&now, false, 45, &d);
    assert(d.tv_sec == 14 && d.tv_nsec == 750000000L);

    /* cpu_interval = 59 at :59.500 -> 0.500s to :00 boundary */
    now = (struct timespec){ .tv_sec = 100 * 60 + 59, .tv_nsec = 500000000L };
    stb_compute_next_timer_delay(&now, false, 59, &d);
    assert(d.tv_sec == 0 && d.tv_nsec == 500000000L);

    /* All probes off (60s) at :23.400 -> 36.600s to :00 boundary */
    now = (struct timespec){ .tv_sec = 100 * 60 + 23, .tv_nsec = 400000000L };
    stb_compute_next_timer_delay(&now, false, 60, &d);
    assert(d.tv_sec == 36 && d.tv_nsec == 600000000L);

    /* show_seconds = true at :00.200 -> 0.800s */
    now = (struct timespec){ .tv_sec = 100 * 60 + 0, .tv_nsec = 200000000L };
    stb_compute_next_timer_delay(&now, true, 1, &d);
    assert(d.tv_sec == 0 && d.tv_nsec == 800000000L);

    /* 2. Battery empty-bay skip + USB-C PD AC charger recognition */
    char ps_dir[256], bat0[300], bat1[300], devbat[300], usbpd[300], pbuf[350];
    make_tmp_path(ps_dir, sizeof(ps_dir), "mock_ps");
    assert(mkdir(ps_dir, 0755) == 0);

    /* Empty BAT0 (no capacity file) */
    snprintf(bat0, sizeof(bat0), "%s/00_BAT0", ps_dir);
    assert(mkdir(bat0, 0755) == 0);
    snprintf(pbuf, sizeof(pbuf), "%s/type", bat0);
    write_file_str(pbuf, "Battery\n");

    /* Peripheral HID battery (scope=Device) */
    snprintf(devbat, sizeof(devbat), "%s/01_hid_bat", ps_dir);
    assert(mkdir(devbat, 0755) == 0);
    snprintf(pbuf, sizeof(pbuf), "%s/type", devbat);
    write_file_str(pbuf, "Battery\n");
    snprintf(pbuf, sizeof(pbuf), "%s/scope", devbat);
    write_file_str(pbuf, "Device\n");
    snprintf(pbuf, sizeof(pbuf), "%s/capacity", devbat);
    write_file_str(pbuf, "99\n");

    /* Active BAT1 with readable capacity */
    snprintf(bat1, sizeof(bat1), "%s/02_BAT1", ps_dir);
    assert(mkdir(bat1, 0755) == 0);
    snprintf(pbuf, sizeof(pbuf), "%s/type", bat1);
    write_file_str(pbuf, "Battery\n");
    snprintf(pbuf, sizeof(pbuf), "%s/capacity", bat1);
    write_file_str(pbuf, "78\n");

    /* USB-C PD charger (type = USB_PD) */
    snprintf(usbpd, sizeof(usbpd), "%s/03_ucsi_pd", ps_dir);
    assert(mkdir(usbpd, 0755) == 0);
    snprintf(pbuf, sizeof(pbuf), "%s/type", usbpd);
    write_file_str(pbuf, "USB_PD\n");
    snprintf(pbuf, sizeof(pbuf), "%s/online", usbpd);
    write_file_str(pbuf, "1\n");

    struct stb_sysinfo psi;
    memset(&psi, 0, sizeof(psi));
    psi.vol_fd = -1; psi.vol_pid = -1;
    psi.bri_fd = -1; psi.bri_pid = -1;
    psi.netlink_fd = -1;
    stb_sysinfo_test_scan_power_supply(&psi, ps_dir);
    assert(strcmp(psi.bat_name, "02_BAT1") == 0);
    assert(psi.mains_count == 1 && strcmp(psi.mains_names[0], "03_ucsi_pd") == 0);
    assert(strcmp(psi.mains_name, "03_ucsi_pd") == 0);

    /* Clean up mock sysfs */
    snprintf(pbuf, sizeof(pbuf), "%s/type", bat0); unlink(pbuf); rmdir(bat0);
    snprintf(pbuf, sizeof(pbuf), "%s/type", devbat); unlink(pbuf);
    snprintf(pbuf, sizeof(pbuf), "%s/scope", devbat); unlink(pbuf);
    snprintf(pbuf, sizeof(pbuf), "%s/capacity", devbat); unlink(pbuf); rmdir(devbat);
    snprintf(pbuf, sizeof(pbuf), "%s/type", bat1); unlink(pbuf);
    snprintf(pbuf, sizeof(pbuf), "%s/capacity", bat1); unlink(pbuf); rmdir(bat1);
    snprintf(pbuf, sizeof(pbuf), "%s/type", usbpd); unlink(pbuf);
    snprintf(pbuf, sizeof(pbuf), "%s/online", usbpd); unlink(pbuf); rmdir(usbpd);
    rmdir(ps_dir);

    /* 3. parse_wpctl_output / parse_wpctl_mic_output nan/inf/extreme guards */
    assert(stb_sysinfo_test_parse_wpctl(&psi, "Volume: 0.72\n"));
    assert(psi.has_volume && psi.vol_pct == 72 && !psi.vol_muted);
    assert(stb_sysinfo_test_parse_wpctl(&psi, "Volume: nan\n"));
    assert(!psi.has_volume && psi.vol_pct == 0);
    assert(stb_sysinfo_test_parse_wpctl(&psi, "Volume: 0.50\n"));
    assert(stb_sysinfo_test_parse_wpctl(&psi, "Volume: inf\n"));
    assert(!psi.has_volume);
    assert(stb_sysinfo_test_parse_wpctl(&psi, "Volume: 0.50\n"));
    assert(stb_sysinfo_test_parse_wpctl(&psi, "Volume: -inf [MUTED]\n"));
    assert(!psi.has_volume);
    assert(stb_sysinfo_test_parse_wpctl(&psi, "Volume: 1e30\n"));
    assert(psi.has_volume && psi.vol_pct == 150);

    assert(stb_sysinfo_test_parse_wpctl_mic(&psi, "Volume: 1.00 [MUTED]\n"));
    assert(psi.has_mic && psi.mic_muted);
    assert(stb_sysinfo_test_parse_wpctl_mic(&psi, "Volume: NaN [MUTED]\n"));
    assert(!psi.has_mic && !psi.mic_muted);
    assert(stb_sysinfo_test_parse_wpctl_mic(&psi, "Volume: 1.00 [MUTED]\n"));
    assert(stb_sysinfo_test_parse_wpctl_mic(&psi, "Volume: inf [MUTED]\n"));
    assert(!psi.has_mic && !psi.mic_muted);

    /* 4. ext-workspace-v1 2D (coord_x, coord_y) sorting & numeric tie-breaker */
    struct stb_wl_wm *wlwm = stb_wl_wm_create(NULL, NULL);
    assert(wlwm != NULL);
    stb_wl_wm_test_set_ws_xy(wlwm, 0, "3", 0, true, 0, 20);
    stb_wl_wm_test_set_ws_xy(wlwm, 1, "2", EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE, true, 0, 10);
    stb_wl_wm_test_set_ws_xy(wlwm, 2, "10", 0, true, 0, 10); /* Same (0,10) -> numeric tie-break: 2 < 10 */
    stb_wl_wm_test_set_ws_xy(wlwm, 3, "1", 0, true, 0, 0);
    stb_wl_wm_test_rebuild(wlwm);
    const struct stb_wm_state *wst = stb_wl_wm_state(wlwm);
    assert(wst->ws_len == 4);
    /* Order should be: (0,0) "1", (0,10) "2" [active], (0,10) "10", (0,20) "3" */
    assert(wst->workspace_index == 1);
    assert(!wst->workspaces[0].active && wst->workspaces[1].active &&
           !wst->workspaces[2].active && !wst->workspaces[3].active);
    /* Toplevel cap raised to 256: slot 200 works cleanly */
    stb_wl_wm_test_set_toplevel(wlwm, 200, "wls-term", "slot-200", true, false, false);
    stb_wl_wm_test_rebuild(wlwm);
    assert(wst->has_focused && strcmp(wst->focused_title, "slot-200") == 0);
    stb_wl_wm_destroy(wlwm);

    /* 5. scratchpad_count IPC parsing + clickable STB_HIT_SCRATCHPAD & STB_HIT_OUTPUT hitboxes */
    const char *sp_json =
        "{\"type\":\"state\",\"scratchpad_count\":3,"
        "\"output\":{\"name\":\"DP-1\",\"width\":1920,\"height\":1080,\"scale\":1.0,\"hz\":60},"
        "\"workspace_index\":0,\"workspace_count\":1,"
        "\"workspaces\":[{\"index\":0,\"active\":true,\"columns\":1,\"focused_column\":0}]}";
    struct stb_wm_state sp_st;
    memset(&sp_st, 0, sizeof(sp_st));
    assert(stb_ipc_parse_state_json(sp_json, &sp_st));
    assert(sp_st.scratchpad_count == 3);
    assert(!stb_ipc_parse_state_json(sp_json, &sp_st));

    stb_config_free(&cfg);
    stb_config_init_defaults(&cfg);
    cfg.show_output = true;
    /* Light theme colors for light-mode rendering check */
    cfg.bg_color = (struct stb_color){ 0xF4, 0xF6, 0xFA, 0xE8 };
    cfg.fg_color = (struct stb_color){ 0x1A, 0x1E, 0x28, 0xFF };
    cfg.hover_color = (struct stb_color){ 0x00, 0x00, 0x00, 0x18 };
    struct stb_renderer *r = stb_renderer_create(&cfg);
    assert(r != NULL);
    const int pw = 1280, ph = 30;
    uint32_t *px = calloc((size_t)pw * (size_t)ph, sizeof(uint32_t));
    assert(px != NULL);
    struct stb_hitbox hits[STB_MAX_HITBOXES];
    int hcnt = 0;
    stb_renderer_draw(r, px, pw, ph, 1.0, &cfg, &sp_st, &psi, "12:00",
                      false, false, -1, hits, &hcnt);
    bool saw_sp = false, saw_out = false;
    for (int i = 0; i < hcnt; i++) {
        if (hits[i].kind == STB_HIT_SCRATCHPAD) saw_sp = true;
        if (hits[i].kind == STB_HIT_OUTPUT) saw_out = true;
    }
    assert(saw_sp && saw_out);
    free(px);
    stb_renderer_destroy(r);

    /* 6. Theme auto-load, unknown-key tolerance, hover derivation, theme=none, ~/ font & $XDG_RUNTIME_DIR status_file */
    char wls_dir[256], auto_theme[300], user_cfg[256];
    make_tmp_path(wls_dir, sizeof(wls_dir), "wls");
    assert(mkdir(wls_dir, 0755) == 0);
    snprintf(auto_theme, sizeof(auto_theme), "%s/theme.conf", wls_dir);
    write_file_str(auto_theme,
        "# Light suite theme with extra wls-term/wls-wm tokens\n"
        "BG = #F4F6FA # inline comment\n"
        "Fg = #1A1E28\n"
        "accent = #0066CC\n"
        "muted = #5C6678\n"
        "border = #D0D7E2\n"
        "selection_bg = #CCE0FF\n"
        "cursor_color = #1A1E28\n");

    make_tmp_path(user_cfg, sizeof(user_cfg), "user_autoload.conf");
    write_file_str(user_cfg,
        "height = 32\n"
        "font = ~/myfonts/Sans.ttf\n"
        "font_bold = ~/myfonts/Sans-Bold.ttf\n"
        "status_file = $XDG_RUNTIME_DIR/wls-topbar/status.txt\n");

    const char *old_home = getenv("HOME");
    char saved_home[256] = { 0 };
    if (old_home) snprintf(saved_home, sizeof(saved_home), "%s", old_home);
    const char *old_rt = getenv("XDG_RUNTIME_DIR");
    char saved_rt[256] = { 0 };
    if (old_rt) snprintf(saved_rt, sizeof(saved_rt), "%s", old_rt);

    setenv("HOME", "/tmp/fakehome_v014", 1);
    setenv("XDG_RUNTIME_DIR", "/tmp/fakert_v014", 1);

    stb_config_free(&cfg);
    stb_config_init_defaults(&cfg);
    assert(stb_config_load_file(&cfg, user_cfg));
    /* Auto-loaded light theme + derived dark hover_color #00000018 */
    assert(cfg.bg_color.r == 0xF4 && cfg.bg_color.g == 0xF6 &&
           cfg.bg_color.b == 0xFA && cfg.bg_color.a == 0xE8);
    assert(cfg.fg_color.r == 0x1A && cfg.fg_color.g == 0x1E && cfg.fg_color.b == 0x28);
    assert(cfg.hover_color.r == 0x00 && cfg.hover_color.g == 0x00 &&
           cfg.hover_color.b == 0x00 && cfg.hover_color.a == 0x18);
    /* ~/ font & font_bold expansion + $XDG_RUNTIME_DIR status_file expansion */
    assert(cfg.font_path && strcmp(cfg.font_path, "/tmp/fakehome_v014/myfonts/Sans.ttf") == 0);
    assert(cfg.font_bold_path && strcmp(cfg.font_bold_path, "/tmp/fakehome_v014/myfonts/Sans-Bold.ttf") == 0);
    assert(cfg.status_file && strcmp(cfg.status_file, "/tmp/fakert_v014/wls-topbar/status.txt") == 0);

    /* Explicit hover_color override preserved even on light bg */
    write_file_str(user_cfg, "hover_color = #11223344\n");
    assert(stb_config_load_file(&cfg, user_cfg));
    assert(cfg.bg_color.r == 0xF4);
    assert(cfg.hover_color.r == 0x11 && cfg.hover_color.g == 0x22 &&
           cfg.hover_color.b == 0x33 && cfg.hover_color.a == 0x44);

    /* theme = none disables auto-loaded shared theme & derives dark-bg hover #FFFFFF18 */
    write_file_str(user_cfg, "theme = none\n");
    assert(stb_config_load_file(&cfg, user_cfg));
    assert(cfg.bg_color.r == 0x14 && cfg.bg_color.g == 0x17 && cfg.bg_color.b == 0x1E);
    assert(cfg.hover_color.r == 0xFF && cfg.hover_color.g == 0xFF &&
           cfg.hover_color.b == 0xFF && cfg.hover_color.a == 0x18);

    /* Status file UID check: regular file owned by current euid reads cleanly; /etc/hosts (uid 0) rejected if non-root */
    if (geteuid() != 0 && access("/etc/hosts", R_OK) == 0) {
        char foreign_buf[65] = "keep";
        (void)stb_read_status_file("/etc/hosts", foreign_buf, sizeof(foreign_buf));
        assert(foreign_buf[0] == '\0');
    }

    if (saved_home[0] != '\0') setenv("HOME", saved_home, 1);
    else unsetenv("HOME");
    if (saved_rt[0] != '\0') setenv("XDG_RUNTIME_DIR", saved_rt, 1);
    else unsetenv("XDG_RUNTIME_DIR");

    unlink(user_cfg);
    unlink(auto_theme);
    rmdir(wls_dir);
    stb_config_free(&cfg);

    printf("[PASS] wls-topbar v0.14.0 timer alignment, battery/USB-PD, wpctl nan/inf, 2D ws, scratchpad/output, theme & path expansion\n");
}

int main(void) {
    snprintf(g_tmp_dir, sizeof(g_tmp_dir), "/tmp/wls_topbar_test_XXXXXX");
    assert(mkdtemp(g_tmp_dir) != NULL);
    setenv("XDG_CONFIG_HOME", g_tmp_dir, 1);

    test_config_parser();
    test_ipc_json_parser();
    test_sysinfo_probes();
    test_sysinfo_safety_and_gating();
    test_clock_and_status_file();
    test_damage_union_x();
    test_ipc_socketpair_and_security();
    test_wave1_resilience_and_narrow_layout();
    test_wl_wm_standalone_state();
    test_theme_include_and_multi_output();
    test_ipc_edge_cases_and_async_wpctl();
    test_v014_waves123();

    rmdir(g_tmp_dir);
    printf("All wls-topbar v%s tests passed!\n", WLS_TOPBAR_VERSION);
    return 0;
}
