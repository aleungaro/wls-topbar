#define _GNU_SOURCE
#include "wls_topbar.h"
#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

extern char **environ;

/* Minimal stub for cursor-shape-v1's unused get_tablet_tool_v2 request */
const struct wl_interface zwp_tablet_tool_v2_interface = {
    "zwp_tablet_tool_v2", 1, 0, NULL, 0, NULL
};

#define STB_SHM_BUFS      3
#define STB_MAX_HOOK_PIDS 32
#define STB_SCROLL_THRESH 15.0
#define STB_SCROLL_MIN_MS 60u

struct stb_app;
struct stb_output;

struct shm_slot {
    struct wl_buffer *buffer;
    uint32_t *data;
    size_t size;
    int width;
    int height;
    int clock_x;
    int clock_w;
    bool busy;
    bool destroy_on_release;
    bool has_valid_frame;
    unsigned int missed_dirty;
};

enum stb_dirty_flags {
    STB_DIRTY_NONE  = 0u,
    STB_DIRTY_HOVER = 1u << 0,
    STB_DIRTY_CLOCK = 1u << 1,
    STB_DIRTY_FULL  = 1u << 2,
    STB_DIRTY_RIGHT = 1u << 3,
};

struct stb_bar {
    struct stb_app *app;
    struct stb_output *output;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wp_fractional_scale_v1 *fscale;
    struct wp_viewport *viewport;
    struct wl_callback *frame_cb;

    bool has_fscale;
    int logical_w;
    int logical_h;
    double scale;
    bool configured;
    bool needs_redraw;
    unsigned int dirty_flags;
    bool has_committed_frame;
    int last_phys_w;
    int last_phys_h;
    int prev_hover_x;
    int prev_hover_w;
    int clock_x;
    int clock_w;
    int right_x;
    int right_logical_x;
    struct shm_slot slots[STB_SHM_BUFS];

    int hover_idx;
    struct stb_hitbox hits[STB_MAX_HITBOXES];
    int hit_count;
};

struct stb_output {
    struct stb_app *app;
    struct wl_output *wl_out;
    uint32_t global_name;
    uint32_t ver;
    char name[64];
    int32_t scale;
    bool done;
    struct stb_bar *bar;
};

struct stb_display_snap {
    char clock_str[64];
    int cpu_tier;
    int cpu_pct;
    bool show_cpu_pct;
    int ram_tenths;
    bool ram_shown;
    bool net_up;
    bool net_wifi;
    bool vpn_up;
    bool has_battery;
    bool bat_detailed;
    int bat_pct;
    enum stb_bat_state bat_state;
    int bat_minutes;
    int bat_watts_int;
    bool has_volume;
    int vol_pct;
    bool vol_muted;
    bool has_mic;
    bool mic_muted;
    bool has_brightness;
    int brightness_pct;
    char status_text[65];
};

struct stb_app {
    bool running;
    bool ready_for_bars;
    struct stb_config config;
    struct stb_ipc ipc;
    struct stb_wl_wm *wl_wm;
    struct stb_sysinfo sys;
    struct stb_renderer *renderer;
    const char *cfg_override;
    const char *sock_override;
    const char *output_override;
    bool standalone_override;
    int tfd;
    int rt_tfd;
    int sfd;
    int lock_fd;
    int status_ifd;
    int status_wd;
    bool status_watch_warned;
    char status_path[512];
    char status_base[256];
    pid_t hook_pids[STB_MAX_HOOK_PIDS];

    /* Wayland client globals & objects */
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    uint32_t seat_name;
    uint32_t seat_ver;
    struct wl_pointer *pointer;
    struct wp_cursor_shape_manager_v1 *cursor_shape_mgr;
    struct wp_cursor_shape_device_v1 *cursor_shape_dev;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wp_fractional_scale_manager_v1 *fscale_mgr;
    struct wp_viewporter *viewporter;

    struct stb_output outputs[STB_MAX_OUTPUTS];
    int output_count;
    struct stb_display_snap last_snap;

    /* Pointer, scroll accumulation & shared UI toggles */
    struct stb_bar *ptr_bar;
    uint32_t ptr_enter_serial;
    double ptr_x;
    double ptr_y;
    bool show_seconds;
    bool show_cpu_pct;
    bool bat_detailed;
    double axis_accum;
    int32_t axis_discrete_pending;
    bool axis_got_discrete;
    uint64_t last_scroll_ms;
    uint64_t last_vol_probe_ms;

    /* Periodic timers & IPC backoff */
    uint64_t last_sys_update_ms;
    uint64_t ipc_retry_ms;
    uint64_t ipc_next_retry_ms;
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;
static volatile sig_atomic_t g_refresh = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_sig_hup(int sig) {
    (void)sig;
    g_reload = 1;
}

static void on_sig_usr1(int sig) {
    (void)sig;
    g_refresh = 1;
}

static void log_wayland_error(struct wl_display *display, const char *ctx) {
    int saved_errno = errno;
    int err = display ? wl_display_get_error(display) : 0;
    if (err == EPROTO && display) {
        const struct wl_interface *iface = NULL;
        uint32_t obj_id = 0;
        uint32_t proto_err = wl_display_get_protocol_error(display, &iface, &obj_id);
        stb_log(STB_LOG_ERROR, "%s: Wayland protocol error %u on %s#%u",
                ctx, proto_err, iface ? iface->name : "unknown", obj_id);
    } else if (err != 0) {
        stb_log(STB_LOG_ERROR, "%s: Wayland display error: %s (errno=%d)",
                ctx, strerror(err), err);
    } else {
        stb_log(STB_LOG_ERROR, "%s: %s (errno=%d)",
                ctx, strerror(saved_errno), saved_errno);
    }
}

static uint64_t monotonic_ms(void) {
    return stb_monotonic_ms();
}

static void update_timerfd(int tfd, const struct stb_config *cfg, bool show_seconds) {
    if (tfd < 0) return;
    int eff_sec = stb_effective_poll_interval(cfg, show_seconds);
    struct timespec now;
    struct timespec delay;
    if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
        stb_compute_next_timer_delay(&now, show_seconds, eff_sec, &delay);
    } else {
        stb_compute_next_timer_delay(NULL, show_seconds, eff_sec, &delay);
    }

    struct itimerspec its = {
        .it_value = delay,
        .it_interval = { .tv_sec = 0, .tv_nsec = 0 },
    };
    (void)timerfd_settime(tfd, 0, &its, NULL);
}

static bool should_poll_ipc_reconnect(const struct stb_app *app) {
    if (!app || !app->config.use_ipc || app->standalone_override || app->ipc.fd >= 0) {
        return false;
    }
    bool explicit_sock = (app->sock_override && app->sock_override[0] != '\0');
    if (!explicit_sock) {
        const char *env = getenv("WLS_WM_SOCKET");
        if (!env || env[0] == '\0') env = getenv("SCROLLWM_SOCKET");
        if (env && env[0] != '\0') explicit_sock = true;
    }
    if (!explicit_sock) {
        const struct stb_wm_state *wl = stb_wl_wm_state(app->wl_wm);
        if (wl && wl->connected) {
            return false;
        }
    }
    return true;
}

static void arm_realtime_cancel_timer(int rt_tfd) {
    if (rt_tfd < 0) return;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) return;
    struct itimerspec its = {
        .it_value = { .tv_sec = now.tv_sec + (time_t)(10LL * 365 * 24 * 3600), .tv_nsec = 0 },
        .it_interval = { .tv_sec = 0, .tv_nsec = 0 },
    };
    (void)timerfd_settime(rt_tfd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL);
}

static int hit_at(const struct stb_bar *bar, double x);
static void sync_cursor_shape(struct stb_app *app, int hover_idx);

static void mark_bar_full_redraw(struct stb_bar *bar) {
    if (!bar) return;
    bar->needs_redraw = true;
    bar->dirty_flags |= STB_DIRTY_FULL;
}

static void mark_all_bars_redraw(struct stb_app *app) {
    for (int i = 0; i < app->output_count; i++) {
        if (app->outputs[i].bar) {
            mark_bar_full_redraw(app->outputs[i].bar);
        }
    }
}

static void mark_all_bars_clock_redraw(struct stb_app *app) {
    for (int i = 0; i < app->output_count; i++) {
        if (app->outputs[i].bar) {
            app->outputs[i].bar->needs_redraw = true;
            app->outputs[i].bar->dirty_flags |= STB_DIRTY_CLOCK;
        }
    }
}

static void mark_all_bars_right_redraw(struct stb_app *app) {
    for (int i = 0; i < app->output_count; i++) {
        if (app->outputs[i].bar) {
            app->outputs[i].bar->needs_redraw = true;
            app->outputs[i].bar->dirty_flags |= STB_DIRTY_RIGHT;
        }
    }
}

static const struct stb_wm_state *effective_wm_state(const struct stb_app *app) {
    if (app->ipc.state.connected) {
        return &app->ipc.state;
    }
    const struct stb_wm_state *wl = stb_wl_wm_state(app->wl_wm);
    if (wl && wl->connected) {
        return wl;
    }
    return &app->ipc.state;
}

static void on_wl_wm_change(void *userdata) {
    struct stb_app *app = userdata;
    if (app && !app->ipc.state.connected) {
        mark_all_bars_redraw(app);
    }
}

static bool snap_non_clock_equal(const struct stb_display_snap *a,
                                 const struct stb_display_snap *b) {
    size_t off = offsetof(struct stb_display_snap, clock_str) + sizeof(a->clock_str);
    return memcmp((const char *)a + off, (const char *)b + off, sizeof(*a) - off) == 0;
}

static const char *target_output_name(const struct stb_app *app) {
    if (app->output_override && app->output_override[0] != '\0') {
        return app->output_override;
    }
    if (app->config.output && app->config.output[0] != '\0') {
        return app->config.output;
    }
    return NULL;
}

static bool output_matches_filter(const struct stb_app *app, const struct stb_output *out) {
    const char *filter = target_output_name(app);
    if (!filter) return true;
    return out->name[0] != '\0' && strcmp(out->name, filter) == 0;
}

static struct stb_bar *find_bar_by_surface(struct stb_app *app, struct wl_surface *surf) {
    if (!surf) return NULL;
    for (int i = 0; i < app->output_count; i++) {
        if (app->outputs[i].bar && app->outputs[i].bar->surface == surf) {
            return app->outputs[i].bar;
        }
    }
    return NULL;
}

static void create_bar_for_output(struct stb_app *app, struct stb_output *out);
static void destroy_bar(struct stb_bar *bar);

static void sync_bars_for_outputs(struct stb_app *app) {
    if (!app->ready_for_bars) return;
    for (int i = 0; i < app->output_count; i++) {
        struct stb_output *out = &app->outputs[i];
        if (!out->wl_out) continue;
        if (output_matches_filter(app, out)) {
            if (!out->bar) {
                create_bar_for_output(app, out);
            }
        } else if (out->bar) {
            destroy_bar(out->bar);
        }
    }
}

