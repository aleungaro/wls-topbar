#include "scrolltb.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

    const char *bad = "/tmp/scrolltb_bad.conf";
    FILE *f = fopen(bad, "w");
    assert(f);
    fprintf(f, "height = 5\n");
    fclose(f);
    assert(!stb_config_load_file(&cfg, bad));
    assert(cfg.height == 30); /* Transactional rollback preserved previous config */
    unlink(bad);

    stb_config_free(&cfg);
    printf("[PASS] scrolltb config parser & hex color preservation\n");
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
    printf("[PASS] scrolltb NDJSON IPC state parser & unescaping\n");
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
    printf("[PASS] scrolltb native /proc + /sys probes (RAM %.1f/%.1fG, net=%s, bat=%s)\n",
           si.ram_used_gb, si.ram_total_gb, si.net_up ? "up" : "off", live_bat);
}

int main(void) {
    test_config_parser();
    test_ipc_json_parser();
    test_sysinfo_probes();
    printf("All scrolltb v0.1 tests passed!\n");
    return 0;
}
