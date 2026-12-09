#define _GNU_SOURCE
#include "scrolltb.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <wayland-client.h>

#define STB_SHM_BUFS 2

struct shm_slot {
    struct wl_buffer *buffer;
    uint32_t *data;
    size_t size;
    int width;
    int height;
    bool busy;
};

struct stb_app {
    bool running;
    struct stb_config config;
    struct stb_ipc ipc;
    struct stb_sysinfo sys;
    struct stb_renderer *renderer;
    const char *sock_override;

    /* Wayland client globals & objects */
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wp_fractional_scale_manager_v1 *fscale_mgr;
    struct wp_viewporter *viewporter;

    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wp_fractional_scale_v1 *fscale;
    struct wp_viewport *viewport;

    /* Geometry & double-buffered SHM */
    int logical_w;
    int logical_h;
    double scale;
    bool configured;
    bool needs_redraw;
    struct shm_slot slots[STB_SHM_BUFS];

    /* Pointer & interactive hitboxes */
    double ptr_x;
    double ptr_y;
    bool ptr_inside;
    int hover_idx;
    bool show_seconds;
    struct stb_hitbox hits[STB_MAX_HITBOXES];
    int hit_count;
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

/* ---------- Double-Buffered wl_shm Management ---------- */

static void on_buf_release(void *data, struct wl_buffer *buf) {
    struct shm_slot *slot = data;
    (void)buf;
    slot->busy = false;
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
}

static struct shm_slot *acquire_shm_slot(struct stb_app *app, int w, int h) {
    struct shm_slot *chosen = NULL;
    for (int i = 0; i < STB_SHM_BUFS; i++) {
        if (!app->slots[i].busy) {
            chosen = &app->slots[i];
            break;
        }
    }
    if (!chosen) chosen = &app->slots[0];

    if (chosen->buffer && chosen->width == w && chosen->height == h) {
        return chosen;
    }

    destroy_shm_slot(chosen);
    size_t stride = (size_t)w * 4u;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("scrolltb-shm", MFD_CLOEXEC);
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
    return chosen;
}

static void render_and_commit(struct stb_app *app) {
    if (!app->configured || app->logical_w <= 0 || app->logical_h <= 0 || !app->renderer) {
        return;
    }

    double sc = app->scale > 0.0 ? app->scale : 1.0;
    int phys_w = (int)llround((double)app->logical_w * sc);
    int phys_h = (int)llround((double)app->logical_h * sc);
    if (phys_w < 1) phys_w = 1;
    if (phys_h < 1) phys_h = 1;

    struct shm_slot *slot = acquire_shm_slot(app, phys_w, phys_h);
    if (!slot) return;

    stb_renderer_draw(app->renderer, slot->data, phys_w, phys_h, sc,
                      &app->config, &app->ipc.state, &app->sys,
                      app->show_seconds, app->hover_idx,
                      app->hits, &app->hit_count);

    if (app->viewport) {
        wp_viewport_set_destination(app->viewport, app->logical_w, app->logical_h);
    } else {
        int isc = (int)ceil(sc);
        if (isc < 1) isc = 1;
        wl_surface_set_buffer_scale(app->surface, isc);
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
}

static void on_ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                         struct wl_surface *surf) {
    struct stb_app *app = data;
    (void)ptr; (void)serial; (void)surf;
    app->ptr_inside = false;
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
            app->show_seconds = !app->show_seconds;
            app->needs_redraw = true;
        }
        break;
    case STB_HIT_VOLUME:
        if (button == 0x110u || button == 0x112u) {
            stb_sysinfo_toggle_mute(&app->sys);
            app->needs_redraw = true;
        }
        break;
    default:
        break;
    }
}

static void on_ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                        uint32_t axis, wl_fixed_t value) {
    struct stb_app *app = data;
    (void)ptr; (void)time;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    double v = wl_fixed_to_double(value);
    int dir = v > 0.0 ? 1 : (v < 0.0 ? -1 : 0);
    if (dir == 0) return;

    int idx = hit_at(app, app->ptr_x);
    if (idx >= 0 && idx < app->hit_count) {
        if (app->hits[idx].kind == STB_HIT_VOLUME) {
            stb_sysinfo_adjust_volume(&app->sys, dir < 0 ? 5 : -5);
            app->needs_redraw = true;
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

static void on_ptr_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void on_ptr_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void on_ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void on_ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }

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
    if (w > 0) app->logical_w = (int)w;
    if (h > 0) app->logical_h = (int)h;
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
    double next = (double)scale120 / 120.0;
    if (next >= 0.5 && next <= 4.0 && fabs(next - app->scale) > 1e-3) {
        app->scale = next;
        app->needs_redraw = true;
    }
}

static const struct wp_fractional_scale_v1_listener fscale_listener = {
    .preferred_scale = on_preferred_scale,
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
        app->seat = wl_registry_bind(reg, name, &wl_seat_interface, ver < 5 ? ver : 5);
        wl_seat_add_listener(app->seat, &seat_listener, app);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface,
                                            ver < 4 ? ver : 4);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        app->fscale_mgr = wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        app->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    }
}