static void reap_hook_pids(struct stb_app *app) {
    for (int i = 0; i < STB_MAX_HOOK_PIDS; i++) {
        if (app->hook_pids[i] > 0) {
            pid_t r = waitpid(app->hook_pids[i], NULL, WNOHANG);
            if (r == app->hook_pids[i] || (r < 0 && errno == ECHILD)) {
                app->hook_pids[i] = 0;
            }
        }
    }
}

static void spawn_shell_hook(struct stb_app *app, const char *cmd) {
    if (!app || !cmd || cmd[0] == '\0') return;
    reap_hook_pids(app);

    int slot = -1;
    for (int i = 0; i < STB_MAX_HOOK_PIDS; i++) {
        if (app->hook_pids[i] <= 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return;

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull >= 0 && devnull <= STDERR_FILENO) {
        int nfd = fcntl(devnull, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        close(devnull);
        devnull = nfd;
    }
    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        if (devnull >= 0) close(devnull);
        return;
    }
    if (devnull >= 0) {
        (void)posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
        (void)posix_spawn_file_actions_adddup2(&fa, devnull, STDOUT_FILENO);
        (void)posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
        (void)posix_spawn_file_actions_addclose(&fa, devnull);
    }

    posix_spawnattr_t attr;
    bool has_attr = (posix_spawnattr_init(&attr) == 0);
    if (has_attr) {
        sigset_t sigdef, sigempty;
        sigemptyset(&sigdef);
        sigaddset(&sigdef, SIGPIPE);
        sigemptyset(&sigempty);
        (void)posix_spawnattr_setsigdefault(&attr, &sigdef);
        (void)posix_spawnattr_setsigmask(&attr, &sigempty);
        short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
#ifdef POSIX_SPAWN_SETSID
        flags |= POSIX_SPAWN_SETSID;
#endif
        (void)posix_spawnattr_setflags(&attr, flags);
    }

    char *argv[] = { "/bin/sh", "-c", (char *)cmd, NULL };
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, "/bin/sh", &fa, has_attr ? &attr : NULL, argv, environ);
    if (has_attr) posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    if (devnull >= 0) close(devnull);

    if (rc == 0 && pid > 0) {
        app->hook_pids[slot] = pid;
    }
}

static bool opt_str_eq(const char *a, const char *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return strcmp(a, b) == 0;
}

static void close_status_watch(struct stb_app *app) {
    if (!app) return;
    if (app->status_ifd >= 0) {
        close(app->status_ifd);
        app->status_ifd = -1;
    }
    app->status_wd = -1;
    app->status_path[0] = '\0';
    app->status_base[0] = '\0';
}

static void setup_status_watch(struct stb_app *app) {
    if (!app) return;
    close_status_watch(app);

    const char *raw = app->config.status_file;
    if (!raw || raw[0] == '\0') {
        app->sys.status_text[0] = '\0';
        return;
    }

    if (!stb_expand_path(raw, app->status_path, sizeof(app->status_path))) {
        snprintf(app->status_path, sizeof(app->status_path), "%s", raw);
    }

    char dir[512];
    const char *slash = strrchr(app->status_path, '/');
    const char *base;
    if (!slash) {
        snprintf(dir, sizeof(dir), ".");
        base = app->status_path;
    } else if (slash == app->status_path) {
        snprintf(dir, sizeof(dir), "/");
        base = slash + 1;
    } else {
        size_t dlen = (size_t)(slash - app->status_path);
        if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1u;
        memcpy(dir, app->status_path, dlen);
        dir[dlen] = '\0';
        base = slash + 1;
    }
    size_t blen = strlen(base);
    if (blen >= sizeof(app->status_base)) blen = sizeof(app->status_base) - 1u;
    memcpy(app->status_base, base, blen);
    app->status_base[blen] = '\0';

    (void)stb_read_status_file(app->status_path, app->sys.status_text, sizeof(app->sys.status_text));

    if (app->status_base[0] == '\0') return;
    app->status_ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (app->status_ifd < 0) return;

    uint32_t mask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE |
                    IN_MOVED_FROM | IN_DELETE_SELF | IN_MOVE_SELF;
    app->status_wd = inotify_add_watch(app->status_ifd, dir, mask);
    if (app->status_wd < 0) {
        if (!app->status_watch_warned) {
            stb_log(STB_LOG_WARN, "status_file watch failed for '%s': %s (will retry)",
                    dir, strerror(errno));
            app->status_watch_warned = true;
        }
        close(app->status_ifd);
        app->status_ifd = -1;
    } else {
        app->status_watch_warned = false;
    }
}

static bool poll_status_inotify(struct stb_app *app) {
    if (!app || app->status_ifd < 0) return false;
    union {
        struct inotify_event ev;
        char buf[4096];
    } u;
    bool reread = false;
    bool watch_lost = false;
    bool hit_cap = true;
    for (int iter = 0; iter < 64; iter++) {
        ssize_t n = read(app->status_ifd, u.buf, sizeof(u.buf));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                watch_lost = true;
            }
            hit_cap = false;
            break;
        }
        size_t off = 0;
        while (off + sizeof(struct inotify_event) <= (size_t)n) {
            struct inotify_event ev;
            memcpy(&ev, u.buf + off, sizeof(ev));
            if (ev.mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) {
                watch_lost = true;
                reread = true;
            } else if (ev.mask & IN_Q_OVERFLOW) {
                reread = true;
            } else if (ev.len > 0 && off + sizeof(ev) + ev.len <= (size_t)n) {
                const char *name = u.buf + off + sizeof(ev);
                if (strncmp(name, app->status_base, ev.len) == 0) {
                    reread = true;
                }
            }
            off += sizeof(ev) + ev.len;
        }
    }
    if (hit_cap) {
        reread = true;
    }
    if (watch_lost) {
        char prev_text[65];
        memcpy(prev_text, app->sys.status_text, sizeof(prev_text));
        setup_status_watch(app);
        return strcmp(prev_text, app->sys.status_text) != 0;
    }
    if (!reread) return false;
    return stb_read_status_file(app->status_path, app->sys.status_text, sizeof(app->sys.status_text));
}

static void reload_config(struct stb_app *app) {
    int old_height = app->config.height;
    char *old_font = app->config.font_path ? strdup(app->config.font_path) : NULL;
    char *old_bold = app->config.font_bold_path ? strdup(app->config.font_bold_path) : NULL;
    bool loaded = false;
    if (app->config.path && app->config.path[0] != '\0') {
        loaded = stb_config_load_file(&app->config, app->config.path);
    } else {
        struct stb_config next;
        if (stb_config_load_auto(&next, app->cfg_override)) {
            stb_config_free(&app->config);
            app->config = next;
            loaded = true;
        } else {
            stb_config_free(&next);
        }
    }
    if (!loaded) {
        free(old_font);
        free(old_bold);
        stb_log(STB_LOG_WARN, "SIGHUP config reload failed, keeping previous config");
        return;
    }

    bool font_changed = !opt_str_eq(old_font, app->config.font_path) ||
                        !opt_str_eq(old_bold, app->config.font_bold_path);
    free(old_font);
    free(old_bold);

    if (font_changed || !app->renderer) {
        struct stb_renderer *new_r = stb_renderer_create(&app->config);
        if (new_r) {
            stb_renderer_destroy(app->renderer);
            app->renderer = new_r;
        }
    }

    sync_bars_for_outputs(app);

    for (int i = 0; i < app->output_count; i++) {
        struct stb_bar *bar = app->outputs[i].bar;
        if (!bar) continue;
        if (bar->layer_surface && app->config.height != old_height) {
            bar->configured = false;
            bar->logical_h = app->config.height;
            zwlr_layer_surface_v1_set_size(bar->layer_surface, 0, (uint32_t)app->config.height);
            zwlr_layer_surface_v1_set_exclusive_zone(bar->layer_surface, app->config.height);
            wl_surface_commit(bar->surface);
        }
        bar->hover_idx = -1;
        mark_bar_full_redraw(bar);
    }

    app->show_seconds = app->config.clock_seconds;
    app->bat_detailed = app->config.battery_detailed;
    update_timerfd(app->tfd, &app->config, app->show_seconds);

    app->status_watch_warned = false;
    setup_status_watch(app);
    stb_sysinfo_sync_netlink(&app->sys, app->config.show_net);
    app->sys.wpctl_missing = false;
    app->sys.brightnessctl_missing = false;

    uint64_t now_ms = monotonic_ms();
    bool want_ipc = app->config.use_ipc && !app->standalone_override;
    if (!want_ipc && app->ipc.fd >= 0) {
        stb_ipc_disconnect(&app->ipc);
    } else if (want_ipc && app->ipc.fd < 0) {
        app->ipc_retry_ms = 2000u;
        if (!stb_ipc_connect(&app->ipc, app->sock_override)) {
            app->ipc_next_retry_ms = now_ms + app->ipc_retry_ms;
        }
    }

    app->last_sys_update_ms = now_ms;
    bool probe_audio = app->config.show_volume || app->config.show_mic;
    stb_sysinfo_update(&app->sys, &app->config, true, probe_audio);
    if (probe_audio) {
        app->last_vol_probe_ms = now_ms;
    }

    stb_log(STB_LOG_INFO, "reloaded config on SIGHUP");
}

static void capture_display_snap(const struct stb_app *app, struct stb_display_snap *snap) {
    memset(snap, 0, sizeof(*snap));
    stb_format_clock(&app->config, app->show_seconds, snap->clock_str, sizeof(snap->clock_str));
    if (app->config.show_cpu) {
        snap->cpu_tier = app->sys.cpu_tier;
        snap->show_cpu_pct = app->show_cpu_pct;
        snap->cpu_pct = app->show_cpu_pct ? app->sys.cpu_pct : 0;
    }
    if (app->config.show_ram && app->sys.ram_total_gb > 0.1) {
        snap->ram_shown = true;
        snap->ram_tenths = (int)llround(app->sys.ram_used_gb * 10.0);
    }
    if (app->config.show_net) {
        snap->net_up = app->sys.net_up;
        snap->net_wifi = app->sys.net_wifi;
        snap->vpn_up = app->sys.vpn_up;
    }
    if (app->config.show_battery && app->sys.has_battery) {
        snap->has_battery = true;
        snap->bat_detailed = app->bat_detailed;
        snap->bat_pct = app->sys.bat_pct;
        snap->bat_state = app->sys.bat_state;
        snap->bat_minutes = app->bat_detailed ? app->sys.bat_minutes : -1;
        snap->bat_watts_int = app->bat_detailed
            ? (int)llround(stb_clamp_bat_watts(app->sys.bat_watts)) : 0;
    }
    if (app->config.show_volume && app->sys.has_volume) {
        snap->has_volume = true;
        snap->vol_pct = app->sys.vol_pct;
        snap->vol_muted = app->sys.vol_muted;
    }
    if (app->config.show_mic && app->sys.has_mic) {
        snap->has_mic = true;
        snap->mic_muted = app->sys.mic_muted;
    }
    if (app->config.show_brightness && app->sys.has_brightness) {
        snap->has_brightness = true;
        snap->brightness_pct = app->sys.brightness_pct;
    }
    snprintf(snap->status_text, sizeof(snap->status_text), "%s", app->sys.status_text);
}

