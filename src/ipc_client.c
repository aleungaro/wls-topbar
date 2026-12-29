#define _GNU_SOURCE
#include "wls_topbar.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define STB_IPC_MAX_LINES_PER_TICK 64

/* ---------- Minimal Zero-Dep JSON Field Extractors ---------- */

/* String- and nesting-aware JSON object key lookup at the top level of [start, end). */
static const char *find_json_key(const char *start, const char *end, const char *key) {
    if (!start || !end || start >= end || !key || !key[0]) return NULL;
    size_t klen = strlen(key);
    const char *p = start;
    while (p < end && isspace((unsigned char)*p)) p++;
    if (p < end && *p == '{') p++;

    int depth = 0;
    while (p < end) {
        char c = *p;
        if (c == '"') {
            const char *kstart = p + 1;
            p++;
            while (p < end && *p != '"') {
                if (*p == '\\' && p + 1 < end) p += 2;
                else p++;
            }
            if (p >= end) return NULL;
            size_t slen = (size_t)(p - kstart);
            p++; /* skip closing '"' */
            const char *q = p;
            while (q < end && isspace((unsigned char)*q)) q++;
            if (depth == 0 && q < end && *q == ':') {
                q++;
                while (q < end && isspace((unsigned char)*q)) q++;
                if (slen == klen && memcmp(kstart, key, klen) == 0) {
                    return (q < end) ? q : NULL;
                }
                p = q;
            }
            continue;
        }
        if (c == '{' || c == '[') depth++;
        else if (c == '}' || c == ']') {
            if (depth == 0) return NULL;
            depth--;
        }
        p++;
    }
    return NULL;
}

static bool parse_json_bool(const char *start, const char *end, const char *key, bool *out) {
    const char *v = find_json_key(start, end, key);
    if (!v) return false;
    if (v + 4 <= end && strncmp(v, "true", 4) == 0) { *out = true; return true; }
    if (v + 5 <= end && strncmp(v, "false", 5) == 0) { *out = false; return true; }
    return false;
}

static bool parse_json_int(const char *start, const char *end, const char *key, int *out) {
    const char *v = find_json_key(start, end, key);
    if (!v) return false;
    errno = 0;
    char *ep = NULL;
    long val = strtol(v, &ep, 10);
    if (ep == v || ep > end) return false;
    if (val < -1) val = -1;
    if (val > 65535) val = 65535;
    *out = (int)val;
    return true;
}

static bool parse_json_coord(const char *start, const char *end, const char *key, int *out) {
    const char *v = find_json_key(start, end, key);
    if (!v) return false;
    errno = 0;
    char *ep = NULL;
    long val = strtol(v, &ep, 10);
    if (ep == v || ep > end) return false;
    if (val < -65535) val = -65535;
    if (val > 65535) val = 65535;
    *out = (int)val;
    return true;
}

static bool parse_json_double(const char *start, const char *end, const char *key, double *out) {
    const char *v = find_json_key(start, end, key);
    if (!v) return false;
    errno = 0;
    char *ep = NULL;
    double val = strtod(v, &ep);
    if (ep == v || ep > end || !isfinite(val)) return false;
    *out = val;
    return true;
}

static bool parse_json_str(const char *start, const char *end, const char *key,
                           char *out, size_t cap) {
    if (cap == 0) return false;
    const char *v = find_json_key(start, end, key);
    if (!v || *v != '"') return false;
    v++;

    size_t pos = 0;
    while (v < end && *v && *v != '"') {
        char ch = *v++;
        if (ch == '\\' && v < end && *v) {
            char esc = *v++;
            if (esc == '"' || esc == '\\' || esc == '/') ch = esc;
            else if (esc == 'n') ch = ' ';
            else if (esc == 'r') continue;
            else if (esc == 't') ch = ' ';
            else if (esc == 'u' && v + 4 <= end &&
                     isxdigit((unsigned char)v[0]) && isxdigit((unsigned char)v[1]) &&
                     isxdigit((unsigned char)v[2]) && isxdigit((unsigned char)v[3])) {
                v += 4; /* Skip valid \uXXXX escape cleanly */
                continue;
            } else {
                ch = esc;
            }
        }
        if (pos + 1 < cap) {
            out[pos++] = ch;
        }
    }
    out[pos] = '\0';
    return true;
}

