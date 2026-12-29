#ifndef WLS_TOPBAR_H
#define WLS_TOPBAR_H

#define WLS_TOPBAR_VERSION "0.14.0"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define STB_MAX_WORKSPACES 16
#define STB_MAX_HITBOXES   32
#define STB_MAX_OUTPUTS    8
#define STB_MAX_MAINS      8

/* ---------- Lightweight Zero-Dep Logging (WLS_TOPBAR_LOG) ---------- */

enum stb_log_level {
    STB_LOG_ERROR = 0,
    STB_LOG_WARN  = 1,
    STB_LOG_INFO  = 2,
    STB_LOG_DEBUG = 3,
};

void stb_log_init(void);
enum stb_log_level stb_log_get_level(void);
#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void stb_log(enum stb_log_level level, const char *fmt, ...);

/* ---------- Color (0xAARRGGBB / Premultiplied helpers in render.c) ---------- */

struct stb_color {
    uint8_t r, g, b, a;
};

static inline bool stb_color_is_light(struct stb_color c) {
    return (299u * (unsigned)c.r + 587u * (unsigned)c.g + 114u * (unsigned)c.b) >= 128000u;
}

/* ---------- Configuration ---------- */

struct stb_config {
    int height;           /* Logical bar height in px (default 30) */
    int font_size;        /* Logical font size in pt/px (default 13) */
    char *font_path;      /* NULL = auto-discover system sans font */
    char *font_bold_path; /* NULL = auto-discover bold variant */

    struct stb_color bg_color;
    struct stb_color border_color;
    struct stb_color fg_color;
    struct stb_color muted_color;
    struct stb_color accent_color;
    struct stb_color hover_color;

    char clock_format[64];
    bool clock_seconds;
    bool show_title;
    bool show_workspaces;
    bool show_cpu;
    int cpu_interval;       /* CPU poll interval in seconds (default 5) */
    bool show_ram;
    bool show_net;
    bool show_volume;
    bool show_mic;          /* Show compact muted mic badge when default source is muted (default true) */
    bool show_brightness;
    bool show_battery;
    bool battery_detailed;  /* Show ETA + Watts alongside % (default true) */
    bool show_kb_layout;    /* Show wls-wm kb_layout pill (default false) */
    bool show_output;       /* Show wls-wm active output/scale pill (default false) */
    bool use_ipc;           /* Connect to wls-wm NDJSON IPC socket (default true; false = standalone) */

    char *output;           /* Optional target wl_output name (NULL = default) */
    char *status_file;      /* Optional status file watched via inotify (NULL = hidden) */

    char *on_click_wifi;
    char *on_click_cpu;
    char *on_click_ram;
    char *on_click_battery;
    char *on_click_clock;
    char *on_click_volume;
    char *on_click_brightness;
    char *on_click_kb_layout;
    char *on_click_status;

    char *path;
};

void stb_config_init_defaults(struct stb_config *cfg);
void stb_config_free(struct stb_config *cfg);
bool stb_config_load_file(struct stb_config *cfg, const char *path);
bool stb_config_load_auto(struct stb_config *cfg, const char *override_path);
bool stb_expand_path(const char *raw, char *out, size_t cap);
void stb_splice_clock_seconds(const char *fmt, char *out, size_t cap);
int stb_effective_poll_interval(const struct stb_config *cfg, bool show_seconds);
void stb_compute_next_timer_delay(const struct timespec *now_rt,
                                  bool show_seconds,
                                  int effective_poll_sec,
                                  struct timespec *out_delay);

/* ---------- Live wls-wm IPC State ---------- */

struct stb_workspace_info {
    int index;
    bool active;
    bool urgent;
    int columns;
    int focused_column;
};

struct stb_output_info {
    char name[32];
    bool active;            /* True if this output currently holds compositor focus */
    int active_workspace;   /* Active workspace index on this output (-1 if unset) */
    int scale_100;          /* Output scale * 100 (e.g. 150 = 1.50x) */
    int width;
    int height;
    int x;
    int y;
};

struct stb_wm_state {
    bool connected;
    bool standalone;        /* True when populated by ext-workspace/wlr-foreign-toplevel without wls-wm IPC */
    bool output_unfocused;  /* True on non-focused outputs in multi-monitor wls-wm state */
    bool overview;
    bool fullscreen;
    bool locked;
    bool has_urgent;
    int workspace_index;
    int workspace_count;
    int scratchpad_count;

