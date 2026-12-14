#define _GNU_SOURCE
#include "scrolltb.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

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
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

extern char **environ;

#define STB_SHM_BUFS      3
#define STB_MAX_OUTPUTS   8
#define STB_MAX_HOOK_PIDS 32
#define STB_SCROLL_THRESH 15.0
#define STB_SCROLL_MIN_MS 60u

struct stb_app;

struct shm_slot {
    struct wl_buffer *buffer;
    uint32_t *data;
    size_t size;
    int width;
    int height;
    bool busy;
    bool destroy_on_release;
};

struct stb_output {
    struct stb_app *app;
    struct wl_output *wl_out;
    uint32_t global_name;
    char name[64];
    int32_t scale;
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
    bool has_battery;
    bool bat_detailed;
    int bat_pct;
    enum stb_bat_state bat_state;
    int bat_minutes;
    int bat_watts_int;
    bool has_volume;
    int vol_pct;
    bool vol_muted;
    bool has_brightness;
    int brightness_pct;
};

struct stb_app {
    bool running;
    struct stb_config config;
    struct stb_ipc ipc;
    struct stb_sysinfo sys;
    struct stb_renderer *renderer;
    const char *cfg_override;
    const char *sock_override;
    const char *output_override;
    int tfd;
    int sfd;
    pid_t hook_pids[STB_MAX_HOOK_PIDS];

    /* Wayland client globals & objects */
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    uint32_t seat_ver;
    struct wl_pointer *pointer;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wp_fractional_scale_manager_v1 *fscale_mgr;
    struct wp_viewporter *viewporter;

    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wp_fractional_scale_v1 *fscale;
    struct wp_viewport *viewport;
    struct wl_callback *frame_cb;

    struct stb_output outputs[STB_MAX_OUTPUTS];
    int output_count;
    struct wl_output *cur_output;
    bool has_fscale;

    /* Geometry & triple-buffered SHM */
    int logical_w;
    int logical_h;
    double scale;
    bool configured;
    bool needs_redraw;
    struct shm_slot slots[STB_SHM_BUFS];
    struct stb_display_snap last_snap;

    /* Pointer, scroll accumulation & interactive hitboxes */
    double ptr_x;
    double ptr_y;
    bool ptr_inside;
    int hover_idx;
    bool show_seconds;
    bool show_cpu_pct;
    bool bat_detailed;
    double axis_accum;
    int32_t axis_discrete_pending;
    bool axis_got_discrete;
    uint64_t last_scroll_ms;
    uint64_t last_vol_probe_ms;
    struct stb_hitbox hits[STB_MAX_HITBOXES];
    int hit_count;

    /* Periodic timers & IPC backoff */
    uint64_t last_sys_update_ms;
    uint64_t ipc_retry_ms;
    uint64_t ipc_next_retry_ms;
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void update_timerfd(int tfd, bool show_seconds, int cpu_interval) {
    if (tfd < 0) return;
    int idle_sec = cpu_interval >= 1 ? cpu_interval : 5;
    time_t sec = show_seconds ? 1 : (time_t)idle_sec;
    struct itimerspec its = {
        .it_value = { .tv_sec = sec, .tv_nsec = 0 },
        .it_interval = { .tv_sec = sec, .tv_nsec = 0 },
    };
    (void)timerfd_settime(tfd, 0, &its, NULL);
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

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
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
        for (int i = 0; i < STB_MAX_HOOK_PIDS; i++) {
            if (app->hook_pids[i] <= 0) {
                app->hook_pids[i] = pid;
                break;
            }
        }
    }
}