static const char *find_matching_delim(const char *p, const char *end, char open_c, char close_c) {
    if (!p || p >= end || *p != open_c) return NULL;
    int depth = 0;
    bool in_str = false;
    while (p < end && *p) {
        char c = *p;
        if (in_str) {
            if (c == '\\' && p + 1 < end) {
                p += 2;
                continue;
            }
            if (c == '"') in_str = false;
        } else {
            if (c == '"') in_str = true;
            else if (c == open_c) depth++;
            else if (c == close_c) {
                depth--;
                if (depth == 0) return p;
            }
        }
        p++;
    }
    return NULL;
}

bool stb_ipc_parse_state_json(const char *line, struct stb_wm_state *out) {
    if (!line || !out || line[0] != '{') return false;
    size_t len = strlen(line);
    const char *end = line + len;
    const char *root_end = find_matching_delim(line, end, '{', '}');
    if (!root_end) return false;
    end = root_end + 1;

    char type[32] = { 0 };
    if (!parse_json_str(line, end, "type", type, sizeof(type)) ||
        strcmp(type, "state") != 0) {
        return false;
    }

    struct stb_wm_state next;
    memset(&next, 0, sizeof(next));
    next.connected = true;
    next.focused_column = -1;

    parse_json_bool(line, end, "overview", &next.overview);
    parse_json_bool(line, end, "fullscreen", &next.fullscreen);
    parse_json_bool(line, end, "locked", &next.locked);
    parse_json_bool(line, end, "urgent", &next.has_urgent);
    parse_json_int(line, end, "workspace_index", &next.workspace_index);
    parse_json_int(line, end, "workspace_count", &next.workspace_count);
    {
        int sp_cnt = 0;
        if (parse_json_int(line, end, "scratchpad_count", &sp_cnt) && sp_cnt > 0) {
            next.scratchpad_count = sp_cnt;
        }
    }
    parse_json_str(line, end, "kb_layout", next.kb_layout, sizeof(next.kb_layout));

    /* Active output / scale metadata (supports "output":{...} object and top-level fallbacks) */
    const char *out_v = find_json_key(line, end, "output");
    if (out_v && *out_v == '{') {
        const char *out_end = find_matching_delim(out_v, end, '{', '}');
        if (out_end) {
            parse_json_str(out_v, out_end, "name", next.output_name, sizeof(next.output_name));
            parse_json_int(out_v, out_end, "width", &next.output_width);
            parse_json_int(out_v, out_end, "height", &next.output_height);
            parse_json_int(out_v, out_end, "hz", &next.output_hz);
            double sc = 0.0;
            if (parse_json_double(out_v, out_end, "scale", &sc) && sc >= 0.25 && sc <= 8.0) {
                next.output_scale_100 = (int)llround(sc * 100.0);
            }
        }
    } else if (out_v && *out_v == '"') {
        parse_json_str(line, end, "output", next.output_name, sizeof(next.output_name));
    }
    if (next.output_name[0] == '\0') {
        parse_json_str(line, end, "output_name", next.output_name, sizeof(next.output_name));
    }
    if (next.output_scale_100 == 0) {
        double sc = 0.0;
        if (parse_json_double(line, end, "scale", &sc) && sc >= 0.25 && sc <= 8.0) {
            next.output_scale_100 = (int)llround(sc * 100.0);
        }
    }
    next.has_output_info = (next.output_name[0] != '\0' || next.output_scale_100 > 0 ||
                            (next.output_width > 0 && next.output_height > 0));

    /* Multi-output array: "outputs":[{"name":"...","active":bool,"active_workspace":N,"scale":F,"width":W,"height":H,"x":X,"y":Y}, ...] */
    const char *outs = find_json_key(line, end, "outputs");
    if (outs && *outs == '[') {
        const char *outs_end = find_matching_delim(outs, end, '[', ']');
        if (outs_end) {
            const char *p = outs + 1;
            while (p < outs_end && next.output_len < STB_MAX_OUTPUTS) {
                while (p < outs_end && *p != '{') p++;
                if (p >= outs_end) break;
                const char *obj_end = find_matching_delim(p, outs_end, '{', '}');
                if (!obj_end) break;

                struct stb_output_info tmp;
                memset(&tmp, 0, sizeof(tmp));
                tmp.active_workspace = -1;
                parse_json_str(p, obj_end, "name", tmp.name, sizeof(tmp.name));
                parse_json_bool(p, obj_end, "active", &tmp.active);
                parse_json_int(p, obj_end, "active_workspace", &tmp.active_workspace);
                parse_json_int(p, obj_end, "width", &tmp.width);
                parse_json_int(p, obj_end, "height", &tmp.height);
                parse_json_coord(p, obj_end, "x", &tmp.x);
                parse_json_coord(p, obj_end, "y", &tmp.y);
                double sc = 0.0;
                if (parse_json_double(p, obj_end, "scale", &sc) && sc >= 0.25 && sc <= 8.0) {
                    tmp.scale_100 = (int)llround(sc * 100.0);
                }
                if (tmp.name[0] != '\0') {
                    next.outputs[next.output_len++] = tmp;
                }
                p = obj_end + 1;
            }
        }
    }

    const char *foc = find_json_key(line, end, "focused");
    if (foc && *foc == '{') {
        const char *foc_end = find_matching_delim(foc, end, '{', '}');
        if (foc_end) {
            next.has_focused = true;
            parse_json_str(foc, foc_end, "app_id", next.focused_app, sizeof(next.focused_app));
            parse_json_str(foc, foc_end, "title", next.focused_title, sizeof(next.focused_title));
            parse_json_bool(foc, foc_end, "floating", &next.focused_floating);
            parse_json_bool(foc, foc_end, "sticky", &next.focused_sticky);
            parse_json_bool(foc, foc_end, "maximized", &next.focused_maximized);
            parse_json_int(foc, foc_end, "column", &next.focused_column);
        }
    }

    const char *wss = find_json_key(line, end, "workspaces");
    if (wss && *wss == '[') {
        const char *wss_end = find_matching_delim(wss, end, '[', ']');
        if (wss_end) {
            const char *p = wss + 1;
            while (p < wss_end && next.ws_len < STB_MAX_WORKSPACES) {
                while (p < wss_end && *p != '{') p++;
                if (p >= wss_end) break;
                const char *obj_end = find_matching_delim(p, wss_end, '{', '}');
                if (!obj_end) break;

                struct stb_workspace_info *wsi = &next.workspaces[next.ws_len];
                wsi->focused_column = -1;
                parse_json_int(p, obj_end, "index", &wsi->index);
                parse_json_bool(p, obj_end, "active", &wsi->active);
                parse_json_bool(p, obj_end, "urgent", &wsi->urgent);
                parse_json_int(p, obj_end, "columns", &wsi->columns);
                parse_json_int(p, obj_end, "focused_column", &wsi->focused_column);
                if (wsi->urgent) {
                    next.has_urgent = true;
                }
                next.ws_len++;
                p = obj_end + 1;
            }
        }
    }

    if (memcmp(out, &next, sizeof(next)) == 0) {
        return false;
    }
    memcpy(out, &next, sizeof(next));
    return true;
}