/* ---------- Triple-Buffered wl_shm Management ---------- */

static void destroy_shm_slot(struct shm_slot *slot);

static void on_buf_release(void *data, struct wl_buffer *buf) {
    struct shm_slot *slot = data;
    (void)buf;
    slot->busy = false;
    if (slot->destroy_on_release) {
        destroy_shm_slot(slot);
    }
}

static const struct wl_buffer_listener buf_listener = {
    .release = on_buf_release,
};

static void destroy_shm_slot(struct shm_slot *slot) {
    if (slot->buffer) {
        wl_buffer_destroy(slot->buffer);
        slot->buffer = NULL;
    }
    if (slot->data && slot->size > 0) {
        munmap(slot->data, slot->size);
        slot->data = NULL;
    }
    slot->size = 0;
    slot->width = 0;
    slot->height = 0;
    slot->clock_x = 0;
    slot->clock_w = 0;
    slot->busy = false;
    slot->destroy_on_release = false;
    slot->has_valid_frame = false;
    slot->missed_dirty = STB_DIRTY_FULL;
}

static struct shm_slot *acquire_shm_slot(struct stb_bar *bar, int w, int h) {
    if (!bar || !bar->app || !bar->app->shm || w <= 0 || h <= 0) return NULL;
    if ((size_t)w > (size_t)INT32_MAX / 4u) return NULL;
    size_t stride = (size_t)w * 4u;
    if ((size_t)h > (size_t)INT32_MAX / stride) return NULL;
    size_t size = stride * (size_t)h;

    /* Mark any busy slot with mismatched dimensions for deferred cleanup */
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        if (bar->slots[i].busy && bar->slots[i].buffer &&
            (bar->slots[i].width != w || bar->slots[i].height != h)) {
            bar->slots[i].destroy_on_release = true;
        }
    }

    /* Prefer a free slot that already matches the requested dimensions */
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        if (!bar->slots[i].busy && bar->slots[i].buffer &&
            bar->slots[i].width == w && bar->slots[i].height == h) {
            return &bar->slots[i];
        }
    }

    /* Otherwise pick any free slot (never draw into or destroy a busy slot) */
    struct shm_slot *chosen = NULL;
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        if (!bar->slots[i].busy) {
            chosen = &bar->slots[i];
            break;
        }
    }
    if (!chosen) return NULL;

    destroy_shm_slot(chosen);
    int fd = memfd_create("wls-topbar-shm", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return NULL;
    }

    void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return NULL;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(bar->app->shm, fd, (int32_t)size);
    close(fd);
    if (!pool) {
        munmap(map, size);
        return NULL;
    }

    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, w, h, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buf) {
        munmap(map, size);
        return NULL;
    }

    wl_buffer_add_listener(buf, &buf_listener, chosen);
    chosen->buffer = buf;
    chosen->data = map;
    chosen->size = size;
    chosen->width = w;
    chosen->height = h;
    chosen->clock_x = 0;
    chosen->clock_w = 0;
    chosen->busy = false;
    chosen->destroy_on_release = false;
    chosen->has_valid_frame = false;
    chosen->missed_dirty = STB_DIRTY_FULL;
    return chosen;
}

static void on_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    struct stb_bar *bar = data;
    (void)time;
    if (bar->frame_cb == cb) {
        bar->frame_cb = NULL;
    }
    wl_callback_destroy(cb);
}

static const struct wl_callback_listener frame_listener = {
    .done = on_frame_done,
};

static void render_and_commit(struct stb_bar *bar, const char *clock_str) {
    if (!bar || !bar->app) return;
    struct stb_app *app = bar->app;
    if (!bar->configured || bar->logical_w <= 0 || bar->logical_h <= 0 || !app->renderer) {
        return;
    }
    if (bar->frame_cb) {
        return;
    }

    double sc = bar->scale > 0.0 ? bar->scale : 1.0;
    if (sc > 4.0) sc = 4.0;
    int phys_w;
    int phys_h;
    double draw_scale;
    int buf_scale = 1;
    if (bar->viewport) {
        phys_w = (int)llround((double)bar->logical_w * sc);
        phys_h = (int)llround((double)bar->logical_h * sc);
        draw_scale = sc;
    } else {
        buf_scale = (int)ceil(sc);
        if (buf_scale < 1) buf_scale = 1;
        phys_w = bar->logical_w * buf_scale;
        phys_h = bar->logical_h * buf_scale;
        draw_scale = (double)buf_scale;
    }
    if (phys_w < 1) phys_w = 1;
    if (phys_h < 1) phys_h = 1;

    struct shm_slot *slot = acquire_shm_slot(bar, phys_w, phys_h);
    if (!slot) return;

    const struct stb_wm_state *global_wm = effective_wm_state(app);
    struct stb_wm_state out_wm;
    const struct stb_wm_state *wm = global_wm;
    if (global_wm && global_wm->connected && !global_wm->standalone &&
        global_wm->output_len > 0 && bar->output && bar->output->name[0] != '\0') {
        stb_wm_state_for_output(global_wm, bar->output->name, &out_wm);
        wm = &out_wm;
    }
    bool same_dims = bar->has_committed_frame &&
                     phys_w == bar->last_phys_w &&
                     phys_h == bar->last_phys_h;
    unsigned int slot_dirty = slot->has_valid_frame
        ? (bar->dirty_flags | slot->missed_dirty)
        : STB_DIRTY_FULL;
    unsigned int draw_zones = STB_ZONE_ALL;
    int clear_x0 = 0;
    int clear_x1 = phys_w;
    if (same_dims && slot->has_valid_frame) {
        if (slot_dirty == STB_DIRTY_CLOCK && bar->clock_w > 0) {
            int old_cx = slot->clock_w > 0 ? slot->clock_x : bar->clock_x;
            int old_cw = slot->clock_w > 0 ? slot->clock_w : bar->clock_w;
            int cx = 0, cw = 0;
            if (stb_damage_union_x(old_cx, old_cw, bar->clock_x, bar->clock_w,
                                   6, phys_w, &cx, &cw) &&
                (bar->right_x <= 0 || cx + cw < bar->right_x)) {
                draw_zones = STB_ZONE_CENTER;
                clear_x0 = cx;
                clear_x1 = cx + cw;
            }
        } else if (slot_dirty == STB_DIRTY_RIGHT && bar->right_x > 0 &&
                   bar->right_x > bar->clock_x + bar->clock_w) {
            draw_zones = STB_ZONE_RIGHT;
            clear_x0 = bar->clock_x + bar->clock_w + 4;
            if (clear_x0 > bar->right_x) clear_x0 = bar->right_x;
            if (clear_x0 < 0) clear_x0 = 0;
            clear_x1 = phys_w;
        }
    }

    int new_right_x = phys_w;
    stb_renderer_draw_zones(app->renderer, slot->data, phys_w, phys_h, draw_scale,
                            &app->config, wm, &app->sys,
                            clock_str, app->show_cpu_pct, app->bat_detailed,
                            bar->hover_idx, draw_zones, clear_x0, clear_x1,
                            &new_right_x, bar->hits, &bar->hit_count);

    /* Extract new hover & clock physical-pixel spans from rendered hitboxes */
    int new_hx = 0, new_hw = 0;
    if (bar->hover_idx >= 0 && bar->hover_idx < bar->hit_count) {
        const struct stb_hitbox *hh = &bar->hits[bar->hover_idx];
        if (hh->px1 > hh->px0) {
            new_hx = hh->px0;
            new_hw = hh->px1 - hh->px0;
        }
    }
    int new_cx = 0, new_cw = 0;
    for (int i = 0; i < bar->hit_count; i++) {
        if (bar->hits[i].kind == STB_HIT_CLOCK && bar->hits[i].px1 > bar->hits[i].px0) {
            new_cx = bar->hits[i].px0;
            new_cw = bar->hits[i].px1 - bar->hits[i].px0;
            break;
        }
    }

    /* Compute minimal horizontal damage rect; always fall back to full bar
     * on first frame, resize, or layout change. */
    int dmg_x = 0;
    int dmg_w = phys_w;
    if (same_dims && bar->dirty_flags == STB_DIRTY_HOVER) {
        if (!stb_damage_union_x(bar->prev_hover_x, bar->prev_hover_w,
                                new_hx, new_hw, 2, phys_w, &dmg_x, &dmg_w)) {
            dmg_x = 0;
            dmg_w = phys_w;
        }
    } else if (same_dims && bar->dirty_flags == STB_DIRTY_CLOCK &&
               bar->clock_w > 0 && new_cw > 0) {
        if (!stb_damage_union_x(bar->clock_x, bar->clock_w,
                                new_cx, new_cw, 2, phys_w, &dmg_x, &dmg_w)) {
            dmg_x = 0;
            dmg_w = phys_w;
        }
    } else if (same_dims && bar->dirty_flags == STB_DIRTY_RIGHT && bar->right_x > 0) {
        int rx0 = bar->right_x < new_right_x ? bar->right_x : new_right_x;
        if (!stb_damage_union_x(rx0, phys_w - rx0, new_right_x, phys_w - new_right_x,
                                4, phys_w, &dmg_x, &dmg_w)) {
            dmg_x = 0;
            dmg_w = phys_w;
        }
    }

    if (bar->viewport) {
        wp_viewport_set_destination(bar->viewport, bar->logical_w, bar->logical_h);
    } else {
        wl_surface_set_buffer_scale(bar->surface, buf_scale);
    }

    bar->frame_cb = wl_surface_frame(bar->surface);
    if (bar->frame_cb) {
        wl_callback_add_listener(bar->frame_cb, &frame_listener, bar);
    }

    slot->busy = true;
    slot->has_valid_frame = true;
    slot->missed_dirty = STB_DIRTY_NONE;
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        if (&bar->slots[i] != slot && bar->slots[i].has_valid_frame) {
            bar->slots[i].missed_dirty |= bar->dirty_flags;
        }
    }
    wl_surface_attach(bar->surface, slot->buffer, 0, 0);
    wl_surface_damage_buffer(bar->surface, dmg_x, 0, dmg_w, phys_h);
    wl_surface_commit(bar->surface);
    wl_display_flush(app->display);

    bar->has_committed_frame = true;
    bar->last_phys_w = phys_w;
    bar->last_phys_h = phys_h;
    bar->prev_hover_x = new_hx;
    bar->prev_hover_w = new_hw;
    bar->clock_x = new_cx;
    bar->clock_w = new_cw;
    if (draw_zones & STB_ZONE_CENTER) {
        slot->clock_x = new_cx;
        slot->clock_w = new_cw;
    }
    if (draw_zones & STB_ZONE_RIGHT) {
        bar->right_x = new_right_x;
        bar->right_logical_x = (int)llround((double)new_right_x / draw_scale);
    }
    bar->needs_redraw = false;
    bar->dirty_flags = STB_DIRTY_NONE;

    if (app->ptr_bar == bar) {
        int recomputed = hit_at(bar, app->ptr_x);
        if (recomputed != bar->hover_idx) {
            bar->hover_idx = recomputed;
            bar->needs_redraw = true;
            bar->dirty_flags |= STB_DIRTY_HOVER;
            sync_cursor_shape(app, recomputed);
        }
    }
}