static void reload_config(struct stb_app *app) {
    int old_height = app->config.height;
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
        fprintf(stderr, "[wls-topbar] SIGHUP config reload failed, keeping previous config\n");
        return;
    }

    struct stb_renderer *new_r = stb_renderer_create(&app->config);
    if (new_r) {
        stb_renderer_destroy(app->renderer);
        app->renderer = new_r;
    }

    if (app->layer_surface && app->config.height != old_height) {
        app->logical_h = app->config.height;
        zwlr_layer_surface_v1_set_size(app->layer_surface, 0, (uint32_t)app->config.height);
        zwlr_layer_surface_v1_set_exclusive_zone(app->layer_surface, app->config.height);
        wl_surface_commit(app->surface);
    }

    app->show_seconds = app->config.clock_seconds;
    app->bat_detailed = app->config.battery_detailed;
    update_timerfd(app->tfd, app->show_seconds, app->config.cpu_interval);

    uint64_t now_ms = monotonic_ms();
    app->last_sys_update_ms = now_ms;
    stb_sysinfo_update(&app->sys, &app->config, true, app->config.show_volume);
    if (app->config.show_volume) {
        app->last_vol_probe_ms = now_ms;
    }

    app->hover_idx = -1;
    app->needs_redraw = true;
    fprintf(stderr, "[wls-topbar] reloaded config on SIGHUP\n");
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
    if (app->config.show_brightness && app->sys.has_brightness) {
        snap->has_brightness = true;
        snap->brightness_pct = app->sys.brightness_pct;
    }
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
    slot->busy = false;
    slot->destroy_on_release = false;
}

static struct shm_slot *acquire_shm_slot(struct stb_app *app, int w, int h) {
    if (w <= 0 || h <= 0) return NULL;
    if ((size_t)w > (size_t)INT32_MAX / 4u) return NULL;
    size_t stride = (size_t)w * 4u;
    if ((size_t)h > (size_t)INT32_MAX / stride) return NULL;
    size_t size = stride * (size_t)h;

    /* Mark any busy slot with mismatched dimensions for deferred cleanup */
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        if (app->slots[i].busy && app->slots[i].buffer &&
            (app->slots[i].width != w || app->slots[i].height != h)) {
            app->slots[i].destroy_on_release = true;
        }
    }

    /* Prefer a free slot that already matches the requested dimensions */
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        if (!app->slots[i].busy && app->slots[i].buffer &&
            app->slots[i].width == w && app->slots[i].height == h) {
            return &app->slots[i];
        }
    }

    /* Otherwise pick any free slot (never draw into or destroy a busy slot) */
    struct shm_slot *chosen = NULL;
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        if (!app->slots[i].busy) {
            chosen = &app->slots[i];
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

    struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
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
    chosen->busy = false;
    chosen->destroy_on_release = false;
    return chosen;
}

static void on_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    struct stb_app *app = data;
    (void)time;
    if (app->frame_cb == cb) {
        app->frame_cb = NULL;
    }
    wl_callback_destroy(cb);
}

static const struct wl_callback_listener frame_listener = {
    .done = on_frame_done,
};

static void render_and_commit(struct stb_app *app) {
    if (!app->configured || app->logical_w <= 0 || app->logical_h <= 0 || !app->renderer) {
        return;
    }
    if (app->frame_cb) {
        return;
    }

    double sc = app->scale > 0.0 ? app->scale : 1.0;
    if (sc > 4.0) sc = 4.0;
    int phys_w;
    int phys_h;
    double draw_scale;
    int buf_scale = 1;
    if (app->viewport) {
        phys_w = (int)llround((double)app->logical_w * sc);
        phys_h = (int)llround((double)app->logical_h * sc);
        draw_scale = sc;
    } else {
        buf_scale = (int)ceil(sc);
        if (buf_scale < 1) buf_scale = 1;
        phys_w = app->logical_w * buf_scale;
        phys_h = app->logical_h * buf_scale;
        draw_scale = (double)buf_scale;
    }
    if (phys_w < 1) phys_w = 1;
    if (phys_h < 1) phys_h = 1;

    struct shm_slot *slot = acquire_shm_slot(app, phys_w, phys_h);
    if (!slot) return;

    capture_display_snap(app, &app->last_snap);
    stb_renderer_draw(app->renderer, slot->data, phys_w, phys_h, draw_scale,
                      &app->config, &app->ipc.state, &app->sys,
                      app->show_seconds, app->show_cpu_pct, app->bat_detailed,
                      app->hover_idx, app->hits, &app->hit_count);

    if (app->viewport) {
        wp_viewport_set_destination(app->viewport, app->logical_w, app->logical_h);
    } else {
        wl_surface_set_buffer_scale(app->surface, buf_scale);
    }

    app->frame_cb = wl_surface_frame(app->surface);
    if (app->frame_cb) {
        wl_callback_add_listener(app->frame_cb, &frame_listener, app);
    }

    slot->busy = true;
    wl_surface_attach(app->surface, slot->buffer, 0, 0);
    wl_surface_damage_buffer(app->surface, 0, 0, phys_w, phys_h);
    wl_surface_commit(app->surface);
    wl_display_flush(app->display);
    app->needs_redraw = false;
}