void stb_wm_state_for_output(const struct stb_wm_state *src, const char *output_name,
                             struct stb_wm_state *out) {
    if (!out) return;
    if (!src) {
        memset(out, 0, sizeof(*out));
        return;
    }
    memcpy(out, src, sizeof(*out));
    out->output_unfocused = false;

    if (!src->connected || src->output_len <= 0 || !output_name || output_name[0] == '\0') {
        return;
    }

    const struct stb_output_info *matched = NULL;
    for (int i = 0; i < src->output_len; i++) {
        if (strcmp(src->outputs[i].name, output_name) == 0) {
            matched = &src->outputs[i];
            break;
        }
    }
    if (!matched) return;

    out->has_output_info = true;
    snprintf(out->output_name, sizeof(out->output_name), "%s", matched->name);
    if (matched->width > 0) out->output_width = matched->width;
    if (matched->height > 0) out->output_height = matched->height;
    if (matched->scale_100 > 0) out->output_scale_100 = matched->scale_100;
    if (src->output_len > 1 && !matched->active) {
        out->output_unfocused = true;
    }

    if (matched->active_workspace >= 0) {
        out->workspace_index = matched->active_workspace;
        for (int i = 0; i < out->ws_len; i++) {
            out->workspaces[i].active = (out->workspaces[i].index == matched->active_workspace);
        }
    }
}