    bool has_output_info;
    char output_name[32];
    int output_width;
    int output_height;
    int output_scale_100;   /* Output scale * 100 (e.g. 150 = 1.50x) */
    int output_hz;

    struct stb_output_info outputs[STB_MAX_OUTPUTS];
    int output_len;

    bool has_focused;
    char focused_app[96];
    char focused_title[192];
    bool focused_floating;
    bool focused_sticky;
    bool focused_maximized;
    int focused_column;
    char kb_layout[32];

    struct stb_workspace_info workspaces[STB_MAX_WORKSPACES];
    int ws_len;
};

struct stb_ipc {
    int fd;
    char sock_path[256];
    char in_buf[8192];
    size_t in_len;
    bool discard_line;
    struct stb_wm_state state;
};

void stb_ipc_init(struct stb_ipc *ipc);
bool stb_ipc_connect(struct stb_ipc *ipc, const char *override_sock);
void stb_ipc_disconnect(struct stb_ipc *ipc);
bool stb_ipc_poll_read(struct stb_ipc *ipc);
bool stb_ipc_has_pending(const struct stb_ipc *ipc);
bool stb_ipc_send_action(struct stb_ipc *ipc, const char *action_cmd);
bool stb_ipc_parse_state_json(const char *line, struct stb_wm_state *out);
void stb_wm_state_for_output(const struct stb_wm_state *src, const char *output_name,
                             struct stb_wm_state *out);

/* ---------- Lightweight Native Linux System Probes ---------- */

enum stb_vol_op {
    STB_VOL_IDLE = 0,
    STB_VOL_GET,
    STB_VOL_SET,
    STB_VOL_GET_MIC,
    STB_VOL_SET_MIC,
};

enum stb_bat_state {
    STB_BAT_DISCHARGING = 0,
    STB_BAT_CHARGING,
    STB_BAT_ON_AC,
};

enum stb_net_kind {
    STB_NET_IGNORED = 0,
    STB_NET_VPN,
    STB_NET_VIRTUAL,
    STB_NET_PHYSICAL,
};

struct stb_sysinfo {
    /* CPU delta state */
    uint64_t prev_idle;
    uint64_t prev_total;
    uint64_t last_cpu_ms;
    int cpu_pct;  /* 0..100 */
    int cpu_tier; /* 0: <25%, 1: 25..49%, 2: 50..74%, 3: >=75% */

    /* Memory */
    double ram_used_gb;
    double ram_total_gb;
    int ram_pct;

    /* Network */
    bool net_up;
    bool net_wifi;
    bool vpn_up;
    bool net_dirty;         /* Deferred trailing-edge rescan pending after <100ms debounce */
    char net_iface[32];
    int netlink_fd;

    /* Battery & AC power */
    bool has_battery;
    bool ac_online;
    int bat_pct;
    bool bat_charging;
    enum stb_bat_state bat_state;
    int bat_minutes;    /* Minutes to empty or full, -1 if unavailable */
    double bat_watts;   /* Current draw/charge rate in W, 0.0 if unavailable */
    uint64_t last_bat_ms;
    uint64_t last_net_ms;
    uint64_t last_power_scan_ms;
    bool power_scanned;
    char bat_name[128];
    char mains_name[128];
    char mains_names[STB_MAX_MAINS][128];
    int mains_count;

    /* Volume & Mic (async wpctl via posix_spawnp + non-blocking pipe) */
    bool wpctl_missing;
    bool has_volume;
    int vol_pct;
    bool vol_muted;
    bool has_mic;
    bool mic_muted;

    int vol_fd;
    pid_t vol_pid;
    enum stb_vol_op vol_op;
    uint64_t vol_deadline_ms;
    char vol_buf[128];
    size_t vol_buf_len;
    bool vol_refresh_pending;
    int vol_pending_delta;
    bool vol_pending_mute;
    bool mic_probe_pending;
    bool mic_pending_mute;

    /* Optional status_file first-line text (UTF-8 safe, capped to 64 bytes) */
    char status_text[65];

    /* Backlight brightness (/sys/class/backlight + async brightnessctl) */
    bool brightnessctl_missing;
    bool has_brightness;
    int brightness_pct; /* 0..100 */
    uint64_t last_bri_ms;
    bool bri_scanned;
    char bri_name[128];
    long long bri_max;