/* ---------- Pointer Hit-Testing & Micro-Interactions ---------- */

static int hit_at(const struct stb_app *app, double x) {
    int ix = (int)llround(x);
    for (int i = 0; i < app->hit_count; i++) {
        if (ix >= app->hits[i].x0 && ix < app->hits[i].x1) {
            return i;
        }
    }
    return -1;
}

static void update_hover(struct stb_app *app) {
    int next = app->ptr_inside ? hit_at(app, app->ptr_x) : -1;
    if (next != app->hover_idx) {
        app->hover_idx = next;
        app->needs_redraw = true;
    }
}

static void on_ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                         struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy) {
    struct stb_app *app = data;
    (void)ptr; (void)serial; (void)surf;
    app->ptr_inside = true;
    app->ptr_x = wl_fixed_to_double(sx);
    app->ptr_y = wl_fixed_to_double(sy);
    update_hover(app);
    if (app->config.show_volume) {
        uint64_t now = monotonic_ms();
        if (now - app->last_vol_probe_ms >= 2000u) {
            app->last_vol_probe_ms = now;
            stb_sysinfo_probe_volume_async(&app->sys);
        }
    }
}

static void on_ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                         struct wl_surface *surf) {
    struct stb_app *app = data;
    (void)ptr; (void)serial; (void)surf;
    app->ptr_inside = false;
    app->axis_accum = 0.0;
    app->axis_discrete_pending = 0;
    app->axis_got_discrete = false;
    update_hover(app);
}

static void on_ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                          wl_fixed_t sx, wl_fixed_t sy) {
    struct stb_app *app = data;
    (void)ptr; (void)time;
    app->ptr_x = wl_fixed_to_double(sx);
    app->ptr_y = wl_fixed_to_double(sy);
    update_hover(app);
}

static void on_ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                          uint32_t time, uint32_t button, uint32_t state) {
    struct stb_app *app = data;
    (void)ptr; (void)serial; (void)time;
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;

    int idx = hit_at(app, app->ptr_x);
    if (idx < 0 || idx >= app->hit_count) return;
    const struct stb_hitbox *h = &app->hits[idx];

    switch (h->kind) {
    case STB_HIT_BRAND:
        if (button == 0x110u /* BTN_LEFT */) {
            stb_ipc_send_action(&app->ipc, "toggle-overview");
        } else if (button == 0x111u /* BTN_RIGHT */) {
            stb_ipc_send_action(&app->ipc, "show-hotkeys");
        }
        break;
    case STB_HIT_TITLE:
        if (button == 0x110u /* BTN_LEFT */) {
            stb_ipc_send_action(&app->ipc, "center-column");
        } else if (button == 0x112u /* BTN_MIDDLE */) {
            stb_ipc_send_action(&app->ipc, "close");
        }
        break;
    case STB_HIT_WORKSPACE:
        if (button == 0x110u /* BTN_LEFT */) {
            char cmd[48];
            snprintf(cmd, sizeof(cmd), "focus-workspace %d", h->index);
            stb_ipc_send_action(&app->ipc, cmd);
        }
        break;
    case STB_HIT_CLOCK:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->config.on_click_clock) {
                spawn_shell_hook(app, app->config.on_click_clock);
            } else {
                app->show_seconds = !app->show_seconds;
                update_timerfd(app->tfd, app->show_seconds, app->config.cpu_interval);
                app->needs_redraw = true;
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
    case STB_HIT_BRIGHTNESS:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->config.on_click_brightness) {
                spawn_shell_hook(app, app->config.on_click_brightness);
            }
            if (stb_sysinfo_refresh_brightness(&app->sys)) {
                app->needs_redraw = true;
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
                app->needs_redraw = true;
            }
        }
        break;
    case STB_HIT_BATTERY:
        if (button == 0x110u /* BTN_LEFT */) {
            if (app->config.on_click_battery) {
                spawn_shell_hook(app, app->config.on_click_battery);
            } else {
                app->bat_detailed = !app->bat_detailed;
                app->needs_redraw = true;
            }
        }
        break;
    default:
        break;
    }
}