/* ---------- Socket Discovery & Non-Blocking Stream ---------- */

static bool socket_is_live(const char *path) {
    if (!path || path[0] == '\0') return false;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(path);
    if (plen >= sizeof(addr.sun_path)) return false;
    memcpy(addr.sun_path, path, plen + 1);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    bool live = false;
    if (rc == 0) {
        struct ucred cred;
        socklen_t cred_len = sizeof(cred);
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) == 0 &&
            cred.uid == geteuid()) {
            live = true;
        }
    }
    close(fd);
    return live;
}

static bool scan_socket_dir(const char *dir_path, uid_t uid, const char *prefix,
                            char *out, size_t cap) {
    size_t prefix_len = strlen(prefix);
    DIR *dir = opendir(dir_path);
    if (!dir) return false;
    struct dirent *ent;
    bool found = false;
    while ((ent = readdir(dir)) != NULL) {
        size_t n = strlen(ent->d_name);
        if (n > prefix_len + 5u && n < 120u &&
            strncmp(ent->d_name, prefix, prefix_len) == 0 &&
            strcmp(ent->d_name + n - 5u, ".sock") == 0) {
            char cand[256];
            int cn = snprintf(cand, sizeof(cand), "%.120s/%.120s", dir_path, ent->d_name);
            if (cn <= 0 || (size_t)cn >= sizeof(cand)) continue;
            struct stat st;
            if (lstat(cand, &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != uid) {
                continue;
            }
            if (!socket_is_live(cand)) {
                stb_log(STB_LOG_DEBUG, "skipping stale IPC socket %s", cand);
                continue;
            }
            snprintf(out, cap, "%s", cand);
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

static bool discover_socket(const char *override_sock, char *out, size_t cap) {
    if (override_sock && override_sock[0] != '\0') {
        snprintf(out, cap, "%s", override_sock);
        return true;
    }
    const char *env = getenv("WLS_WM_SOCKET");
    if (!env || env[0] == '\0') env = getenv("SCROLLWM_SOCKET");
    if (env && env[0] != '\0') {
        snprintf(out, cap, "%s", env);
        return true;
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    const char *wd = getenv("WAYLAND_DISPLAY");
    uid_t uid = geteuid();
    if (xdg && xdg[0] != '\0' && wd && wd[0] != '\0') {
        char exact[256];
        struct stat st;
        int en = snprintf(exact, sizeof(exact), "%s/wls-wm-%s.sock", xdg, wd);
        if (en > 0 && (size_t)en < sizeof(exact) &&
            lstat(exact, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == uid &&
            access(exact, R_OK | W_OK) == 0 && socket_is_live(exact)) {
            snprintf(out, cap, "%s", exact);
            return true;
        }
        en = snprintf(exact, sizeof(exact), "%s/scrollwm-%s.sock", xdg, wd);
        if (en > 0 && (size_t)en < sizeof(exact) &&
            lstat(exact, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == uid &&
            access(exact, R_OK | W_OK) == 0 && socket_is_live(exact)) {
            snprintf(out, cap, "%s", exact);
            return true;
        }
    }
    bool is_tmp = !(xdg && xdg[0] != '\0');
    const char *dir_path = is_tmp ? "/tmp" : xdg;
    char prefix[64];

    if (is_tmp) {
        int pn = snprintf(prefix, sizeof(prefix), "wls-wm-%u-", (unsigned)uid);
        if (pn > 0 && (size_t)pn < sizeof(prefix) &&
            scan_socket_dir(dir_path, uid, prefix, out, cap)) {
            return true;
        }
        pn = snprintf(prefix, sizeof(prefix), "scrollwm-%u-", (unsigned)uid);
        if (pn > 0 && (size_t)pn < sizeof(prefix) &&
            scan_socket_dir(dir_path, uid, prefix, out, cap)) {
            return true;
        }
        return false;
    }

    if (scan_socket_dir(dir_path, uid, "wls-wm-", out, cap)) return true;
    return scan_socket_dir(dir_path, uid, "scrollwm-", out, cap);
}

void stb_ipc_init(struct stb_ipc *ipc) {
    memset(ipc, 0, sizeof(*ipc));
    ipc->fd = -1;
}

void stb_ipc_disconnect(struct stb_ipc *ipc) {
    if (!ipc) return;
    if (ipc->fd >= 0) {
        close(ipc->fd);
        ipc->fd = -1;
    }
    ipc->in_len = 0;
    ipc->discard_line = false;
    memset(&ipc->state, 0, sizeof(ipc->state));
}

bool stb_ipc_connect(struct stb_ipc *ipc, const char *override_sock) {
    if (!ipc) return false;
    stb_ipc_disconnect(ipc);

    if (!discover_socket(override_sock, ipc->sock_path, sizeof(ipc->sock_path))) {
        return false;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(ipc->sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return false;
    }
    memcpy(addr.sun_path, ipc->sock_path, strlen(ipc->sock_path) + 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return false;
    }

    struct ucred cred;
    socklen_t cred_len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
        cred.uid != geteuid()) {
        close(fd);
        return false;
    }

    const char *sub = "subscribe\n";
    if (send(fd, sub, strlen(sub), MSG_NOSIGNAL) != (ssize_t)strlen(sub)) {
        close(fd);
        return false;
    }

    ipc->fd = fd;
    ipc->state.connected = true;
    stb_log(STB_LOG_INFO, "connected to wls-wm IPC: %s", ipc->sock_path);
    return true;
}

bool stb_ipc_has_pending(const struct stb_ipc *ipc) {
    return ipc && ipc->fd >= 0 && ipc->in_len > 0 &&
           memchr(ipc->in_buf, '\n', ipc->in_len) != NULL;
}

static bool process_ipc_lines(struct stb_ipc *ipc, int *lines_processed) {
    bool updated = false;
    char *nl;
    while (*lines_processed < STB_IPC_MAX_LINES_PER_TICK &&
           (nl = memchr(ipc->in_buf, '\n', ipc->in_len)) != NULL) {
        if (ipc->discard_line) {
            ipc->discard_line = false;
        } else {
            *nl = '\0';
            if (stb_ipc_parse_state_json(ipc->in_buf, &ipc->state)) {
                updated = true;
            }
        }
        size_t consumed = (size_t)(nl - ipc->in_buf) + 1;
        size_t rem = ipc->in_len - consumed;
        if (rem > 0) memmove(ipc->in_buf, ipc->in_buf + consumed, rem);
        ipc->in_len = rem;
        ipc->in_buf[ipc->in_len] = '\0';
        (*lines_processed)++;
    }
    return updated;
}

bool stb_ipc_poll_read(struct stb_ipc *ipc) {
    if (!ipc || ipc->fd < 0) return false;
    bool updated = false;
    int lines_processed = 0;

    /* First drain any complete lines buffered from a previous capped tick */
    if (process_ipc_lines(ipc, &lines_processed)) {
        updated = true;
    }

    for (int iter = 0; iter < STB_IPC_MAX_LINES_PER_TICK &&
                       lines_processed < STB_IPC_MAX_LINES_PER_TICK; iter++) {
        size_t avail = sizeof(ipc->in_buf) - 1 - ipc->in_len;
        if (avail == 0) {
            ipc->in_len = 0;
            ipc->discard_line = true;
            avail = sizeof(ipc->in_buf) - 1;
        }
        ssize_t n = recv(ipc->fd, ipc->in_buf + ipc->in_len, avail, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            stb_ipc_disconnect(ipc);
            return true;
        }
        if (n == 0) {
            stb_ipc_disconnect(ipc);
            return true;
        }
        ipc->in_len += (size_t)n;
        ipc->in_buf[ipc->in_len] = '\0';

        if (process_ipc_lines(ipc, &lines_processed)) {
            updated = true;
        }
    }
    return updated;
}

bool stb_ipc_send_action(struct stb_ipc *ipc, const char *action_cmd) {
    if (!ipc || ipc->fd < 0 || !action_cmd || !*action_cmd) return false;
    char msg[256];
    int n = snprintf(msg, sizeof(msg), "action %s\n", action_cmd);
    if (n <= 0 || (size_t)n >= sizeof(msg)) return false;
    ssize_t sent = send(ipc->fd, msg, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent != (ssize_t)n) {
        if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            stb_ipc_disconnect(ipc);
        }
        return false;
    }
    return true;
}
