#define _GNU_SOURCE
#include "wls_topbar.h"
#include "ext-workspace-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

#define STB_WL_MAX_WS        32
#define STB_WL_MAX_GROUPS    16
#define STB_WL_MAX_TOPLEVELS 256

struct stb_wl_ws {
    struct stb_wl_wm *wm;
    struct ext_workspace_handle_v1 *handle;
    char name[32];
    uint32_t state;
    uint32_t coord_x;
    uint32_t coord_y;
    bool has_coord;
    bool used;
};

struct stb_wl_toplevel {
    struct stb_wl_wm *wm;
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    char title[192];
    char app_id[96];
    bool activated;
    bool maximized;
    bool fullscreen;
    bool used;
};

struct stb_wl_wm {
    struct ext_workspace_manager_v1 *ws_mgr;
    struct zwlr_foreign_toplevel_manager_v1 *tl_mgr;
    struct ext_workspace_group_handle_v1 *groups[STB_WL_MAX_GROUPS];
    struct stb_wl_ws wss[STB_WL_MAX_WS];
    struct stb_wl_toplevel tls[STB_WL_MAX_TOPLEVELS];
    int sorted_ws_slots[STB_MAX_WORKSPACES];
    struct stb_wm_state state;
    bool toplevel_cap_warned;
    void (*on_change)(void *userdata);
    void *userdata;
};

static void sanitize_copy(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t out = 0;
    for (size_t i = 0; src[i] != '\0' && out + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20u || c == 0x7Fu) continue;
        dst[out++] = (char)c;
    }
    dst[out] = '\0';
}