static void on_global_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }

static const struct wl_registry_listener reg_listener = {
    .global = on_global,
    .global_remove = on_global_remove,
};

/* ---------- Main ---------- */

int main(int argc, char **argv) {
    const char *cfg_path = NULL;
    const char *sock_path = NULL;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) && i + 1 < argc) {
            cfg_path = argv[++i];
        } else if ((strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--socket") == 0) && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stderr, "Usage: scrolltb [-c <config.conf>] [-s <scrollwm.sock>]\n");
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
    app.sock_override = sock_path;

    stb_config_load_auto(&app.config, cfg_path);
    app.logical_h = app.config.height;
    app.show_seconds = app.config.clock_seconds;

    app.renderer = stb_renderer_create(&app.config);
    if (!app.renderer) {
        stb_config_free(&app.config);
        return 1;
    }

    stb_sysinfo_init(&app.sys);
    stb_ipc_init(&app.ipc);
    stb_ipc_connect(&app.ipc, app.sock_override);

    app.display = wl_display_connect(NULL);
    if (!app.display) {
        fprintf(stderr, "[scrolltb] failed to connect to Wayland display\n");
        stb_ipc_disconnect(&app.ipc);
        stb_renderer_destroy(app.renderer);
        stb_config_free(&app.config);
        return 1;
    }

    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &reg_listener, &app);
    wl_display_roundtrip(app.display);

    if (!app.compositor || !app.shm || !app.layer_shell) {
        fprintf(stderr, "[scrolltb] compositor missing wl_compositor, wl_shm, or zwlr_layer_shell_v1\n");
        goto cleanup;
    }

    app.surface = wl_compositor_create_surface(app.compositor);
    app.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        app.layer_shell, app.surface, NULL,
        ZWLR_LAYER_SHELL_V1_LAYER_TOP, "scrolltb");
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

    /* 1-second timerfd for crisp clock + lightweight 2s system stat updates */
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd >= 0) {
        struct itimerspec its = {
            .it_value = { .tv_sec = 1, .tv_nsec = 0 },
            .it_interval = { .tv_sec = 1, .tv_nsec = 0 },
        };
        timerfd_settime(tfd, 0, &its, NULL);
    }

    int wl_fd = wl_display_get_fd(app.display);
    unsigned int tick = 0;

    while (app.running && !g_stop) {
        if (app.needs_redraw) {
            render_and_commit(&app);
        }

        while (wl_display_prepare_read(app.display) != 0) {
            wl_display_dispatch_pending(app.display);
        }
        wl_display_flush(app.display);

        struct pollfd pfds[3];
        pfds[0] = (struct pollfd){ .fd = wl_fd, .events = POLLIN };
        pfds[1] = (struct pollfd){ .fd = tfd, .events = POLLIN };
        pfds[2] = (struct pollfd){ .fd = app.ipc.fd, .events = POLLIN };
        nfds_t nfds = (app.ipc.fd >= 0) ? 3u : 2u;

        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            wl_display_cancel_read(app.display);
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[0].revents & POLLIN) {
            if (wl_display_read_events(app.display) < 0) break;
            wl_display_dispatch_pending(app.display);
        } else {
            wl_display_cancel_read(app.display);
        }
        if (pfds[0].revents & (POLLHUP | POLLERR)) break;

        if (nfds == 3u && (pfds[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (stb_ipc_poll_read(&app.ipc)) {
                app.needs_redraw = true;
            }
        }

        if (tfd >= 0 && (pfds[1].revents & POLLIN)) {
            uint64_t exp = 0;
            if (read(tfd, &exp, sizeof(exp)) > 0) {
                tick++;
                if ((tick % 2u) == 0u) {
                    stb_sysinfo_update(&app.sys, false);
                    app.needs_redraw = true;
                } else if (app.show_seconds) {
                    app.needs_redraw = true;
                }
                /* Re-attempt scrollwm IPC reconnect every 4 seconds if standalone */
                if (app.ipc.fd < 0 && (tick % 4u) == 0u) {
                    if (stb_ipc_connect(&app.ipc, app.sock_override)) {
                        app.needs_redraw = true;
                    }
                }
            }
        }
    }

    if (tfd >= 0) close(tfd);

cleanup:
    for (int i = 0; i < STB_SHM_BUFS; i++) destroy_shm_slot(&app.slots[i]);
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
    stb_ipc_disconnect(&app.ipc);
    stb_renderer_destroy(app.renderer);
    stb_config_free(&app.config);
    return 0;
}