static void handle_scroll_frame(struct stb_app *app) {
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
    int idx = hit_at(app, app->ptr_x);
    if (idx >= 0 && idx < app->hit_count) {
        if (app->hits[idx].kind == STB_HIT_VOLUME) {
            stb_sysinfo_adjust_volume(&app->sys, dir < 0 ? 5 : -5);
            return;
        }
        if (app->hits[idx].kind == STB_HIT_BRIGHTNESS) {
            stb_sysinfo_adjust_brightness(&app->sys, dir < 0 ? 5 : -5);
            return;
        }
        if (app->hits[idx].kind == STB_HIT_WORKSPACE) {
            stb_ipc_send_action(&app->ipc, dir > 0 ? "workspace-down" : "workspace-up");
            return;
        }
    }
    /* Scrolling anywhere else on the bar smoothly pans left/right across the strip */
    stb_ipc_send_action(&app->ipc, dir > 0 ? "focus-right" : "focus-left");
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
        wl_pointer_add_listener(app->pointer, &ptr_listener, app);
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
    struct stb_app *app = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    if (w > 0) {
        if (w > 16384u) w = 16384u;
        app->logical_w = (int)w;
    }
    if (h > 0) {
        if (h > 512u) h = 512u;
        app->logical_h = (int)h;
    }
    app->configured = true;
    app->needs_redraw = true;
}

static void on_layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    struct stb_app *app = data;
    (void)ls;
    app->running = false;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = on_layer_configure,
    .closed = on_layer_closed,
};

static void on_preferred_scale(void *data, struct wp_fractional_scale_v1 *fs, uint32_t scale120) {
    struct stb_app *app = data;
    (void)fs;
    app->has_fscale = true;
    double next = (double)scale120 / 120.0;
    if (next >= 0.5 && next <= 4.0 && fabs(next - app->scale) > 1e-3) {
        app->scale = next;
        app->needs_redraw = true;
    }
}

static const struct wp_fractional_scale_v1_listener fscale_listener = {
    .preferred_scale = on_preferred_scale,
};

/* ---------- Output Scale & Surface Enter Fallback ---------- */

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
static void on_output_done(void *d, struct wl_output *o) { (void)d; (void)o; }

static void on_output_scale(void *data, struct wl_output *wl_out, int32_t factor) {
    struct stb_output *out = data;
    if (factor < 1) factor = 1;
    if (factor > 4) factor = 4;
    out->scale = factor;
    if (!out->app->has_fscale &&
        (out->app->cur_output == NULL || out->app->cur_output == wl_out)) {
        double next = (double)factor;
        if (fabs(next - out->app->scale) > 1e-3) {
            out->app->scale = next;
            out->app->needs_redraw = true;
        }
    }
}

static void on_output_name(void *data, struct wl_output *wl_out, const char *name) {
    struct stb_output *out = data;
    (void)wl_out;
    snprintf(out->name, sizeof(out->name), "%s", name ? name : "");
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

static void on_surface_enter(void *data, struct wl_surface *surf, struct wl_output *output) {
    struct stb_app *app = data;
    (void)surf;
    app->cur_output = output;
    if (!app->has_fscale) {
        for (int i = 0; i < app->output_count; i++) {
            if (app->outputs[i].wl_out == output && app->outputs[i].scale >= 1) {
                double next = (double)app->outputs[i].scale;
                if (fabs(next - app->scale) > 1e-3) {
                    app->scale = next;
                    app->needs_redraw = true;
                }
                break;
            }
        }
    }
}

static void on_surface_leave(void *data, struct wl_surface *surf, struct wl_output *output) {
    struct stb_app *app = data;
    (void)surf;
    if (app->cur_output == output) {
        app->cur_output = NULL;
    }
}

static const struct wl_surface_listener surface_listener = {
    .enter = on_surface_enter,
    .leave = on_surface_leave,
};

/* ---------- Wayland Registry ---------- */

static void on_global(void *data, struct wl_registry *reg,
                      uint32_t name, const char *iface, uint32_t ver) {
    struct stb_app *app = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        app->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        app->seat_ver = ver < 5 ? ver : 5;
        app->seat = wl_registry_bind(reg, name, &wl_seat_interface, app->seat_ver);
        wl_seat_add_listener(app->seat, &seat_listener, app);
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
            out->name[0] = '\0';
            out->scale = 1;
            out->wl_out = wl_registry_bind(reg, name, &wl_output_interface, out_ver);
            if (out->wl_out) {
                wl_output_add_listener(out->wl_out, &output_listener, out);
            }
        }
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface,
                                            ver < 4 ? ver : 4);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        app->fscale_mgr = wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        app->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    }
}