/* ---------- Pointer Hit-Testing & Micro-Interactions ---------- */

static int hit_at(const struct stb_bar *bar, double x) {
    if (!bar) return -1;
    int ix = (int)llround(x);
    for (int i = 0; i < bar->hit_count; i++) {
        if (ix >= bar->hits[i].x0 && ix < bar->hits[i].x1) {
            return i;
        }
    }
    return -1;
}

static void sync_cursor_shape(struct stb_app *app, int hover_idx) {
    if (!app || !app->cursor_shape_dev || !app->ptr_bar) return;
    uint32_t shape = (hover_idx >= 0)
        ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
        : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    wp_cursor_shape_device_v1_set_shape(app->cursor_shape_dev, app->ptr_enter_serial, shape);
}

static void update_hover(struct stb_bar *bar, bool inside, double x) {
    if (!bar) return;
    int next = inside ? hit_at(bar, x) : -1;
    if (next != bar->hover_idx) {
        bar->hover_idx = next;
        bar->needs_redraw = true;
        bar->dirty_flags |= STB_DIRTY_HOVER;
        if (inside && bar->app) {
            sync_cursor_shape(bar->app, next);
        }
        if (next >= 0 && next < bar->hit_count &&
            bar->hits[next].kind == STB_HIT_VOLUME &&
            bar->app && bar->app->config.show_volume) {
            uint64_t now = monotonic_ms();
            if (now - bar->app->last_vol_probe_ms >= 2000u) {
                bar->app->last_vol_probe_ms = now;
                stb_sysinfo_probe_volume_async(&bar->app->sys);
            }
        }
    }
}

static void on_ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                         struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy) {
    struct stb_app *app = data;
    (void)ptr;
    struct stb_bar *bar = find_bar_by_surface(app, surf);
    if (app->ptr_bar && app->ptr_bar != bar) {
        update_hover(app->ptr_bar, false, 0.0);
    }
    app->ptr_bar = bar;
    app->ptr_enter_serial = serial;
    if (!bar) return;
    app->ptr_x = wl_fixed_to_double(sx);
    app->ptr_y = wl_fixed_to_double(sy);
    update_hover(bar, true, app->ptr_x);
    sync_cursor_shape(app, bar->hover_idx);
}

static void on_ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                         struct wl_surface *surf) {
    struct stb_app *app = data;
    (void)ptr; (void)serial;
    struct stb_bar *bar = find_bar_by_surface(app, surf);
    if (!bar) bar = app->ptr_bar;
    if (bar) {
        update_hover(bar, false, 0.0);
    }
    if (app->ptr_bar == bar) {
        app->ptr_bar = NULL;
    }
    app->axis_accum = 0.0;
    app->axis_discrete_pending = 0;
    app->axis_got_discrete = false;
}

static void on_ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                          wl_fixed_t sx, wl_fixed_t sy) {
    struct stb_app *app = data;
    (void)ptr; (void)time;
    if (!app->ptr_bar) return;
    app->ptr_x = wl_fixed_to_double(sx);
    app->ptr_y = wl_fixed_to_double(sy);
    update_hover(app->ptr_bar, true, app->ptr_x);
}

static void send_ipc_action(struct stb_app *app, const char *cmd) {
    if (!app || !cmd) return;
    bool was_connected = (app->ipc.fd >= 0);
    if (!stb_ipc_send_action(&app->ipc, cmd) && was_connected && app->ipc.fd < 0) {
        app->ipc_retry_ms = 2000u;
        app->ipc_next_retry_ms = monotonic_ms() + app->ipc_retry_ms;
        mark_all_bars_redraw(app);
    }
}

static void on_ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                          uint32_t time, uint32_t button, uint32_t state) {
    struct stb_app *app = data;
    (void)ptr; (void)serial; (void)time;
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;

    struct stb_bar *bar = app->ptr_bar;
    if (!bar) return;

    int idx = hit_at(bar, app->ptr_x);
    if (idx < 0 || idx >= bar->hit_count) return;
    const struct stb_hitbox *h = &bar->hits[idx];

    switch (h->kind) {
    case STB_HIT_BRAND:
        if (button == 0x110u /* BTN_LEFT */) {
            send_ipc_action(app, "toggle-overview");
        } else if (button == 0x111u /* BTN_RIGHT */) {
            send_ipc_action(app, "show-hotkeys");
        }
        break;
    case STB_HIT_TITLE:
        if (button == 0x110u /* BTN_LEFT */) {
            send_ipc_action(app, "center-column");
        } else if (button == 0x112u /* BTN_MIDDLE */) {
            send_ipc_action(app, "close");
        }
        break;
    case STB_HIT_WORKSPACE:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->ipc.state.connected) {
                char cmd[48];
                snprintf(cmd, sizeof(cmd), "focus-workspace %d", h->index);
                send_ipc_action(app, cmd);
            } else if (stb_wl_wm_activate_workspace(app->wl_wm, h->index)) {
                wl_display_flush(app->display);
            }
        }
        break;
    case STB_HIT_CLOCK:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->config.on_click_clock) {
                spawn_shell_hook(app, app->config.on_click_clock);
            } else {
                app->show_seconds = !app->show_seconds;
                update_timerfd(app->tfd, &app->config, app->show_seconds);
                mark_all_bars_redraw(app);
            }
        }
        break;
    case STB_HIT_VOLUME:
        if (button == 0x110u /* BTN_LEFT */ && app->config.on_click_volume) {
            spawn_shell_hook(app, app->config.on_click_volume);
        } else if (button == 0x110u || button == 0x112u) {
            stb_sysinfo_toggle_mute(&app->sys);
        }
        break;
    case STB_HIT_MIC:
        if (button == 0x110u /* BTN_LEFT */ || button == 0x112u /* BTN_MIDDLE */) {
            stb_sysinfo_toggle_mic_mute(&app->sys);
        }
        break;
    case STB_HIT_KB_LAYOUT:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->config.on_click_kb_layout) {
                spawn_shell_hook(app, app->config.on_click_kb_layout);
            } else {
                send_ipc_action(app, "switch-kb-layout");
            }
        }
        break;
    case STB_HIT_STATUS:
        if (button == 0x110u /* BTN_LEFT */ && app->config.on_click_status) {
            spawn_shell_hook(app, app->config.on_click_status);
        }
        break;
    case STB_HIT_OUTPUT:
        if (button == 0x110u /* BTN_LEFT */) {
            send_ipc_action(app, "focus-output next");
        }
        break;
    case STB_HIT_SCRATCHPAD:
        if (button == 0x110u /* BTN_LEFT */) {
            send_ipc_action(app, "toggle-scratchpad");
        }
        break;
    case STB_HIT_BRIGHTNESS:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->config.on_click_brightness) {
                spawn_shell_hook(app, app->config.on_click_brightness);
            }
            if (stb_sysinfo_refresh_brightness(&app->sys)) {
                mark_all_bars_redraw(app);
            }
        }
        break;
    case STB_HIT_NET:
        if (button == 0x110u /* BTN_LEFT */ && app->config.on_click_wifi) {
            spawn_shell_hook(app, app->config.on_click_wifi);
        }
        break;
    case STB_HIT_RAM:
        if (button == 0x110u /* BTN_LEFT */ && app->config.on_click_ram) {
            spawn_shell_hook(app, app->config.on_click_ram);
        }
        break;
    case STB_HIT_CPU:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->config.on_click_cpu) {
                spawn_shell_hook(app, app->config.on_click_cpu);
            } else {
                app->show_cpu_pct = !app->show_cpu_pct;
                mark_all_bars_redraw(app);
            }
        }
        break;
    case STB_HIT_BATTERY:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->config.on_click_battery) {
                spawn_shell_hook(app, app->config.on_click_battery);
            } else {
                app->bat_detailed = !app->bat_detailed;
                mark_all_bars_redraw(app);
            }
        }
        break;
    default:
        break;
    }
}

static void handle_scroll_frame(struct stb_app *app) {
    struct stb_bar *bar = app->ptr_bar;
    if (!bar) return;

    int steps = 0;
    if (app->axis_got_discrete) {
        steps = app->axis_discrete_pending;
        app->axis_discrete_pending = 0;
        app->axis_got_discrete = false;
        app->axis_accum = 0.0;
    } else {
        while (app->axis_accum >= STB_SCROLL_THRESH) {
            steps++;
            app->axis_accum -= STB_SCROLL_THRESH;
        }
        while (app->axis_accum <= -STB_SCROLL_THRESH) {
            steps--;
            app->axis_accum += STB_SCROLL_THRESH;
        }
    }
    if (steps == 0) return;

    uint64_t now = monotonic_ms();
    if (now - app->last_scroll_ms < STB_SCROLL_MIN_MS) return;
    app->last_scroll_ms = now;

    int dir = steps > 0 ? 1 : -1;
    int idx = hit_at(bar, app->ptr_x);
    if (idx >= 0 && idx < bar->hit_count) {
        if (bar->hits[idx].kind == STB_HIT_VOLUME) {
            stb_sysinfo_adjust_volume(&app->sys, dir < 0 ? 5 : -5);
            return;
        }
        if (bar->hits[idx].kind == STB_HIT_BRIGHTNESS) {
            stb_sysinfo_adjust_brightness(&app->sys, dir < 0 ? 5 : -5);
            return;
        }
        if (bar->hits[idx].kind == STB_HIT_WORKSPACE) {
            if (app->ipc.state.connected) {
                send_ipc_action(app, dir > 0 ? "workspace-down" : "workspace-up");
            } else {
                const struct stb_wm_state *wl = stb_wl_wm_state(app->wl_wm);
                if (wl && wl->connected && wl->ws_len > 1) {
                    int target = wl->workspace_index + (dir > 0 ? 1 : -1);
                    if (target >= 0 && target < wl->ws_len &&
                        stb_wl_wm_activate_workspace(app->wl_wm, target)) {
                        wl_display_flush(app->display);
                    }
                }
            }
            return;
        }
        return; /* Never misfire column pan over Clock/CPU/RAM/Net/Battery/Status or other hitboxes */
    }
    /* Ignore scroll over non-clickable right-zone widgets (e.g. RAM/Net/Status without on_click_*) */
    if (bar->right_logical_x > 0 && (int)llround(app->ptr_x) >= bar->right_logical_x) {
        return;
    }
    /* Scrolling on empty bar background smoothly pans left/right across the wls-wm strip */
    if (app->ipc.state.connected) {
        send_ipc_action(app, dir > 0 ? "focus-right" : "focus-left");
    }
}

static void on_ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                        uint32_t axis, wl_fixed_t value) {
    struct stb_app *app = data;
    (void)ptr; (void)time;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    app->axis_accum += wl_fixed_to_double(value);
    if (app->seat_ver < 5u) {
        handle_scroll_frame(app);
    }
}