static void rebuild_state(struct stb_wl_wm *wm) {
    if (!wm) return;
    struct stb_wm_state next;
    memset(&next, 0, sizeof(next));
    next.connected = (wm->ws_mgr != NULL || wm->tl_mgr != NULL);
    next.standalone = true;

    /* Collect visible workspaces into sorted order */
    int order[STB_WL_MAX_WS];
    int count = 0;
    for (int i = 0; i < STB_WL_MAX_WS; i++) {
        if (!wm->wss[i].used) continue;
        if (wm->wss[i].state & EXT_WORKSPACE_HANDLE_V1_STATE_HIDDEN) continue;
        order[count++] = i;
    }
    /* Insertion sort by coordinates (if provided) or natural numeric name */
    for (int i = 1; i < count; i++) {
        int key = order[i];
        int j = i - 1;
        while (j >= 0) {
            const struct stb_wl_ws *a = &wm->wss[order[j]];
            const struct stb_wl_ws *b = &wm->wss[key];
            bool swap = false;
            if (a->has_coord && b->has_coord) {
                if (a->coord_x != b->coord_x) {
                    swap = a->coord_x > b->coord_x;
                } else if (a->coord_y != b->coord_y) {
                    swap = a->coord_y > b->coord_y;
                } else {
                    long na = strtol(a->name, NULL, 10);
                    long nb = strtol(b->name, NULL, 10);
                    if (na > 0 && nb > 0 && na != nb) swap = na > nb;
                }
            } else {
                long na = strtol(a->name, NULL, 10);
                long nb = strtol(b->name, NULL, 10);
                if (na > 0 && nb > 0 && na != nb) swap = na > nb;
            }
            if (!swap) break;
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }

    int emit = count < STB_MAX_WORKSPACES ? count : STB_MAX_WORKSPACES;
    next.ws_len = emit;
    next.workspace_count = emit;
    for (int i = 0; i < emit; i++) {
        wm->sorted_ws_slots[i] = order[i];
        const struct stb_wl_ws *w = &wm->wss[order[i]];
        next.workspaces[i].index = i;
        next.workspaces[i].active = (w->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0;
        next.workspaces[i].urgent = (w->state & EXT_WORKSPACE_HANDLE_V1_STATE_URGENT) != 0;
        next.workspaces[i].columns = 1;
        next.workspaces[i].focused_column = 0;
        if (next.workspaces[i].active) {
            next.workspace_index = i;
        }
        if (next.workspaces[i].urgent) {
            next.has_urgent = true;
        }
    }

    /* Active foreign toplevel */
    for (int i = 0; i < STB_WL_MAX_TOPLEVELS; i++) {
        const struct stb_wl_toplevel *t = &wm->tls[i];
        if (!t->used || !t->activated) continue;
        next.has_focused = true;
        snprintf(next.focused_app, sizeof(next.focused_app), "%s", t->app_id);
        snprintf(next.focused_title, sizeof(next.focused_title), "%s", t->title);
        next.focused_maximized = t->maximized;
        next.fullscreen = t->fullscreen;
        break;
    }

    if (memcmp(&wm->state, &next, sizeof(next)) != 0) {
        memcpy(&wm->state, &next, sizeof(next));
        if (wm->on_change) {
            wm->on_change(wm->userdata);
        }
    }
}

/* ---------- ext-workspace-v1 listeners ---------- */

static void on_ws_id(void *d, struct ext_workspace_handle_v1 *h, const char *id) {
    (void)d; (void)h; (void)id;
}
static void on_ws_name(void *d, struct ext_workspace_handle_v1 *h, const char *name) {
    struct stb_wl_ws *w = d;
    (void)h;
    sanitize_copy(w->name, sizeof(w->name), name);
}
static void on_ws_coords(void *d, struct ext_workspace_handle_v1 *h, struct wl_array *coords) {
    struct stb_wl_ws *w = d;
    (void)h;
    if (coords && coords->size >= sizeof(uint32_t)) {
        uint32_t *vals = coords->data;
        w->coord_x = vals[0];
        w->coord_y = (coords->size >= 2u * sizeof(uint32_t)) ? vals[1] : 0u;
        w->has_coord = true;
    }
}
static void on_ws_state(void *d, struct ext_workspace_handle_v1 *h, uint32_t state) {
    struct stb_wl_ws *w = d;
    (void)h;
    w->state = state;
}
static void on_ws_caps(void *d, struct ext_workspace_handle_v1 *h, uint32_t caps) {
    (void)d; (void)h; (void)caps;
}
static void on_ws_removed(void *d, struct ext_workspace_handle_v1 *h) {
    struct stb_wl_ws *w = d;
    struct stb_wl_wm *wm = w ? w->wm : NULL;
    if (w) {
        w->used = false;
        w->handle = NULL;
    }
    ext_workspace_handle_v1_destroy(h);
    if (wm) rebuild_state(wm);
}

static const struct ext_workspace_handle_v1_listener ws_listener = {
    .id = on_ws_id,
    .name = on_ws_name,
    .coordinates = on_ws_coords,
    .state = on_ws_state,
    .capabilities = on_ws_caps,
    .removed = on_ws_removed,
};

static void on_wsg_caps(void *d, struct ext_workspace_group_handle_v1 *g, uint32_t c) {
    (void)d; (void)g; (void)c;
}
static void on_wsg_out_enter(void *d, struct ext_workspace_group_handle_v1 *g, struct wl_output *o) {
    (void)d; (void)g; (void)o;
}
static void on_wsg_out_leave(void *d, struct ext_workspace_group_handle_v1 *g, struct wl_output *o) {
    (void)d; (void)g; (void)o;
}
static void on_wsg_ws_enter(void *d, struct ext_workspace_group_handle_v1 *g,
                            struct ext_workspace_handle_v1 *w) {
    (void)d; (void)g; (void)w;
}
static void on_wsg_ws_leave(void *d, struct ext_workspace_group_handle_v1 *g,
                            struct ext_workspace_handle_v1 *w) {
    (void)d; (void)g; (void)w;
}
static void on_wsg_removed(void *d, struct ext_workspace_group_handle_v1 *g) {
    struct stb_wl_wm *wm = d;
    if (wm) {
        for (int i = 0; i < STB_WL_MAX_GROUPS; i++) {
            if (wm->groups[i] == g) {
                wm->groups[i] = NULL;
                break;
            }
        }
    }
    ext_workspace_group_handle_v1_destroy(g);
}

static const struct ext_workspace_group_handle_v1_listener wsg_listener = {
    .capabilities = on_wsg_caps,
    .output_enter = on_wsg_out_enter,
    .output_leave = on_wsg_out_leave,
    .workspace_enter = on_wsg_ws_enter,
    .workspace_leave = on_wsg_ws_leave,
    .removed = on_wsg_removed,
};

static void on_wsm_group(void *d, struct ext_workspace_manager_v1 *m,
                         struct ext_workspace_group_handle_v1 *g) {
    struct stb_wl_wm *wm = d;
    (void)m;
    if (wm) {
        for (int i = 0; i < STB_WL_MAX_GROUPS; i++) {
            if (!wm->groups[i]) {
                wm->groups[i] = g;
                ext_workspace_group_handle_v1_add_listener(g, &wsg_listener, wm);
                return;
            }
        }
    }
    ext_workspace_group_handle_v1_destroy(g);
}

static void on_wsm_workspace(void *d, struct ext_workspace_manager_v1 *m,
                             struct ext_workspace_handle_v1 *h) {
    struct stb_wl_wm *wm = d;
    (void)m;
    for (int i = 0; i < STB_WL_MAX_WS; i++) {
        if (!wm->wss[i].used) {
            memset(&wm->wss[i], 0, sizeof(wm->wss[i]));
            wm->wss[i].wm = wm;
            wm->wss[i].handle = h;
            wm->wss[i].used = true;
            ext_workspace_handle_v1_add_listener(h, &ws_listener, &wm->wss[i]);
            return;
        }
    }
    ext_workspace_handle_v1_destroy(h);
}

static void on_wsm_done(void *d, struct ext_workspace_manager_v1 *m) {
    struct stb_wl_wm *wm = d;
    (void)m;
    rebuild_state(wm);
}

static void clear_all_workspaces(struct stb_wl_wm *wm) {
    for (int i = 0; i < STB_WL_MAX_GROUPS; i++) {
        if (wm->groups[i]) {
            ext_workspace_group_handle_v1_destroy(wm->groups[i]);
            wm->groups[i] = NULL;
        }
    }
    for (int i = 0; i < STB_WL_MAX_WS; i++) {
        if (wm->wss[i].used && wm->wss[i].handle) {
            ext_workspace_handle_v1_destroy(wm->wss[i].handle);
        }
        memset(&wm->wss[i], 0, sizeof(wm->wss[i]));
    }
}

static void on_wsm_finished(void *d, struct ext_workspace_manager_v1 *m) {
    struct stb_wl_wm *wm = d;
    if (wm && wm->ws_mgr == m) {
        wm->ws_mgr = NULL;
        clear_all_workspaces(wm);
        rebuild_state(wm);
    }
    ext_workspace_manager_v1_destroy(m);
}

static const struct ext_workspace_manager_v1_listener wsm_listener = {
    .workspace_group = on_wsm_group,
    .workspace = on_wsm_workspace,
    .done = on_wsm_done,
    .finished = on_wsm_finished,
};

/* ---------- wlr-foreign-toplevel-management-v1 listeners ---------- */

static void on_tl_title(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, const char *title) {
    struct stb_wl_toplevel *t = d;
    (void)h;
    sanitize_copy(t->title, sizeof(t->title), title);
}
static void on_tl_appid(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, const char *app_id) {
    struct stb_wl_toplevel *t = d;
    (void)h;
    sanitize_copy(t->app_id, sizeof(t->app_id), app_id);
}
static void on_tl_out_enter(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o) {
    (void)d; (void)h; (void)o;
}
static void on_tl_out_leave(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o) {
    (void)d; (void)h; (void)o;
}
static void on_tl_state(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_array *st) {
    struct stb_wl_toplevel *t = d;
    (void)h;
    t->activated = false;
    t->maximized = false;
    t->fullscreen = false;
    if (!st) return;
    uint32_t *entry;
    wl_array_for_each(entry, st) {
        if (*entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED)  t->activated = true;
        if (*entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED)  t->maximized = true;
        if (*entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) t->fullscreen = true;
    }
}
static void on_tl_done(void *d, struct zwlr_foreign_toplevel_handle_v1 *h) {
    struct stb_wl_toplevel *t = d;
    (void)h;
    if (t && t->wm) rebuild_state(t->wm);
}
static void on_tl_closed(void *d, struct zwlr_foreign_toplevel_handle_v1 *h) {
    struct stb_wl_toplevel *t = d;
    struct stb_wl_wm *wm = t ? t->wm : NULL;
    if (t) {
        t->used = false;
        t->handle = NULL;
    }
    zwlr_foreign_toplevel_handle_v1_destroy(h);
    if (wm) rebuild_state(wm);
}
static void on_tl_parent(void *d, struct zwlr_foreign_toplevel_handle_v1 *h,
                         struct zwlr_foreign_toplevel_handle_v1 *parent) {
    (void)d; (void)h; (void)parent;
}

static const struct zwlr_foreign_toplevel_handle_v1_listener tl_listener = {
    .title = on_tl_title,
    .app_id = on_tl_appid,
    .output_enter = on_tl_out_enter,
    .output_leave = on_tl_out_leave,
    .state = on_tl_state,
    .done = on_tl_done,
    .closed = on_tl_closed,
    .parent = on_tl_parent,
};

static void on_tlm_toplevel(void *d, struct zwlr_foreign_toplevel_manager_v1 *m,
                            struct zwlr_foreign_toplevel_handle_v1 *h) {
    struct stb_wl_wm *wm = d;
    (void)m;
    for (int i = 0; i < STB_WL_MAX_TOPLEVELS; i++) {
        if (!wm->tls[i].used) {
            memset(&wm->tls[i], 0, sizeof(wm->tls[i]));
            wm->tls[i].wm = wm;
            wm->tls[i].handle = h;
            wm->tls[i].used = true;
            zwlr_foreign_toplevel_handle_v1_add_listener(h, &tl_listener, &wm->tls[i]);
            return;
        }
    }
    if (!wm->toplevel_cap_warned) {
        stb_log(STB_LOG_WARN, "foreign toplevel limit (%d) reached; ignoring additional toplevels",
                STB_WL_MAX_TOPLEVELS);
        wm->toplevel_cap_warned = true;
    }
    zwlr_foreign_toplevel_handle_v1_destroy(h);
}

static void clear_all_toplevels(struct stb_wl_wm *wm) {
    for (int i = 0; i < STB_WL_MAX_TOPLEVELS; i++) {
        if (wm->tls[i].used && wm->tls[i].handle) {
            zwlr_foreign_toplevel_handle_v1_destroy(wm->tls[i].handle);
        }
        memset(&wm->tls[i], 0, sizeof(wm->tls[i]));
    }
    wm->toplevel_cap_warned = false;
}

static void on_tlm_finished(void *d, struct zwlr_foreign_toplevel_manager_v1 *m) {
    struct stb_wl_wm *wm = d;
    if (wm && wm->tl_mgr == m) {
        wm->tl_mgr = NULL;
        clear_all_toplevels(wm);
        rebuild_state(wm);
    }
    zwlr_foreign_toplevel_manager_v1_destroy(m);
}

static const struct zwlr_foreign_toplevel_manager_v1_listener tlm_listener = {
    .toplevel = on_tlm_toplevel,
    .finished = on_tlm_finished,
};

/* ---------- Public API ---------- */

struct stb_wl_wm *stb_wl_wm_create(void (*on_change)(void *), void *userdata) {
    struct stb_wl_wm *wm = calloc(1, sizeof(*wm));
    if (!wm) return NULL;
    wm->on_change = on_change;
    wm->userdata = userdata;
    return wm;
}

void stb_wl_wm_destroy(struct stb_wl_wm *wm) {
    if (!wm) return;
    clear_all_workspaces(wm);
    clear_all_toplevels(wm);
    if (wm->ws_mgr) {
        ext_workspace_manager_v1_stop(wm->ws_mgr);
        ext_workspace_manager_v1_destroy(wm->ws_mgr);
    }
    if (wm->tl_mgr) {
        zwlr_foreign_toplevel_manager_v1_stop(wm->tl_mgr);
        zwlr_foreign_toplevel_manager_v1_destroy(wm->tl_mgr);
    }
    free(wm);
}

bool stb_wl_wm_try_bind(struct stb_wl_wm *wm, struct wl_registry *reg,
                        uint32_t name, const char *iface, uint32_t ver) {
    if (!wm || !reg || !iface) return false;
    if (strcmp(iface, ext_workspace_manager_v1_interface.name) == 0 && !wm->ws_mgr) {
        wm->ws_mgr = wl_registry_bind(reg, name, &ext_workspace_manager_v1_interface, 1);
        if (wm->ws_mgr) {
            ext_workspace_manager_v1_add_listener(wm->ws_mgr, &wsm_listener, wm);
            rebuild_state(wm);
        }
        return true;
    }
    if (strcmp(iface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0 && !wm->tl_mgr) {
        uint32_t v = ver < 3 ? ver : 3;
        wm->tl_mgr = wl_registry_bind(reg, name, &zwlr_foreign_toplevel_manager_v1_interface, v);
        if (wm->tl_mgr) {
            zwlr_foreign_toplevel_manager_v1_add_listener(wm->tl_mgr, &tlm_listener, wm);
            rebuild_state(wm);
        }
        return true;
    }
    return false;
}

const struct stb_wm_state *stb_wl_wm_state(const struct stb_wl_wm *wm) {
    return wm ? &wm->state : NULL;
}

bool stb_wl_wm_activate_workspace(struct stb_wl_wm *wm, int index) {
    if (!wm || !wm->ws_mgr || index < 0 || index >= wm->state.ws_len) return false;
    int slot = wm->sorted_ws_slots[index];
    if (slot < 0 || slot >= STB_WL_MAX_WS) return false;
    if (!wm->wss[slot].used || !wm->wss[slot].handle) return false;
    ext_workspace_handle_v1_activate(wm->wss[slot].handle);
    ext_workspace_manager_v1_commit(wm->ws_mgr);
    return true;
}

#ifdef STB_TESTING
void stb_wl_wm_test_set_ws_xy(struct stb_wl_wm *wm, int slot, const char *name,
                              uint32_t state, bool has_coord, uint32_t coord_x,
                              uint32_t coord_y) {
    if (!wm || slot < 0 || slot >= STB_WL_MAX_WS) return;
    if (!name) {
        memset(&wm->wss[slot], 0, sizeof(wm->wss[slot]));
        return;
    }
    memset(&wm->wss[slot], 0, sizeof(wm->wss[slot]));
    wm->wss[slot].wm = wm;
    wm->wss[slot].used = true;
    wm->wss[slot].state = state;
    wm->wss[slot].has_coord = has_coord;
    wm->wss[slot].coord_x = coord_x;
    wm->wss[slot].coord_y = coord_y;
    sanitize_copy(wm->wss[slot].name, sizeof(wm->wss[slot].name), name);
}

void stb_wl_wm_test_set_ws(struct stb_wl_wm *wm, int slot, const char *name,
                           uint32_t state, bool has_coord, uint32_t coord_x) {
    stb_wl_wm_test_set_ws_xy(wm, slot, name, state, has_coord, coord_x, 0u);
}

void stb_wl_wm_test_set_toplevel(struct stb_wl_wm *wm, int slot, const char *app_id,
                                 const char *title, bool activated, bool maximized,
                                 bool fullscreen) {
    if (!wm || slot < 0 || slot >= STB_WL_MAX_TOPLEVELS) return;
    if (!app_id && !title) {
        memset(&wm->tls[slot], 0, sizeof(wm->tls[slot]));
        return;
    }
    memset(&wm->tls[slot], 0, sizeof(wm->tls[slot]));
    wm->tls[slot].wm = wm;
    wm->tls[slot].used = true;
    wm->tls[slot].activated = activated;
    wm->tls[slot].maximized = maximized;
    wm->tls[slot].fullscreen = fullscreen;
    sanitize_copy(wm->tls[slot].app_id, sizeof(wm->tls[slot].app_id), app_id);
    sanitize_copy(wm->tls[slot].title, sizeof(wm->tls[slot].title), title);
}

void stb_wl_wm_test_rebuild(struct stb_wl_wm *wm) {
    if (!wm) return;
    /* Simulate managers present so next.connected becomes true when any ws/tl exists */
    struct ext_workspace_manager_v1 *saved_ws = wm->ws_mgr;
    if (!wm->ws_mgr) wm->ws_mgr = (struct ext_workspace_manager_v1 *)(uintptr_t)1;
    rebuild_state(wm);
    wm->ws_mgr = saved_ws;
}
#endif