    int bri_fd;
    pid_t bri_pid;
    uint64_t bri_deadline_ms;
    int bri_pending_delta;
};

void stb_sysinfo_init(struct stb_sysinfo *si);
uint64_t stb_monotonic_ms(void);
void stb_sysinfo_init_cfg(struct stb_sysinfo *si, const struct stb_config *cfg);
void stb_sysinfo_destroy(struct stb_sysinfo *si);
void stb_sysinfo_update(struct stb_sysinfo *si, const struct stb_config *cfg,
                        bool force, bool probe_volume);
int stb_cpu_tier(int pct);
int stb_cpu_pct_delta(uint64_t prev_idle, uint64_t prev_total,
                      uint64_t idle_all, uint64_t total);
bool stb_safe_llabs(long long v, long long *out);
double stb_clamp_bat_watts(double watts);
void stb_format_battery(const struct stb_sysinfo *si, bool detailed, char *buf, size_t cap);
void stb_sysinfo_probe_volume_async(struct stb_sysinfo *si);
void stb_sysinfo_probe_mic_async(struct stb_sysinfo *si);
int stb_sysinfo_vol_fd(const struct stb_sysinfo *si);
bool stb_sysinfo_poll_volume(struct stb_sysinfo *si);
void stb_sysinfo_adjust_volume(struct stb_sysinfo *si, int delta_pct);
void stb_sysinfo_toggle_mute(struct stb_sysinfo *si);
void stb_sysinfo_toggle_mic_mute(struct stb_sysinfo *si);
bool stb_read_status_file(const char *path, char *out, size_t cap);
int stb_brightness_pct(long long cur, long long max_val);
enum stb_net_kind stb_classify_net_iface(const char *ifname, bool has_device);
bool stb_sysinfo_refresh_brightness(struct stb_sysinfo *si);
int stb_sysinfo_bri_fd(const struct stb_sysinfo *si);
bool stb_sysinfo_poll_brightness(struct stb_sysinfo *si);
void stb_sysinfo_adjust_brightness(struct stb_sysinfo *si, int delta_pct);
int stb_sysinfo_netlink_fd(const struct stb_sysinfo *si);
bool stb_sysinfo_poll_netlink(struct stb_sysinfo *si);
bool stb_sysinfo_flush_netlink(struct stb_sysinfo *si);
int stb_sysinfo_next_timeout_ms(const struct stb_sysinfo *si);
void stb_sysinfo_sync_netlink(struct stb_sysinfo *si, bool enable);
#ifdef STB_TESTING
bool stb_sysinfo_test_parse_wpctl(struct stb_sysinfo *si, const char *buf);
bool stb_sysinfo_test_parse_wpctl_mic(struct stb_sysinfo *si, const char *buf);
void stb_sysinfo_test_scan_power_supply(struct stb_sysinfo *si, const char *root);
#endif

/* ---------- Standalone Wayland WM Protocols (ext-workspace-v1 + wlr-foreign-toplevel) ---------- */

struct stb_wl_wm;
struct wl_registry;

struct stb_wl_wm *stb_wl_wm_create(void (*on_change)(void *), void *userdata);
void stb_wl_wm_destroy(struct stb_wl_wm *wm);
bool stb_wl_wm_try_bind(struct stb_wl_wm *wm, struct wl_registry *reg,
                        uint32_t name, const char *iface, uint32_t ver);
const struct stb_wm_state *stb_wl_wm_state(const struct stb_wl_wm *wm);
bool stb_wl_wm_activate_workspace(struct stb_wl_wm *wm, int index);
#ifdef STB_TESTING
void stb_wl_wm_test_set_ws(struct stb_wl_wm *wm, int slot, const char *name,
                           uint32_t state, bool has_coord, uint32_t coord_x);
void stb_wl_wm_test_set_ws_xy(struct stb_wl_wm *wm, int slot, const char *name,
                              uint32_t state, bool has_coord, uint32_t coord_x,
                              uint32_t coord_y);
void stb_wl_wm_test_set_toplevel(struct stb_wl_wm *wm, int slot, const char *app_id,
                                 const char *title, bool activated, bool maximized,
                                 bool fullscreen);
void stb_wl_wm_test_rebuild(struct stb_wl_wm *wm);
#endif

/* ---------- Interactive Bar Hitboxes ---------- */