static void on_ptr_frame(void *data, struct wl_pointer *p) {
    struct stb_app *app = data;
    (void)p;
    handle_scroll_frame(app);
}

static void on_ptr_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }

static void on_ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t t, uint32_t axis) {
    struct stb_app *app = data;
    (void)p; (void)t;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        app->axis_accum = 0.0;
    }
}

static void on_ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t discrete) {
    struct stb_app *app = data;
    (void)p;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    app->axis_discrete_pending += discrete;
    app->axis_got_discrete = true;
}

static const struct wl_pointer_listener ptr_listener = {
    .enter = on_ptr_enter,
    .leave = on_ptr_leave,
    .motion = on_ptr_motion,
    .button = on_ptr_button,
    .axis = on_ptr_axis,
    .frame = on_ptr_frame,
    .axis_source = on_ptr_axis_source,
    .axis_stop = on_ptr_axis_stop,
    .axis_discrete = on_ptr_axis_discrete,
};

static void on_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    struct stb_app *app = data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !app->pointer) {
        app->pointer = wl_seat_get_pointer(seat);
        if (app->pointer) {
            wl_pointer_add_listener(app->pointer, &ptr_listener, app);
            if (app->cursor_shape_mgr && !app->cursor_shape_dev) {
                app->cursor_shape_dev = wp_cursor_shape_manager_v1_get_pointer(
                    app->cursor_shape_mgr, app->pointer);
            }
        }
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && app->pointer) {
        if (app->ptr_bar) {
            update_hover(app->ptr_bar, false, 0.0);
            app->ptr_bar = NULL;
        }
        if (app->cursor_shape_dev) {
            wp_cursor_shape_device_v1_destroy(app->cursor_shape_dev);
            app->cursor_shape_dev = NULL;
        }
        app->axis_accum = 0.0;
        app->axis_discrete_pending = 0;
        app->axis_got_discrete = false;
        if (app->seat_ver >= 3u) {
            wl_pointer_release(app->pointer);
        } else {
            wl_pointer_destroy(app->pointer);
        }
        app->pointer = NULL;
    }
}
static void on_seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }

static const struct wl_seat_listener seat_listener = {
    .capabilities = on_seat_caps,
    .name = on_seat_name,
};

/* ---------- Layer Shell & Fractional Scale Callbacks ---------- */

static void on_layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                               uint32_t serial, uint32_t w, uint32_t h) {
    struct stb_bar *bar = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    if (w > 0) {
        if (w > 16384u) w = 16384u;
        bar->logical_w = (int)w;
    }
    if (h > 0) {
        if (h > 512u) h = 512u;
        bar->logical_h = (int)h;
    }
    bar->configured = true;
    mark_bar_full_redraw(bar);
}

static void on_layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    struct stb_bar *bar = data;
    (void)ls;
    /* Output closed or layer surface revoked: clean up this bar and stay running */
    destroy_bar(bar);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = on_layer_configure,
    .closed = on_layer_closed,
};

static void on_preferred_scale(void *data, struct wp_fractional_scale_v1 *fs, uint32_t scale120) {
    struct stb_bar *bar = data;
    (void)fs;
    bar->has_fscale = true;
    double next = (double)scale120 / 120.0;
    if (next >= 0.5 && next <= 4.0 && fabs(next - bar->scale) > 1e-3) {
        bar->scale = next;
        mark_bar_full_redraw(bar);
    }
}

static const struct wp_fractional_scale_v1_listener fscale_listener = {
    .preferred_scale = on_preferred_scale,
};

static void on_surface_enter(void *data, struct wl_surface *surf, struct wl_output *output) {
    struct stb_bar *bar = data;
    (void)surf;
    if (!bar || !bar->app || bar->has_fscale) return;
    struct stb_app *app = bar->app;
    for (int i = 0; i < app->output_count; i++) {
        if (app->outputs[i].wl_out == output && app->outputs[i].scale >= 1) {
            double next = (double)app->outputs[i].scale;
            if (fabs(next - bar->scale) > 1e-3) {
                bar->scale = next;
                mark_bar_full_redraw(bar);
            }
            break;
        }
    }
}

static void on_surface_leave(void *data, struct wl_surface *surf, struct wl_output *output) {
    (void)data; (void)surf; (void)output;
}

static const struct wl_surface_listener surface_listener = {
    .enter = on_surface_enter,
    .leave = on_surface_leave,
};

static void destroy_bar(struct stb_bar *bar) {
    if (!bar) return;
    struct stb_app *app = bar->app;
    if (app && app->ptr_bar == bar) {
        app->ptr_bar = NULL;
        app->axis_accum = 0.0;
        app->axis_discrete_pending = 0;
        app->axis_got_discrete = false;
    }
    if (bar->frame_cb) {
        wl_callback_destroy(bar->frame_cb);
        bar->frame_cb = NULL;
    }
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        destroy_shm_slot(&bar->slots[i]);
    }
    if (bar->viewport) {
        wp_viewport_destroy(bar->viewport);
        bar->viewport = NULL;
    }
    if (bar->fscale) {
        wp_fractional_scale_v1_destroy(bar->fscale);
        bar->fscale = NULL;
    }
    if (bar->layer_surface) {
        zwlr_layer_surface_v1_destroy(bar->layer_surface);
        bar->layer_surface = NULL;
    }
    if (bar->surface) {
        wl_surface_destroy(bar->surface);
        bar->surface = NULL;
    }
    if (bar->output && bar->output->bar == bar) {
        bar->output->bar = NULL;
    }
    free(bar);
}

static void create_bar_for_output(struct stb_app *app, struct stb_output *out) {
    if (!app || !out || !out->wl_out || out->bar) return;
    if (!app->compositor || !app->shm || !app->layer_shell) return;

    struct stb_bar *bar = calloc(1, sizeof(*bar));
    if (!bar) return;
    bar->app = app;
    bar->output = out;
    bar->logical_h = app->config.height;
    bar->scale = out->scale >= 1 ? (double)out->scale : 1.0;
    bar->hover_idx = -1;

    bar->surface = wl_compositor_create_surface(app->compositor);
    if (!bar->surface) {
        free(bar);
        return;
    }
    wl_surface_add_listener(bar->surface, &surface_listener, bar);

    bar->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        app->layer_shell, bar->surface, out->wl_out,
        ZWLR_LAYER_SHELL_V1_LAYER_TOP, "wls-topbar");
    if (!bar->layer_surface) {
        destroy_bar(bar);
        return;
    }

    zwlr_layer_surface_v1_set_anchor(
        bar->layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(bar->layer_surface, 0, (uint32_t)app->config.height);
    zwlr_layer_surface_v1_set_exclusive_zone(bar->layer_surface, app->config.height);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        bar->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(bar->layer_surface, &layer_listener, bar);

    if (app->fscale_mgr) {
        bar->fscale = wp_fractional_scale_manager_v1_get_fractional_scale(app->fscale_mgr, bar->surface);
        if (bar->fscale) {
            wp_fractional_scale_v1_add_listener(bar->fscale, &fscale_listener, bar);
        }
    }
    if (app->viewporter) {
        bar->viewport = wp_viewporter_get_viewport(app->viewporter, bar->surface);
    }

    out->bar = bar;
    wl_surface_commit(bar->surface);
    wl_display_flush(app->display);
}

/* ---------- Output Listeners ---------- */

static void on_output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
                               int32_t pw, int32_t ph, int32_t sp,
                               const char *make, const char *model, int32_t tr) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)sp; (void)make; (void)model; (void)tr;
}
static void on_output_mode(void *d, struct wl_output *o, uint32_t flags,
                           int32_t w, int32_t h, int32_t refresh) {
    (void)d; (void)o; (void)flags; (void)w; (void)h; (void)refresh;
}

static void on_output_done(void *data, struct wl_output *wl_out) {
    struct stb_output *out = data;
    (void)wl_out;
    out->done = true;
    if (out->app->ready_for_bars && !out->bar && output_matches_filter(out->app, out)) {
        create_bar_for_output(out->app, out);
    }
}

static void on_output_scale(void *data, struct wl_output *wl_out, int32_t factor) {
    struct stb_output *out = data;
    (void)wl_out;
    if (factor < 1) factor = 1;
    if (factor > 4) factor = 4;
    out->scale = factor;
    if (out->bar && !out->bar->has_fscale) {
        double next = (double)factor;
        if (fabs(next - out->bar->scale) > 1e-3) {
            out->bar->scale = next;
            mark_bar_full_redraw(out->bar);
        }
    }
}

static void on_output_name(void *data, struct wl_output *wl_out, const char *name) {
    struct stb_output *out = data;
    (void)wl_out;
    snprintf(out->name, sizeof(out->name), "%s", name ? name : "");
    if (out->done && out->app->ready_for_bars && !out->bar && output_matches_filter(out->app, out)) {
        create_bar_for_output(out->app, out);
    }
}

static void on_output_description(void *d, struct wl_output *o, const char *desc) {
    (void)d; (void)o; (void)desc;
}

static const struct wl_output_listener output_listener = {
    .geometry = on_output_geometry,
    .mode = on_output_mode,
    .done = on_output_done,
    .scale = on_output_scale,
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
    .name = on_output_name,
#endif
#ifdef WL_OUTPUT_DESCRIPTION_SINCE_VERSION
    .description = on_output_description,
#endif
};

static void release_wl_output(struct wl_output *wl_out, uint32_t ver) {
    if (!wl_out) return;
#ifdef WL_OUTPUT_RELEASE_SINCE_VERSION
    if (ver >= WL_OUTPUT_RELEASE_SINCE_VERSION) {
        wl_output_release(wl_out);
        return;
    }
#endif
    (void)ver;
    wl_output_destroy(wl_out);
}

static void release_wl_seat(struct stb_app *app) {
    if (!app) return;
    if (app->ptr_bar) {
        update_hover(app->ptr_bar, false, 0.0);
        app->ptr_bar = NULL;
    }
    app->axis_accum = 0.0;
    app->axis_discrete_pending = 0;
    app->axis_got_discrete = false;
    if (app->cursor_shape_dev) {
        wp_cursor_shape_device_v1_destroy(app->cursor_shape_dev);
        app->cursor_shape_dev = NULL;
    }
    if (app->pointer) {
        if (app->seat_ver >= 3u) wl_pointer_release(app->pointer);
        else wl_pointer_destroy(app->pointer);
        app->pointer = NULL;
    }
    if (app->seat) {
#ifdef WL_SEAT_RELEASE_SINCE_VERSION
        if (app->seat_ver >= WL_SEAT_RELEASE_SINCE_VERSION) {
            wl_seat_release(app->seat);
        } else
#endif
        {
            wl_seat_destroy(app->seat);
        }
        app->seat = NULL;
    }
    app->seat_name = 0;
    app->seat_ver = 0;
}

/* ---------- Wayland Registry ---------- */