static void on_global_remove(void *data, struct wl_registry *r, uint32_t name) {
    struct stb_app *app = data;
    (void)r;
    for (int i = 0; i < app->output_count; i++) {
        if (app->outputs[i].global_name == name && app->outputs[i].wl_out) {
            if (app->cur_output == app->outputs[i].wl_out) {
                app->cur_output = NULL;
            }
            wl_output_destroy(app->outputs[i].wl_out);
            app->outputs[i].wl_out = NULL;
            app->outputs[i].name[0] = '\0';
            break;
        }
    }
}

static const struct wl_registry_listener reg_listener = {
    .global = on_global,
    .global_remove = on_global_remove,
};

/* ---------- Main ---------- */

int main(int argc, char **argv) {
    const char *cfg_path = NULL;
    const char *sock_path = NULL;
    const char *out_override = NULL;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) && i + 1 < argc) {
            cfg_path = argv[++i];
        } else if ((strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--socket") == 0) && i + 1 < argc) {
            sock_path = argv[++i];
        } else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--output") == 0) && i + 1 < argc) {
            out_override = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stderr, "Usage: wls-topbar [-c <config.conf>] [-s <wls-wm.sock>] [-o <output>]\n");
            return 0;
        }
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    struct stb_app app;
    memset(&app, 0, sizeof(app));
    app.running = true;
    app.scale = 1.0;
    app.hover_idx = -1;
    app.tfd = -1;
    app.sfd = -1;
    app.ipc_retry_ms = 2000u;
    app.cfg_override = cfg_path;
    app.sock_override = sock_path;
    app.output_override = out_override;

    {
        sigset_t sig_mask;
        sigemptyset(&sig_mask);
        sigaddset(&sig_mask, SIGUSR1);
        sigaddset(&sig_mask, SIGHUP);
        if (sigprocmask(SIG_BLOCK, &sig_mask, NULL) == 0) {
            app.sfd = signalfd(-1, &sig_mask, SFD_NONBLOCK | SFD_CLOEXEC);
        }
    }

    stb_config_load_auto(&app.config, cfg_path);
    app.logical_h = app.config.height;
    app.show_seconds = app.config.clock_seconds;
    app.bat_detailed = app.config.battery_detailed;

    app.renderer = stb_renderer_create(&app.config);
    if (!app.renderer) {
        if (app.sfd >= 0) close(app.sfd);
        stb_config_free(&app.config);
        return 1;
    }

    stb_sysinfo_init_cfg(&app.sys, &app.config);
    stb_ipc_init(&app.ipc);
    if (!stb_ipc_connect(&app.ipc, app.sock_override)) {
        app.ipc_next_retry_ms = monotonic_ms() + app.ipc_retry_ms;
        app.ipc_retry_ms *= 2u;
    }

    app.display = wl_display_connect(NULL);
    if (!app.display) {
        fprintf(stderr, "[wls-topbar] failed to connect to Wayland display\n");
        if (app.sfd >= 0) close(app.sfd);
        stb_sysinfo_destroy(&app.sys);
        stb_ipc_disconnect(&app.ipc);
        stb_renderer_destroy(app.renderer);
        stb_config_free(&app.config);
        return 1;
    }

    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &reg_listener, &app);
    wl_display_roundtrip(app.display);
    if (app.output_count > 0) {
        /* Second roundtrip ensures wl_output.name and wl_output.scale events are delivered */
        wl_display_roundtrip(app.display);
    }

    if (!app.compositor || !app.shm || !app.layer_shell) {
        fprintf(stderr, "[wls-topbar] compositor missing wl_compositor, wl_shm, or zwlr_layer_shell_v1\n");
        goto cleanup;
    }

    struct wl_output *target_wl_out = NULL;
    const char *target_out_name = (app.output_override && app.output_override[0] != '\0')
        ? app.output_override : app.config.output;
    if (target_out_name && target_out_name[0] != '\0') {
        for (int i = 0; i < app.output_count; i++) {
            if (app.outputs[i].wl_out && app.outputs[i].name[0] != '\0' &&
                strcmp(app.outputs[i].name, target_out_name) == 0) {
                target_wl_out = app.outputs[i].wl_out;
                app.cur_output = target_wl_out;
                if (!app.has_fscale && app.outputs[i].scale >= 1) {
                    app.scale = (double)app.outputs[i].scale;
                }
                break;
            }
        }
        if (target_wl_out) {
            fprintf(stderr, "[wls-topbar] targeting output '%s'\n", target_out_name);
        } else {
            fprintf(stderr, "[wls-topbar] output '%s' not found, falling back to default output\n",
                    target_out_name);
        }
    }

    app.surface = wl_compositor_create_surface(app.compositor);
    wl_surface_add_listener(app.surface, &surface_listener, &app);
    app.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        app.layer_shell, app.surface, target_wl_out,
        ZWLR_LAYER_SHELL_V1_LAYER_TOP, "wls-topbar");
    zwlr_layer_surface_v1_set_anchor(
        app.layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(app.layer_surface, 0, (uint32_t)app.config.height);
    zwlr_layer_surface_v1_set_exclusive_zone(app.layer_surface, app.config.height);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        app.layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(app.layer_surface, &layer_listener, &app);

    if (app.fscale_mgr) {
        app.fscale = wp_fractional_scale_manager_v1_get_fractional_scale(app.fscale_mgr, app.surface);
        wp_fractional_scale_v1_add_listener(app.fscale, &fscale_listener, &app);
    }
    if (app.viewporter) {
        app.viewport = wp_viewporter_get_viewport(app.viewporter, app.surface);
    }

    wl_surface_commit(app.surface);
    wl_display_roundtrip(app.display);

    /* Start initial volume probe asynchronously AFTER Wayland connect */
    uint64_t start_ms = monotonic_ms();
    app.last_sys_update_ms = start_ms;
    app.last_vol_probe_ms = start_ms;
    if (app.config.show_volume) {
        stb_sysinfo_probe_volume_async(&app.sys);
    }

    /* Timerfd: 1s when show_seconds is enabled, cpu_interval (default 5s) otherwise */
    app.tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    update_timerfd(app.tfd, app.show_seconds, app.config.cpu_interval);

    int wl_fd = wl_display_get_fd(app.display);

    while (app.running && !g_stop) {
        if (app.needs_redraw && !app.frame_cb) {
            render_and_commit(&app);
        }

        while (wl_display_prepare_read(app.display) != 0) {
            wl_display_dispatch_pending(app.display);
        }
        wl_display_flush(app.display);

        struct pollfd pfds[6];
        nfds_t nfds = 0;
        nfds_t idx_wl = nfds++;
        pfds[idx_wl] = (struct pollfd){ .fd = wl_fd, .events = POLLIN };
        nfds_t idx_tfd = (nfds_t)-1;
        if (app.tfd >= 0) {
            idx_tfd = nfds++;
            pfds[idx_tfd] = (struct pollfd){ .fd = app.tfd, .events = POLLIN };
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

        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            wl_display_cancel_read(app.display);
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[idx_wl].revents & POLLIN) {
            if (wl_display_read_events(app.display) < 0) break;
            wl_display_dispatch_pending(app.display);
        } else {
            wl_display_cancel_read(app.display);
        }
        if (pfds[idx_wl].revents & (POLLHUP | POLLERR)) break;

        if (idx_ipc != (nfds_t)-1 && (pfds[idx_ipc].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (stb_ipc_poll_read(&app.ipc)) {
                app.needs_redraw = true;
            }
            if (app.ipc.fd < 0) {
                app.ipc_retry_ms = 2000u;
                app.ipc_next_retry_ms = monotonic_ms() + app.ipc_retry_ms;
            }
        }

        if (idx_vol != (nfds_t)-1 && (pfds[idx_vol].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (stb_sysinfo_poll_volume(&app.sys)) {
                app.needs_redraw = true;
            }
        }

        if (idx_bri != (nfds_t)-1 && (pfds[idx_bri].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (stb_sysinfo_poll_brightness(&app.sys)) {
                app.needs_redraw = true;
            }
        }

        if (idx_sfd != (nfds_t)-1 && (pfds[idx_sfd].revents & POLLIN)) {
            struct signalfd_siginfo ssi;
            bool got_usr1 = false;
            bool got_hup = false;
            while (read(app.sfd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi)) {
                if (ssi.ssi_signo == SIGUSR1) {
                    got_usr1 = true;
                } else if (ssi.ssi_signo == SIGHUP) {
                    got_hup = true;
                }
            }
            if (got_hup) {
                reload_config(&app);
            } else if (got_usr1) {
                uint64_t now_ms = monotonic_ms();
                app.last_sys_update_ms = now_ms;
                stb_sysinfo_update(&app.sys, &app.config, true, app.config.show_volume);
                if (app.config.show_volume) {
                    app.last_vol_probe_ms = now_ms;
                }
                struct stb_display_snap cur_snap;
                capture_display_snap(&app, &cur_snap);
                if (memcmp(&cur_snap, &app.last_snap, sizeof(cur_snap)) != 0) {
                    app.needs_redraw = true;
                }
            }
        }

        if (idx_tfd != (nfds_t)-1 && (pfds[idx_tfd].revents & POLLIN)) {
            uint64_t exp = 0;
            if (read(app.tfd, &exp, sizeof(exp)) > 0) {
                uint64_t now_ms = monotonic_ms();
                reap_hook_pids(&app);
                if (stb_sysinfo_poll_volume(&app.sys)) {
                    app.needs_redraw = true;
                }
                if (stb_sysinfo_poll_brightness(&app.sys)) {
                    app.needs_redraw = true;
                }
                if (now_ms - app.last_sys_update_ms >= 1900u) {
                    app.last_sys_update_ms = now_ms;
                    stb_sysinfo_update(&app.sys, &app.config, false, false);
                }
                if (app.config.show_volume && now_ms - app.last_vol_probe_ms >= 60000u) {
                    app.last_vol_probe_ms = now_ms;
                    stb_sysinfo_probe_volume_async(&app.sys);
                }
                /* Only redraw if visible clock/sysinfo display state changed */
                struct stb_display_snap cur_snap;
                capture_display_snap(&app, &cur_snap);
                if (memcmp(&cur_snap, &app.last_snap, sizeof(cur_snap)) != 0) {
                    app.needs_redraw = true;
                }
                /* Re-attempt wls-wm IPC reconnect with exponential backoff */
                if (app.ipc.fd < 0 && now_ms >= app.ipc_next_retry_ms) {
                    if (stb_ipc_connect(&app.ipc, app.sock_override)) {
                        app.ipc_retry_ms = 2000u;
                        app.ipc_next_retry_ms = 0;
                        app.needs_redraw = true;
                    } else {
                        app.ipc_next_retry_ms = now_ms + app.ipc_retry_ms;
                        if (app.ipc_retry_ms < 60000u) {
                            app.ipc_retry_ms *= 2u;
                            if (app.ipc_retry_ms > 60000u) app.ipc_retry_ms = 60000u;
                        }
                    }
                }
            }
        }
    }

cleanup:
    reap_hook_pids(&app);
    if (app.tfd >= 0) close(app.tfd);
    if (app.sfd >= 0) close(app.sfd);
    if (app.frame_cb) wl_callback_destroy(app.frame_cb);
    for (int i = 0; i < STB_SHM_BUFS; i++) destroy_shm_slot(&app.slots[i]);
    for (int i = 0; i < app.output_count; i++) {
        if (app.outputs[i].wl_out) wl_output_destroy(app.outputs[i].wl_out);
    }
    if (app.viewport) wp_viewport_destroy(app.viewport);
    if (app.fscale) wp_fractional_scale_v1_destroy(app.fscale);
    if (app.layer_surface) zwlr_layer_surface_v1_destroy(app.layer_surface);
    if (app.surface) wl_surface_destroy(app.surface);
    if (app.pointer) wl_pointer_destroy(app.pointer);
    if (app.seat) wl_seat_destroy(app.seat);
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
    return 0;
}