enum stb_hit_kind {
    STB_HIT_NONE = 0,
    STB_HIT_BRAND,
    STB_HIT_TITLE,
    STB_HIT_WORKSPACE,
    STB_HIT_CLOCK,
    STB_HIT_VOLUME,
    STB_HIT_MIC,
    STB_HIT_BRIGHTNESS,
    STB_HIT_NET,
    STB_HIT_RAM,
    STB_HIT_CPU,
    STB_HIT_BATTERY,
    STB_HIT_KB_LAYOUT,
    STB_HIT_STATUS,
    STB_HIT_OUTPUT,
    STB_HIT_SCRATCHPAD,
};

struct stb_hitbox {
    enum stb_hit_kind kind;
    int index;       /* Workspace index for STB_HIT_WORKSPACE */
    int x0, x1;      /* Logical horizontal span [x0, x1) */
    int px0, px1;    /* Physical pixel horizontal span [px0, px1) */
};

/* Compute clamped horizontal damage union [out_x, out_x + out_w) in [0, max_w]
 * of two physical-pixel spans [ax, ax + aw) and [bx, bx + bw), expanded by
 * `pad` pixels on each side (for rounded-rect AA bleed). Spans with width <= 0
 * are treated as empty. Returns true iff out_w > 0. */
static inline bool stb_damage_union_x(int ax, int aw, int bx, int bw,
                                      int pad, int max_w,
                                      int *out_x, int *out_w) {
    if (out_x) *out_x = 0;
    if (out_w) *out_w = 0;
    if (max_w <= 0) return false;
    if (pad < 0) pad = 0;

    bool has_a = (aw > 0);
    bool has_b = (bw > 0);
    if (!has_a && !has_b) return false;

    int x0, x1;
    if (has_a && has_b) {
        int a1 = (ax > INT_MAX - aw) ? INT_MAX : ax + aw;
        int b1 = (bx > INT_MAX - bw) ? INT_MAX : bx + bw;
        x0 = ax < bx ? ax : bx;
        x1 = a1 > b1 ? a1 : b1;
    } else if (has_a) {
        x0 = ax;
        x1 = (ax > INT_MAX - aw) ? INT_MAX : ax + aw;
    } else {
        x0 = bx;
        x1 = (bx > INT_MAX - bw) ? INT_MAX : bx + bw;
    }

    x0 = (x0 < INT_MIN + pad) ? INT_MIN : x0 - pad;
    x1 = (x1 > INT_MAX - pad) ? INT_MAX : x1 + pad;

    if (x0 < 0) x0 = 0;
    if (x1 > max_w) x1 = max_w;
    if (x1 <= x0) return false;

    if (out_x) *out_x = x0;
    if (out_w) *out_w = x1 - x0;
    return true;
}

/* ---------- Renderer (FreeType + Premultiplied BGRA8888 SHM) ---------- */

struct stb_renderer;

enum stb_render_zone {
    STB_ZONE_LEFT   = 1u << 0,
    STB_ZONE_CENTER = 1u << 1,
    STB_ZONE_RIGHT  = 1u << 2,
    STB_ZONE_ALL    = STB_ZONE_LEFT | STB_ZONE_CENTER | STB_ZONE_RIGHT,
};

struct stb_renderer *stb_renderer_create(const struct stb_config *cfg);
void stb_renderer_destroy(struct stb_renderer *r);
void stb_format_clock(const struct stb_config *cfg, bool show_seconds, char *buf, size_t cap);
void stb_renderer_draw_zones(struct stb_renderer *r,
                             uint32_t *pixels, int phys_w, int phys_h, double scale,
                             const struct stb_config *cfg,
                             const struct stb_wm_state *wm,
                             const struct stb_sysinfo *sys,
                             const char *clock_str,
                             bool show_cpu_pct,
                             bool bat_detailed,
                             int hover_idx,
                             unsigned int zones,
                             int clear_x0, int clear_x1,
                             int *out_right_x0,
                             struct stb_hitbox *out_hits, int *out_hit_count);
void stb_renderer_draw(struct stb_renderer *r,
                       uint32_t *pixels, int phys_w, int phys_h, double scale,
                       const struct stb_config *cfg,
                       const struct stb_wm_state *wm,
                       const struct stb_sysinfo *sys,
                       const char *clock_str,
                       bool show_cpu_pct,
                       bool bat_detailed,
                       int hover_idx,
                       struct stb_hitbox *out_hits, int *out_hit_count);

#endif /* WLS_TOPBAR_H */