static void on_global(void *data, struct wl_registry *reg,
                      uint32_t name, const char *iface, uint32_t ver) {
    struct stb_app *app = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        if (!app->compositor) {
            app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
        }
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        if (!app->shm) {
            app->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
        }
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        if (!app->seat) {
            app->seat_name = name;
            app->seat_ver = ver < 5 ? ver : 5;
            app->seat = wl_registry_bind(reg, name, &wl_seat_interface, app->seat_ver);
            if (app->seat) {
                wl_seat_add_listener(app->seat, &seat_listener, app);
            }
        }
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        struct stb_output *out = NULL;
        for (int i = 0; i < app->output_count; i++) {
            if (!app->outputs[i].wl_out) {
                out = &app->outputs[i];
                break;
            }
        }
        if (!out && app->output_count < STB_MAX_OUTPUTS) {
            out = &app->outputs[app->output_count++];
        }
        if (out) {
            uint32_t out_ver = ver < 4 ? ver : 4;
            out->app = app;
            out->global_name = name;
            out->ver = out_ver;
            out->name[0] = '\0';
            out->scale = 1;
            out->done = false;
            out->bar = NULL;
            out->wl_out = wl_registry_bind(reg, name, &wl_output_interface, out_ver);
            if (out->wl_out) {
                wl_output_add_listener(out->wl_out, &output_listener, out);
                if (out_ver < 2 && app->ready_for_bars && output_matches_filter(app, out)) {
                    create_bar_for_output(app, out);
                }
            }
        }
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        if (!app->layer_shell) {
            app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface,
                                                ver < 4 ? ver : 4);
        }
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        if (!app->fscale_mgr) {
            app->fscale_mgr = wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1);
        }
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        if (!app->viewporter) {
            app->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
        }
    } else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
        if (!app->cursor_shape_mgr) {
            app->cursor_shape_mgr = wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1);
            if (app->cursor_shape_mgr && app->pointer && !app->cursor_shape_dev) {
                app->cursor_shape_dev = wp_cursor_shape_manager_v1_get_pointer(
                    app->cursor_shape_mgr, app->pointer);
            }
        }
    } else if (app->wl_wm) {
        (void)stb_wl_wm_try_bind(app->wl_wm, reg, name, iface, ver);
    }
}

static void on_global_remove(void *data, struct wl_registry *r, uint32_t name) {
    struct stb_app *app = data;
    (void)r;
    if (app->seat && app->seat_name == name) {
        release_wl_seat(app);
        return;
    }
    for (int i = 0; i < app->output_count; i++) {
        if (app->outputs[i].global_name == name && app->outputs[i].wl_out) {
            if (app->outputs[i].bar) {
                destroy_bar(app->outputs[i].bar);
            }
            release_wl_output(app->outputs[i].wl_out, app->outputs[i].ver);
            app->outputs[i].wl_out = NULL;
            app->outputs[i].global_name = 0;
            app->outputs[i].ver = 0;
            app->outputs[i].name[0] = '\0';
            app->outputs[i].scale = 1;
            app->outputs[i].done = false;
            break;
        }
    }
}

static const struct wl_registry_listener reg_listener = {
    .global = on_global,
    .global_remove = on_global_remove,
};

/* ---------- Main ---------- */

static int run_check_config(const char *cfg_path) {
    struct stb_config cfg;
    stb_config_init_defaults(&cfg);

    const char *target = cfg_path;
    if (!target || target[0] == '\0') {
        const char *env = getenv("WLS_TOPBAR_CONFIG");
        if (!env || env[0] == '\0') env = getenv("SCROLLTB_CONFIG");
        if (env && env[0] != '\0') target = env;
    }

    char default_path[560];
    if (!target || target[0] == '\0') {
        const char *xdg = getenv("XDG_CONFIG_HOME");
        const char *home = getenv("HOME");
        if (xdg && xdg[0] != '\0') {
            snprintf(default_path, sizeof(default_path), "%s/wls-topbar/config.conf", xdg);
        } else if (home && home[0] != '\0') {
            snprintf(default_path, sizeof(default_path), "%s/.config/wls-topbar/config.conf", home);
        } else {
            default_path[0] = '\0';
        }
        if (default_path[0] == '\0' || access(default_path, F_OK) != 0) {
            printf("wls-topbar: config OK (no config file present; built-in defaults valid)\n");
            stb_config_free(&cfg);
            return 0;
        }
        target = default_path;
    }

    if (!stb_config_load_file(&cfg, target)) {
        stb_config_free(&cfg);
        return 1;
    }
    printf("wls-topbar: config OK (%s)\n", target);
    stb_config_free(&cfg);
    return 0;
}

static int acquire_instance_lock(bool *already_running) {
    if (already_running) *already_running = false;
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || xdg[0] == '\0') return -1;
    const char *wd = getenv("WAYLAND_DISPLAY");
    if (!wd || wd[0] == '\0') wd = "wayland-0";

    char safe_wd[64];
    size_t si = 0;
    for (size_t i = 0; wd[i] != '\0' && si + 1 < sizeof(safe_wd); i++) {
        unsigned char c = (unsigned char)wd[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.') {
            safe_wd[si++] = (char)c;
        } else {
            safe_wd[si++] = '_';
        }
    }
    safe_wd[si] = '\0';
    if (safe_wd[0] == '\0' || strcmp(safe_wd, ".") == 0 || strcmp(safe_wd, "..") == 0) {
        snprintf(safe_wd, sizeof(safe_wd), "wayland-0");
    }

    char lock_path[512];
    int n = snprintf(lock_path, sizeof(lock_path), "%s/wls-topbar-%s.lock", xdg, safe_wd);
    if (n <= 0 || (size_t)n >= sizeof(lock_path)) return -1;

    int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            stb_log(STB_LOG_INFO, "another wls-topbar instance is already running for %s; exiting",
                    safe_wd);
            if (already_running) *already_running = true;
        }
        close(fd);
        return -1;
    }
    return fd;
}

static void clamp_timeout_ms(int *cur, int cand) {
    if (cand < 0) return;
    if (*cur < 0 || cand < *cur) *cur = cand;
}

int main(int argc, char **argv) {
    stb_log_init();

    const char *cfg_path = NULL;
    const char *sock_path = NULL;
    const char *out_override = NULL;
    bool standalone_cli = false;
    bool check_config = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "wls-topbar: %s requires a path argument\n", argv[i]);
                return 1;
            }
            cfg_path = argv[++i];
        } else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--socket") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "wls-topbar: %s requires a socket path\n", argv[i]);
                return 1;
            }
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "wls-topbar: %s requires an output name\n", argv[i]);
                return 1;
            }
            out_override = argv[++i];
        } else if (strcmp(argv[i], "--standalone") == 0) {
            standalone_cli = true;
        } else if (strcmp(argv[i], "--check-config") == 0) {
            check_config = true;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "-V") == 0 ||
                   strcmp(argv[i], "--version") == 0) {
            printf("wls-topbar %s\n", WLS_TOPBAR_VERSION);
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf(
                "Usage: wls-topbar [OPTIONS]\n"
                "\n"
                "Wayland Simple Topbar — minimal macOS-inspired Wayland top bar.\n"
                "\n"
                "Options:\n"
                "  -c, --config PATH    Load configuration from PATH\n"
                "  -s, --socket PATH    Connect to wls-wm IPC socket at PATH\n"
                "  -o, --output NAME    Target a specific Wayland output (bypasses single-instance lock)\n"
                "      --standalone     Disable wls-wm IPC and use ext-workspace/foreign-toplevel\n"
                "      --check-config   Validate configuration and exit without connecting to Wayland\n"
                "  -v, -V, --version    Print version and exit\n"
                "  -h, --help           Print this help message and exit\n");
            return 0;
        } else {
            fprintf(stderr, "wls-topbar: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    if (check_config) {
        return run_check_config(cfg_path);
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    int exit_code = 0;
    struct stb_app app;
    memset(&app, 0, sizeof(app));
    app.running = true;
    app.tfd = -1;
    app.rt_tfd = -1;
    app.sfd = -1;
    app.lock_fd = -1;
    app.status_ifd = -1;
    app.status_wd = -1;
    app.ipc_retry_ms = 2000u;
    app.cfg_override = cfg_path;
    app.sock_override = sock_path;
    app.output_override = out_override;
    app.standalone_override = standalone_cli;

    if (!out_override) {
        bool already_running = false;
        app.lock_fd = acquire_instance_lock(&already_running);
        if (already_running) {
            return 0;
        }
    }

    {
        sigset_t sig_mask;
        sigemptyset(&sig_mask);
        sigaddset(&sig_mask, SIGUSR1);
        sigaddset(&sig_mask, SIGHUP);
        sigaddset(&sig_mask, SIGCHLD);
        sigaddset(&sig_mask, SIGINT);
        sigaddset(&sig_mask, SIGTERM);
        if (sigprocmask(SIG_BLOCK, &sig_mask, NULL) == 0) {
            app.sfd = signalfd(-1, &sig_mask, SFD_NONBLOCK | SFD_CLOEXEC);
            if (app.sfd < 0) {
                stb_log(STB_LOG_WARN, "signalfd() failed (%s); falling back to signal handlers",
                        strerror(errno));
                (void)sigprocmask(SIG_UNBLOCK, &sig_mask, NULL);
                signal(SIGHUP, on_sig_hup);
                signal(SIGUSR1, on_sig_usr1);
            }
        } else {
            signal(SIGHUP, on_sig_hup);
            signal(SIGUSR1, on_sig_usr1);
        }
    }

    if (!stb_config_load_auto(&app.config, cfg_path)) {
        if (cfg_path) {
            stb_log(STB_LOG_ERROR, "failed to load explicit config '%s'", cfg_path);
            if (app.sfd >= 0) close(app.sfd);
            if (app.lock_fd >= 0) close(app.lock_fd);
            stb_config_free(&app.config);
            return 1;
        }
        stb_log(STB_LOG_WARN, "failed to load config; continuing with built-in defaults");
    }
    app.show_seconds = app.config.clock_seconds;
    app.bat_detailed = app.config.battery_detailed;

    app.renderer = stb_renderer_create(&app.config);
    if (!app.renderer) {
        if (app.sfd >= 0) close(app.sfd);
        if (app.lock_fd >= 0) close(app.lock_fd);
        stb_config_free(&app.config);
        return 1;
    }

    stb_sysinfo_init_cfg(&app.sys, &app.config);
    setup_status_watch(&app);
    stb_ipc_init(&app.ipc);
    app.wl_wm = stb_wl_wm_create(on_wl_wm_change, &app);
    bool want_ipc = app.config.use_ipc && !app.standalone_override;
    if (want_ipc && !stb_ipc_connect(&app.ipc, app.sock_override)) {
        app.ipc_next_retry_ms = monotonic_ms() + app.ipc_retry_ms;
        app.ipc_retry_ms *= 2u;
    }

    bool interrupted = false;
    for (int attempt = 0; attempt < 5; attempt++) {
        app.display = wl_display_connect(NULL);
        if (app.display) break;
        if (g_stop) {
            interrupted = true;
            break;
        }
        if (attempt + 1 < 5) {
            stb_log(STB_LOG_DEBUG, "wl_display_connect() attempt %d/5 failed (%s), retrying in 100ms",
                    attempt + 1, strerror(errno));
            if (app.sfd >= 0) {
                struct pollfd spfd = { .fd = app.sfd, .events = POLLIN };
                if (poll(&spfd, 1, 100) > 0) {
                    struct signalfd_siginfo ssi;
                    while (read(app.sfd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi)) {
                        if (ssi.ssi_signo == SIGINT || ssi.ssi_signo == SIGTERM) {
                            interrupted = true;
                        }
                    }
                    if (interrupted) break;
                }
            } else {
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000L };
                (void)nanosleep(&ts, NULL);
                if (g_stop) {
                    interrupted = true;
                    break;
                }
            }
        }
    }
    if (!app.display) {
        if (!interrupted) {
            stb_log(STB_LOG_ERROR, "failed to connect to Wayland display: %s", strerror(errno));
        }
        close_status_watch(&app);
        if (app.sfd >= 0) close(app.sfd);
        if (app.lock_fd >= 0) close(app.lock_fd);
        if (app.wl_wm) stb_wl_wm_destroy(app.wl_wm);
        stb_sysinfo_destroy(&app.sys);
        stb_ipc_disconnect(&app.ipc);
        stb_renderer_destroy(app.renderer);
        stb_config_free(&app.config);
        return interrupted ? 0 : 1;
    }

    app.registry = wl_display_get_registry(app.display);
    if (!app.registry) {
        stb_log(STB_LOG_ERROR, "wl_display_get_registry() failed");
        exit_code = 1;
        goto cleanup;
    }
    wl_registry_add_listener(app.registry, &reg_listener, &app);
    wl_display_roundtrip(app.display);
    if (app.output_count > 0) {
        /* Second roundtrip ensures wl_output.name, scale, and done events are delivered */
        wl_display_roundtrip(app.display);
    }

    if (!app.compositor || !app.shm || !app.layer_shell) {
        stb_log(STB_LOG_ERROR, "compositor missing wl_compositor, wl_shm, or zwlr_layer_shell_v1");
        exit_code = 1;
        goto cleanup;
    }

    app.ready_for_bars = true;
    sync_bars_for_outputs(&app);

    const char *filter = target_output_name(&app);
    if (filter) {
        bool matched = false;
        for (int i = 0; i < app.output_count; i++) {
            if (app.outputs[i].bar) {
                matched = true;
                break;
            }
        }
        if (matched) {
            stb_log(STB_LOG_INFO, "targeting output '%s'", filter);
        } else {
            stb_log(STB_LOG_INFO, "waiting for output '%s'", filter);
        }
    }

    wl_display_roundtrip(app.display);

    /* Start initial audio probes asynchronously AFTER Wayland connect */
    uint64_t start_ms = monotonic_ms();
    app.last_sys_update_ms = start_ms;
    app.last_vol_probe_ms = start_ms;
    if (app.config.show_volume) {
        stb_sysinfo_probe_volume_async(&app.sys);
    }
    if (app.config.show_mic) {
        stb_sysinfo_probe_mic_async(&app.sys);
    }

    /* One-shot wall-clock-aligned timerfd (re-armed after every tick) */
    app.tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    update_timerfd(app.tfd, &app.config, app.show_seconds);

    /* Realtime cancel-on-set timerfd: wakes immediately on suspend/resume, NTP, or DST jump */
    app.rt_tfd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    arm_realtime_cancel_timer(app.rt_tfd);

    int wl_fd = wl_display_get_fd(app.display);

    struct stb_display_snap pending_snap;
    memset(&pending_snap, 0, sizeof(pending_snap));
    bool has_pending_snap = false;
    bool wl_flush_pending = false;

    while (app.running && !g_stop) {
        if (g_reload) {
            g_reload = 0;
            reload_config(&app);
        }
        if (g_refresh) {
            g_refresh = 0;
            uint64_t now_ms = monotonic_ms();
            app.last_sys_update_ms = now_ms;
            bool probe_audio = app.config.show_volume || app.config.show_mic;
            stb_sysinfo_update(&app.sys, &app.config, true, probe_audio);
            if (probe_audio) app.last_vol_probe_ms = now_ms;
            mark_all_bars_right_redraw(&app);
        }

        bool any_redraw = false;
        for (int i = 0; i < app.output_count; i++) {
            struct stb_bar *bar = app.outputs[i].bar;
            if (bar && bar->configured && bar->needs_redraw && !bar->frame_cb) {
                any_redraw = true;
                break;
            }
        }
        if (any_redraw) {
            if (has_pending_snap) {
                memcpy(&app.last_snap, &pending_snap, sizeof(app.last_snap));
                has_pending_snap = false;
            } else {
                struct stb_display_snap new_snap;
                capture_display_snap(&app, &new_snap);
                if (memcmp(&new_snap, &app.last_snap, sizeof(new_snap)) != 0) {
                    bool clock_changed = (strcmp(new_snap.clock_str, app.last_snap.clock_str) != 0);
                    bool right_changed = !snap_non_clock_equal(&new_snap, &app.last_snap);
                    if (clock_changed && !right_changed) {
                        mark_all_bars_clock_redraw(&app);
                    } else if (right_changed && !clock_changed) {
                        mark_all_bars_right_redraw(&app);
                    } else {
                        mark_all_bars_redraw(&app);
                    }
                }
                memcpy(&app.last_snap, &new_snap, sizeof(app.last_snap));
            }
            for (int i = 0; i < app.output_count; i++) {
                struct stb_bar *bar = app.outputs[i].bar;
                if (bar && bar->configured && bar->needs_redraw && !bar->frame_cb) {
                    render_and_commit(bar, app.last_snap.clock_str);
                }
            }
        } else {
            has_pending_snap = false;
        }

        bool dispatched_pending = false;
        while (wl_display_prepare_read(app.display) != 0) {
            if (wl_display_dispatch_pending(app.display) < 0) {
                log_wayland_error(app.display, "wl_display_dispatch_pending");
                exit_code = 1;
                goto cleanup;
            }
            dispatched_pending = true;
        }
        if (dispatched_pending) {
            bool pending_draw = false;
            for (int i = 0; i < app.output_count; i++) {
                struct stb_bar *bar = app.outputs[i].bar;
                if (bar && bar->configured && bar->needs_redraw && !bar->frame_cb) {
                    pending_draw = true;
                    break;
                }
            }
            if (pending_draw) {
                wl_display_cancel_read(app.display);
                continue;
            }
        }
        if (wl_display_flush(app.display) < 0) {
            if (errno == EAGAIN) {
                wl_flush_pending = true;
            } else {
                log_wayland_error(app.display, "wl_display_flush");
                wl_display_cancel_read(app.display);
                exit_code = 1;
                break;
            }
        } else {
            wl_flush_pending = false;
        }

        struct pollfd pfds[9];
        nfds_t nfds = 0;
        nfds_t idx_wl = nfds++;
        pfds[idx_wl] = (struct pollfd){
            .fd = wl_fd,
            .events = (short)(POLLIN | (wl_flush_pending ? POLLOUT : 0)),
        };
        nfds_t idx_tfd = (nfds_t)-1;
        if (app.tfd >= 0) {
            idx_tfd = nfds++;
            pfds[idx_tfd] = (struct pollfd){ .fd = app.tfd, .events = POLLIN };
        }
        nfds_t idx_rt = (nfds_t)-1;
        if (app.rt_tfd >= 0) {
            idx_rt = nfds++;
            pfds[idx_rt] = (struct pollfd){ .fd = app.rt_tfd, .events = POLLIN };
        }
        nfds_t idx_sfd = (nfds_t)-1;
        if (app.sfd >= 0) {
            idx_sfd = nfds++;
            pfds[idx_sfd] = (struct pollfd){ .fd = app.sfd, .events = POLLIN };
        }
        nfds_t idx_ipc = (nfds_t)-1;
        if (app.ipc.fd >= 0) {
            idx_ipc = nfds++;
            pfds[idx_ipc] = (struct pollfd){ .fd = app.ipc.fd, .events = POLLIN };
        }
        nfds_t idx_vol = (nfds_t)-1;
        int vol_fd = stb_sysinfo_vol_fd(&app.sys);
        if (vol_fd >= 0) {
            idx_vol = nfds++;
            pfds[idx_vol] = (struct pollfd){ .fd = vol_fd, .events = POLLIN };
        }
        nfds_t idx_bri = (nfds_t)-1;
        int bri_fd = stb_sysinfo_bri_fd(&app.sys);
        if (bri_fd >= 0) {
            idx_bri = nfds++;
            pfds[idx_bri] = (struct pollfd){ .fd = bri_fd, .events = POLLIN };
        }
        nfds_t idx_status = (nfds_t)-1;
        if (app.status_ifd >= 0) {
            idx_status = nfds++;
            pfds[idx_status] = (struct pollfd){ .fd = app.status_ifd, .events = POLLIN };
        }
        nfds_t idx_nl = (nfds_t)-1;
        int nl_fd = stb_sysinfo_netlink_fd(&app.sys);
        if (nl_fd >= 0) {
            idx_nl = nfds++;
            pfds[idx_nl] = (struct pollfd){ .fd = nl_fd, .events = POLLIN };
        }

        /* Bound poll() ONLY when trailing-edge netlink debounce, async child deadline,
         * pending IPC buffer lines, or IPC reconnect backoff is active (0 idle wakeups when clean). */
        int poll_timeout_ms = -1;
        clamp_timeout_ms(&poll_timeout_ms, stb_sysinfo_next_timeout_ms(&app.sys));
        if (stb_ipc_has_pending(&app.ipc) || g_reload || g_refresh) {
            clamp_timeout_ms(&poll_timeout_ms, 0);
        }
        if (should_poll_ipc_reconnect(&app) && app.ipc_next_retry_ms > 0) {
            uint64_t now_pre = monotonic_ms();
            uint64_t rem_u = (app.ipc_next_retry_ms > now_pre)
                ? (app.ipc_next_retry_ms - now_pre) : 0u;
            int rem = rem_u > (uint64_t)INT_MAX ? INT_MAX : (int)rem_u;
            clamp_timeout_ms(&poll_timeout_ms, rem);
        }

        if (g_stop) {
            wl_display_cancel_read(app.display);
            break;
        }
        int pr = poll(pfds, nfds, poll_timeout_ms);
        if (pr < 0) {
            int saved = errno;
            wl_display_cancel_read(app.display);
            if (saved == EINTR) continue;
            stb_log(STB_LOG_ERROR, "poll() failed: %s (errno=%d)", strerror(saved), saved);
            exit_code = 1;
            break;
        }

        if (pfds[idx_wl].revents & POLLIN) {
            if (wl_display_read_events(app.display) < 0) {
                log_wayland_error(app.display, "wl_display_read_events");
                exit_code = 1;
                break;
            }
            if (wl_display_dispatch_pending(app.display) < 0) {
                log_wayland_error(app.display, "wl_display_dispatch_pending");
                exit_code = 1;
                break;
            }
        } else {
            wl_display_cancel_read(app.display);
        }
        if ((pfds[idx_wl].revents & (POLLHUP | POLLERR)) ||
            wl_display_get_error(app.display) != 0) {
            log_wayland_error(app.display, "Wayland display connection lost");
            exit_code = 1;
            break;
        }
        if (wl_flush_pending && (pfds[idx_wl].revents & POLLOUT)) {
            if (wl_display_flush(app.display) < 0) {
                if (errno != EAGAIN) {
                    log_wayland_error(app.display, "wl_display_flush(POLLOUT)");
                    exit_code = 1;
                    break;
                }
            } else {
                wl_flush_pending = false;
            }
        }

        if ((idx_ipc != (nfds_t)-1 && (pfds[idx_ipc].revents & (POLLIN | POLLHUP | POLLERR))) ||
            stb_ipc_has_pending(&app.ipc)) {
            if (stb_ipc_poll_read(&app.ipc)) {
                mark_all_bars_redraw(&app);
            }
            if (app.ipc.fd < 0) {
                app.ipc_retry_ms = 2000u;
                app.ipc_next_retry_ms = monotonic_ms() + app.ipc_retry_ms;
            }
        }

        if (idx_vol != (nfds_t)-1 && (pfds[idx_vol].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (stb_sysinfo_poll_volume(&app.sys)) {
                mark_all_bars_right_redraw(&app);
            }
        }

        if (idx_bri != (nfds_t)-1 && (pfds[idx_bri].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (stb_sysinfo_poll_brightness(&app.sys)) {
                mark_all_bars_right_redraw(&app);
            }
        }

        if (idx_status != (nfds_t)-1 && (pfds[idx_status].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (poll_status_inotify(&app)) {
                mark_all_bars_right_redraw(&app);
            }
        }

        if (idx_nl != (nfds_t)-1 && (pfds[idx_nl].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (stb_sysinfo_poll_netlink(&app.sys)) {
                mark_all_bars_right_redraw(&app);
            }
        }

        /* Flush trailing-edge AF_NETLINK rescan & enforce async child deadlines */
        if (app.sys.net_dirty && stb_sysinfo_flush_netlink(&app.sys)) {
            mark_all_bars_right_redraw(&app);
        }
        {
            uint64_t now_chk = monotonic_ms();
            if (app.sys.vol_pid > 0 && app.sys.vol_deadline_ms > 0 &&
                now_chk >= app.sys.vol_deadline_ms) {
                if (stb_sysinfo_poll_volume(&app.sys)) {
                    mark_all_bars_right_redraw(&app);
                }
            }
            if (app.sys.bri_pid > 0 && app.sys.bri_deadline_ms > 0 &&
                now_chk >= app.sys.bri_deadline_ms) {
                if (stb_sysinfo_poll_brightness(&app.sys)) {
                    mark_all_bars_right_redraw(&app);
                }
            }
            /* Re-attempt wls-wm IPC reconnect with exponential backoff
             * (paused when standalone protocols are active unless socket is explicit) */
            if (should_poll_ipc_reconnect(&app) && now_chk >= app.ipc_next_retry_ms) {
                if (stb_ipc_connect(&app.ipc, app.sock_override)) {
                    app.ipc_retry_ms = 2000u;
                    app.ipc_next_retry_ms = 0;
                    mark_all_bars_redraw(&app);
                } else {
                    app.ipc_next_retry_ms = now_chk + app.ipc_retry_ms;
                    if (app.ipc_retry_ms < 60000u) {
                        app.ipc_retry_ms *= 2u;
                        if (app.ipc_retry_ms > 60000u) app.ipc_retry_ms = 60000u;
                    }
                }
            }
        }

        if (idx_rt != (nfds_t)-1 && (pfds[idx_rt].revents & POLLIN)) {
            uint64_t exp = 0;
            ssize_t rn = read(app.rt_tfd, &exp, sizeof(exp));
            if (rn > 0 || (rn < 0 && errno == ECANCELED)) {
                arm_realtime_cancel_timer(app.rt_tfd);
                update_timerfd(app.tfd, &app.config, app.show_seconds);
                uint64_t now_ms = monotonic_ms();
                app.last_sys_update_ms = now_ms;
                bool probe_audio = app.config.show_volume || app.config.show_mic;
                stb_sysinfo_update(&app.sys, &app.config, true, probe_audio);
                if (probe_audio) {
                    app.last_vol_probe_ms = now_ms;
                }
                mark_all_bars_redraw(&app);
            }
        }

        if (idx_sfd != (nfds_t)-1 && (pfds[idx_sfd].revents & POLLIN)) {
            struct signalfd_siginfo ssi;
            bool got_usr1 = false;
            bool got_hup = false;
            bool got_chld = false;
            bool got_term = false;
            while (read(app.sfd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi)) {
                if (ssi.ssi_signo == SIGUSR1) {
                    got_usr1 = true;
                } else if (ssi.ssi_signo == SIGHUP) {
                    got_hup = true;
                } else if (ssi.ssi_signo == SIGCHLD) {
                    got_chld = true;
                } else if (ssi.ssi_signo == SIGINT || ssi.ssi_signo == SIGTERM) {
                    got_term = true;
                }
            }
            if (got_term) {
                app.running = false;
                break;
            }
            if (got_chld) {
                reap_hook_pids(&app);
                bool vol_changed = stb_sysinfo_poll_volume(&app.sys);
                bool bri_changed = stb_sysinfo_poll_brightness(&app.sys);
                if (vol_changed || bri_changed) {
                    mark_all_bars_right_redraw(&app);
                }
            }
            if (got_hup) {
                reload_config(&app);
            } else if (got_usr1) {
                uint64_t now_ms = monotonic_ms();
                app.last_sys_update_ms = now_ms;
                bool probe_audio = app.config.show_volume || app.config.show_mic;
                stb_sysinfo_update(&app.sys, &app.config, true, probe_audio);
                if (probe_audio) {
                    app.last_vol_probe_ms = now_ms;
                }
                struct stb_display_snap cur_snap;
                capture_display_snap(&app, &cur_snap);
                if (memcmp(&cur_snap, &app.last_snap, sizeof(cur_snap)) != 0) {
                    bool clock_changed = (strcmp(cur_snap.clock_str, app.last_snap.clock_str) != 0);
                    bool right_changed = !snap_non_clock_equal(&cur_snap, &app.last_snap);
                    if (clock_changed && !right_changed) {
                        mark_all_bars_clock_redraw(&app);
                    } else if (right_changed && !clock_changed) {
                        mark_all_bars_right_redraw(&app);
                    } else {
                        mark_all_bars_redraw(&app);
                    }
                    memcpy(&pending_snap, &cur_snap, sizeof(pending_snap));
                    has_pending_snap = true;
                }
            }
        }

        if (idx_tfd != (nfds_t)-1 && (pfds[idx_tfd].revents & POLLIN)) {
            uint64_t exp = 0;
            if (read(app.tfd, &exp, sizeof(exp)) > 0) {
                update_timerfd(app.tfd, &app.config, app.show_seconds);
                uint64_t now_ms = monotonic_ms();
                reap_hook_pids(&app);
                bool vol_changed = stb_sysinfo_poll_volume(&app.sys);
                bool bri_changed = stb_sysinfo_poll_brightness(&app.sys);
                if (vol_changed || bri_changed) {
                    mark_all_bars_right_redraw(&app);
                }
                if (app.config.status_file && app.config.status_file[0] != '\0' &&
                    app.status_ifd < 0) {
                    char prev_st[65];
                    memcpy(prev_st, app.sys.status_text, sizeof(prev_st));
                    setup_status_watch(&app);
                    if (strcmp(prev_st, app.sys.status_text) != 0) {
                        mark_all_bars_right_redraw(&app);
                    }
                }
                int poll_sec = app.config.cpu_interval >= 1 ? app.config.cpu_interval : 5;
                uint64_t poll_ms = (uint64_t)poll_sec * 1000u;
                uint64_t sys_thresh = poll_ms > 200u ? (poll_ms - 200u) : poll_ms;
                if (now_ms - app.last_sys_update_ms >= sys_thresh) {
                    app.last_sys_update_ms = now_ms;
                    stb_sysinfo_update(&app.sys, &app.config, false, false);
                }
                if ((app.config.show_volume || app.config.show_mic) &&
                    now_ms - app.last_vol_probe_ms >= 60000u) {
                    app.last_vol_probe_ms = now_ms;
                    if (app.config.show_volume) {
                        stb_sysinfo_probe_volume_async(&app.sys);
                    }
                    if (app.config.show_mic) {
                        stb_sysinfo_probe_mic_async(&app.sys);
                    }
                }
                /* Only redraw if visible clock/sysinfo display state changed */
                struct stb_display_snap cur_snap;
                capture_display_snap(&app, &cur_snap);
                if (memcmp(&cur_snap, &app.last_snap, sizeof(cur_snap)) != 0) {
                    bool clock_changed = (strcmp(cur_snap.clock_str, app.last_snap.clock_str) != 0);
                    bool right_changed = !snap_non_clock_equal(&cur_snap, &app.last_snap);
                    if (clock_changed && !right_changed) {
                        mark_all_bars_clock_redraw(&app);
                    } else if (right_changed && !clock_changed) {
                        mark_all_bars_right_redraw(&app);
                    } else {
                        mark_all_bars_redraw(&app);
                    }
                    memcpy(&pending_snap, &cur_snap, sizeof(pending_snap));
                    has_pending_snap = true;
                }
            }
        }
    }

cleanup:
    reap_hook_pids(&app);
    close_status_watch(&app);
    if (app.tfd >= 0) close(app.tfd);
    if (app.rt_tfd >= 0) close(app.rt_tfd);
    if (app.sfd >= 0) close(app.sfd);
    if (app.lock_fd >= 0) close(app.lock_fd);
    for (int i = 0; i < app.output_count; i++) {
        if (app.outputs[i].bar) {
            destroy_bar(app.outputs[i].bar);
        }
        if (app.outputs[i].wl_out) {
            release_wl_output(app.outputs[i].wl_out, app.outputs[i].ver);
            app.outputs[i].wl_out = NULL;
        }
    }
    if (app.wl_wm) stb_wl_wm_destroy(app.wl_wm);
    release_wl_seat(&app);
    if (app.cursor_shape_mgr) wp_cursor_shape_manager_v1_destroy(app.cursor_shape_mgr);
    if (app.viewporter) wp_viewporter_destroy(app.viewporter);
    if (app.fscale_mgr) wp_fractional_scale_manager_v1_destroy(app.fscale_mgr);
    if (app.layer_shell) zwlr_layer_shell_v1_destroy(app.layer_shell);
    if (app.shm) wl_shm_destroy(app.shm);
    if (app.compositor) wl_compositor_destroy(app.compositor);
    if (app.registry) wl_registry_destroy(app.registry);
    if (app.display) wl_display_disconnect(app.display);
    stb_sysinfo_destroy(&app.sys);
    stb_ipc_disconnect(&app.ipc);
    stb_renderer_destroy(app.renderer);
    stb_config_free(&app.config);
    return exit_code;
}
