#include "wls_topbar.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---------- Zero-Dep Logging (WLS_TOPBAR_LOG) ---------- */

static enum stb_log_level g_log_level = STB_LOG_INFO;
static bool g_log_inited = false;

static bool streq_ci(const char *a, const char *b);

void stb_log_init(void) {
    g_log_inited = true;
    g_log_level = STB_LOG_INFO;
    const char *env = getenv("WLS_TOPBAR_LOG");
    if (!env || env[0] == '\0') return;
    if (streq_ci(env, "error") || streq_ci(env, "err")) {
        g_log_level = STB_LOG_ERROR;
    } else if (streq_ci(env, "warn") || streq_ci(env, "warning")) {
        g_log_level = STB_LOG_WARN;
    } else if (streq_ci(env, "info")) {
        g_log_level = STB_LOG_INFO;
    } else if (streq_ci(env, "debug") || strcmp(env, "1") == 0) {
        g_log_level = STB_LOG_DEBUG;
    }
}

enum stb_log_level stb_log_get_level(void) {
    if (!g_log_inited) stb_log_init();
    return g_log_level;
}

void stb_log(enum stb_log_level level, const char *fmt, ...) {
    if (!g_log_inited) stb_log_init();
    if (level > g_log_level) return;

    const char *tag = "";
    switch (level) {
    case STB_LOG_ERROR: tag = "ERROR: "; break;
    case STB_LOG_WARN:  tag = "WARN: ";  break;
    case STB_LOG_DEBUG: tag = "DEBUG: "; break;
    default:            tag = "";        break;
    }

    fprintf(stderr, "[wls-topbar] %s", tag);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static const char *DEFAULT_CONFIG_TEXT =
    "# wls-topbar configuration — Wayland Simple Topbar\n"
    "# Lookup order:\n"
    "#   1. --config <path> (or -c <path>)\n"
    "#   2. $WLS_TOPBAR_CONFIG (fallback: $SCROLLTB_CONFIG)\n"
    "#   3. $XDG_CONFIG_HOME/wls-topbar/config.conf (default: ~/.config/wls-topbar/config.conf)\n"
    "\n"
    "height          = 30\n"
    "font_size       = 13\n"
    "font            = auto\n"
    "font_bold       = auto\n"
    "\n"
    "# Optional shared wls suite theme (~/.config/wls/theme.conf is auto-loaded if present;\n"
    "# set theme = none to disable, or uncomment colors below to override)\n"
    "# theme         = ~/.config/wls/theme.conf\n"
    "# bg_color      = #14171EE8\n"
    "# border_color  = #2C3444FF\n"
    "# fg_color      = #DCE3F0FF\n"
    "# muted_color   = #7A8599FF\n"
    "# accent_color  = #7FC8FFFF\n"
    "# hover_color   = #FFFFFF18\n"
    "\n"
    "clock_format    = %a %b %e  %H:%M\n"
    "clock_seconds   = false\n"
    "show_title      = true\n"
    "show_workspaces = true\n"
    "show_cpu        = true\n"
    "cpu_interval    = 5\n"
    "show_ram        = true\n"
    "show_net        = true\n"
    "show_volume     = true\n"
    "show_mic        = true\n"
    "show_brightness = true\n"
    "show_battery    = true\n"
    "battery_detailed = true\n"
    "show_kb_layout  = false\n"
    "show_output     = false\n"
    "ipc             = true\n"
    "# output        = DP-1\n"
    "# status_file   = $XDG_RUNTIME_DIR/wls-topbar/status.txt\n"
    "\n"
    "# Optional left-click shell hooks (empty = built-in click behavior)\n"
    "# on_click_wifi       = nm-connection-editor\n"
    "# on_click_cpu        = wls-term -e btop\n"
    "# on_click_ram        = wls-term -e btop\n"
    "# on_click_battery    = wls-term -e powertop\n"
    "# on_click_clock      = gsimplecal\n"
    "# on_click_volume     = pavucontrol\n"
    "# on_click_brightness = brightnessctl set 50%\n"
    "# on_click_kb_layout  = wls-wm-msg action switch-kb-layout\n"
    "# on_click_status     = notify-send status\n";

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return s;
}

static bool streq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool parse_bool(const char *val, bool *out) {
    if (streq_ci(val, "true") || streq_ci(val, "on") || streq_ci(val, "yes") ||
        strcmp(val, "1") == 0) {
        *out = true;
        return true;
    }
    if (streq_ci(val, "false") || streq_ci(val, "off") || streq_ci(val, "no") ||
        strcmp(val, "0") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool parse_int_range(const char *val, int min_v, int max_v, int *out) {
    if (!val || val[0] == '\0' || isspace((unsigned char)val[0])) return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (errno == ERANGE || end == val || *end != '\0') return false;
    if (v < (long)min_v || v > (long)max_v) return false;
    *out = (int)v;
    return true;
}

static bool parse_hex_color_alpha(const char *s, uint8_t default_alpha, struct stb_color *out) {
    if (!s) return false;
    if (*s == '#') s++;
    size_t len = strlen(s);
    if (len != 6 && len != 8) return false;
    for (size_t i = 0; i < len; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    unsigned long v = strtoul(s, NULL, 16);
    if (len == 6) {
        out->r = (uint8_t)((v >> 16) & 0xFFu);
        out->g = (uint8_t)((v >> 8) & 0xFFu);
        out->b = (uint8_t)(v & 0xFFu);
        out->a = default_alpha;
    } else {
        out->r = (uint8_t)((v >> 24) & 0xFFu);
        out->g = (uint8_t)((v >> 16) & 0xFFu);
        out->b = (uint8_t)((v >> 8) & 0xFFu);
        out->a = (uint8_t)(v & 0xFFu);
    }
    return true;
}

static bool parse_hex_color(const char *s, struct stb_color *out) {
    return parse_hex_color_alpha(s, 0xFFu, out);
}

static void strip_config_comment(char *line) {
    for (char *p = line; *p; p++) {
        if (*p == '#' && (p == line || isspace((unsigned char)p[-1]))) {
            char *eq_before = strchr(line, '=');
            if (!eq_before || p < eq_before) {
                *p = '\0';
                break;
            }
            /* Keep '#<token>' when it is the first non-space token after '=' */
            char *q = eq_before + 1;
            while (q < p && isspace((unsigned char)*q)) q++;
            if (q == p && p[1] != '\0' && !isspace((unsigned char)p[1])) {
                continue;
            }
            *p = '\0';
            break;
        }
    }
}

static bool expand_home_path(const char *raw, char *out, size_t cap) {
    if (!raw || !out || cap == 0) return false;
    if (raw[0] == '~' && (raw[1] == '/' || raw[1] == '\0')) {
        const char *home = getenv("HOME");
        if (!home || home[0] == '\0') return false;
        int n = snprintf(out, cap, "%s%s", home, raw + 1);
        return n > 0 && (size_t)n < cap;
    }
    int n = snprintf(out, cap, "%s", raw);
    return n > 0 && (size_t)n < cap;
}

bool stb_expand_path(const char *raw, char *out, size_t cap) {
    if (!raw || !out || cap == 0) return false;
    if (raw[0] == '~' && (raw[1] == '/' || raw[1] == '\0')) {
        return expand_home_path(raw, out, cap);
    }
    const char *rest = NULL;
    if (strncmp(raw, "$XDG_RUNTIME_DIR", 16) == 0 &&
        (raw[16] == '/' || raw[16] == '\0')) {
        rest = raw + 16;
    } else if (strncmp(raw, "${XDG_RUNTIME_DIR}", 18) == 0 &&
               (raw[18] == '/' || raw[18] == '\0')) {
        rest = raw + 18;
    }
    if (rest) {
        const char *xdg_rt = getenv("XDG_RUNTIME_DIR");
        int n;
        if (xdg_rt && xdg_rt[0] != '\0') {
            n = snprintf(out, cap, "%s%s", xdg_rt, rest);
        } else {
            n = snprintf(out, cap, "/tmp/wls-topbar-%u%s", (unsigned)geteuid(), rest);
        }
        return n > 0 && (size_t)n < cap;
    }
    int n = snprintf(out, cap, "%s", raw);
    return n > 0 && (size_t)n < cap;
}

static void reset_default_colors(struct stb_config *cfg) {
    cfg->bg_color     = (struct stb_color){ 0x14, 0x17, 0x1E, 0xE8 };
    cfg->border_color = (struct stb_color){ 0x2C, 0x34, 0x44, 0xFF };
    cfg->fg_color     = (struct stb_color){ 0xDC, 0xE3, 0xF0, 0xFF };
    cfg->muted_color  = (struct stb_color){ 0x7A, 0x85, 0x99, 0xFF };
    cfg->accent_color = (struct stb_color){ 0x7F, 0xC8, 0xFF, 0xFF };
    cfg->hover_color  = (struct stb_color){ 0xFF, 0xFF, 0xFF, 0x18 };
}

static struct stb_color derive_hover_color(struct stb_color bg) {
    if (stb_color_is_light(bg)) {
        return (struct stb_color){ 0x00, 0x00, 0x00, 0x18 };
    }
    return (struct stb_color){ 0xFF, 0xFF, 0xFF, 0x18 };
}

static bool load_theme_file(struct stb_config *next, const char *raw_path, int depth) {
    if (!next || !raw_path || raw_path[0] == '\0') return false;
    if (depth >= 1) {
        stb_log(STB_LOG_WARN, "%s: nested 'theme' include is not allowed (max depth 1)", raw_path);
        return false;
    }

    char resolved[560];
    if (!expand_home_path(raw_path, resolved, sizeof(resolved))) {
        stb_log(STB_LOG_WARN, "theme path '%s': failed to resolve path", raw_path);
        return false;
    }

    int fd = open(resolved, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        stb_log(STB_LOG_WARN, "%s: failed to open theme file: %s", resolved, strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        stb_log(STB_LOG_WARN, "%s: fstat failed on theme file: %s", resolved, strerror(errno));
        close(fd);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        stb_log(STB_LOG_WARN, "%s: theme path is not a regular file", resolved);
        close(fd);
        return false;
    }
    if (st.st_size > (1024 * 1024)) {
        stb_log(STB_LOG_WARN, "%s: theme file exceeds 1 MiB limit", resolved);
        close(fd);
        return false;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        stb_log(STB_LOG_WARN, "%s: fdopen failed on theme file: %s", resolved, strerror(errno));
        close(fd);
        return false;
    }

    char line[512];
    int lineno = 0;
    bool ok = true;

    while (fgets(line, sizeof(line), f)) {
        lineno++;
        size_t line_len = strlen(line);
        if (line_len == sizeof(line) - 1u && line[line_len - 1u] != '\n' && !feof(f)) {
            stb_log(STB_LOG_WARN, "%s:%d: theme line exceeds %zu-byte limit",
                    resolved, lineno, sizeof(line) - 1u);
            ok = false;
            break;
        }
        strip_config_comment(line);
        char *s = trim(line);
        if (*s == '\0') continue;

        char *eq = strchr(s, '=');
        if (!eq) {
            stb_log(STB_LOG_WARN, "%s:%d: expected 'key = value' in theme file", resolved, lineno);
            ok = false;
            break;
        }
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);

        if (streq_ci(key, "theme")) {
            stb_log(STB_LOG_WARN, "%s:%d: nested 'theme' include is not allowed (max depth 1)",
                    resolved, lineno);
            ok = false;
            break;
        } else if (streq_ci(key, "bg")) {
            if (!parse_hex_color_alpha(val, 0xE8u, &next->bg_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid theme bg '%s' (expected #RRGGBB or #RRGGBBAA)",
                        resolved, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "fg")) {
            if (!parse_hex_color_alpha(val, 0xFFu, &next->fg_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid theme fg '%s' (expected #RRGGBB or #RRGGBBAA)",
                        resolved, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "accent")) {
            if (!parse_hex_color_alpha(val, 0xFFu, &next->accent_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid theme accent '%s' (expected #RRGGBB or #RRGGBBAA)",
                        resolved, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "muted")) {
            if (!parse_hex_color_alpha(val, 0xFFu, &next->muted_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid theme muted '%s' (expected #RRGGBB or #RRGGBBAA)",
                        resolved, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "border")) {
            if (!parse_hex_color_alpha(val, 0xFFu, &next->border_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid theme border '%s' (expected #RRGGBB or #RRGGBBAA)",
                        resolved, lineno, val);
                ok = false;
                break;
            }
        } else {
            stb_log(STB_LOG_WARN, "%s:%d: ignoring unknown theme key '%s'", resolved, lineno, key);
        }
    }

    if (ok && ferror(f)) {
        stb_log(STB_LOG_WARN, "%s: read error while parsing theme file", resolved);
        ok = false;
    }

    fclose(f);
    return ok;
}

void stb_config_free(struct stb_config *cfg) {
    if (!cfg) return;
    free(cfg->font_path);           cfg->font_path = NULL;
    free(cfg->font_bold_path);      cfg->font_bold_path = NULL;
    free(cfg->output);              cfg->output = NULL;
    free(cfg->status_file);         cfg->status_file = NULL;
    free(cfg->on_click_wifi);       cfg->on_click_wifi = NULL;
    free(cfg->on_click_cpu);        cfg->on_click_cpu = NULL;
    free(cfg->on_click_ram);        cfg->on_click_ram = NULL;
    free(cfg->on_click_battery);    cfg->on_click_battery = NULL;
    free(cfg->on_click_clock);      cfg->on_click_clock = NULL;
    free(cfg->on_click_volume);     cfg->on_click_volume = NULL;
    free(cfg->on_click_brightness); cfg->on_click_brightness = NULL;
    free(cfg->on_click_kb_layout);  cfg->on_click_kb_layout = NULL;
    free(cfg->on_click_status);     cfg->on_click_status = NULL;
    free(cfg->path);                cfg->path = NULL;
}

static void set_opt_str(char **dst, const char *val) {
    free(*dst);
    *dst = (val && val[0] != '\0') ? strdup(val) : NULL;
}

void stb_config_init_defaults(struct stb_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->height       = 30;
    cfg->font_size    = 13;
    cfg->bg_color     = (struct stb_color){ 0x14, 0x17, 0x1E, 0xE8 };
    cfg->border_color = (struct stb_color){ 0x2C, 0x34, 0x44, 0xFF };
    cfg->fg_color     = (struct stb_color){ 0xDC, 0xE3, 0xF0, 0xFF };
    cfg->muted_color  = (struct stb_color){ 0x7A, 0x85, 0x99, 0xFF };
    cfg->accent_color = (struct stb_color){ 0x7F, 0xC8, 0xFF, 0xFF };
    cfg->hover_color  = (struct stb_color){ 0xFF, 0xFF, 0xFF, 0x18 };
    snprintf(cfg->clock_format, sizeof(cfg->clock_format), "%s", "%a %b %e  %H:%M");
    cfg->clock_seconds   = false;
    cfg->show_title      = true;
    cfg->show_workspaces = true;
    cfg->show_cpu         = true;
    cfg->cpu_interval     = 5;
    cfg->show_ram         = true;
    cfg->show_net         = true;
    cfg->show_volume      = true;
    cfg->show_mic         = true;
    cfg->show_brightness  = true;
    cfg->show_battery     = true;
    cfg->battery_detailed = true;
    cfg->show_kb_layout   = false;
    cfg->show_output      = false;
    cfg->use_ipc          = true;
}

bool stb_config_load_file(struct stb_config *cfg, const char *path) {
    if (!cfg || !path) return false;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        stb_log(STB_LOG_WARN, "%s: failed to open config: %s", path, strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        stb_log(STB_LOG_WARN, "%s: fstat failed: %s", path, strerror(errno));
        close(fd);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        stb_log(STB_LOG_WARN, "%s: config path is not a regular file", path);
        close(fd);
        return false;
    }
    if (st.st_size > (1024 * 1024)) {
        stb_log(STB_LOG_WARN, "%s: config file exceeds 1 MiB limit", path);
        close(fd);
        return false;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        stb_log(STB_LOG_WARN, "%s: fdopen failed: %s", path, strerror(errno));
        close(fd);
        return false;
    }

    struct stb_config next;
    stb_config_init_defaults(&next);
    next.path = strdup(path);

    /* Auto-load optional shared suite theme (~/.config/wls/theme.conf) before user config */
    {
        char shared_theme[560];
        shared_theme[0] = '\0';
        const char *xdg_cfg = getenv("XDG_CONFIG_HOME");
        const char *home = getenv("HOME");
        if (xdg_cfg && xdg_cfg[0] != '\0') {
            snprintf(shared_theme, sizeof(shared_theme), "%s/wls/theme.conf", xdg_cfg);
        } else if (home && home[0] != '\0') {
            snprintf(shared_theme, sizeof(shared_theme), "%s/.config/wls/theme.conf", home);
        }
        if (shared_theme[0] != '\0' && access(shared_theme, R_OK) == 0) {
            struct stb_config tmp_theme;
            stb_config_init_defaults(&tmp_theme);
            if (load_theme_file(&tmp_theme, shared_theme, 0)) {
                next.bg_color = tmp_theme.bg_color;
                next.border_color = tmp_theme.border_color;
                next.fg_color = tmp_theme.fg_color;
                next.muted_color = tmp_theme.muted_color;
                next.accent_color = tmp_theme.accent_color;
            }
            stb_config_free(&tmp_theme);
        }
    }

    char line[512];
    int lineno = 0;
    bool ok = true;
    bool hover_explicit = false;

    while (fgets(line, sizeof(line), f)) {
        lineno++;
        size_t line_len = strlen(line);
        if (line_len == sizeof(line) - 1u && line[line_len - 1u] != '\n' && !feof(f)) {
            stb_log(STB_LOG_WARN, "%s:%d: config line exceeds %zu-byte limit",
                    path, lineno, sizeof(line) - 1u);
            ok = false;
            break;
        }
        strip_config_comment(line);

        char *s = trim(line);
        if (*s == '\0') continue;

        char *eq = strchr(s, '=');
        if (!eq) {
            stb_log(STB_LOG_WARN, "%s:%d: expected 'key = value'", path, lineno);
            ok = false;
            break;
        }
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);

        if (streq_ci(key, "height")) {
            int h = 0;
            if (!parse_int_range(val, 20, 64, &h)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid height '%s' (expected integer 20..64)",
                        path, lineno, val);
                ok = false;
                break;
            }
            next.height = h;
        } else if (streq_ci(key, "font_size")) {
            int fs = 0;
            if (!parse_int_range(val, 8, 32, &fs)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid font_size '%s' (expected integer 8..32)",
                        path, lineno, val);
                ok = false;
                break;
            }
            next.font_size = fs;
        } else if (streq_ci(key, "font")) {
            free(next.font_path);
            if (streq_ci(val, "auto") || *val == '\0') {
                next.font_path = NULL;
            } else {
                char resolved[560];
                next.font_path = expand_home_path(val, resolved, sizeof(resolved))
                    ? strdup(resolved) : strdup(val);
            }
        } else if (streq_ci(key, "font_bold")) {
            free(next.font_bold_path);
            if (streq_ci(val, "auto") || *val == '\0') {
                next.font_bold_path = NULL;
            } else {
                char resolved[560];
                next.font_bold_path = expand_home_path(val, resolved, sizeof(resolved))
                    ? strdup(resolved) : strdup(val);
            }
        } else if (streq_ci(key, "theme")) {
            if (streq_ci(val, "none")) {
                reset_default_colors(&next);
                hover_explicit = false;
            } else if (*val != '\0') {
                if (!load_theme_file(&next, val, 0)) {
                    stb_log(STB_LOG_WARN, "%s:%d: failed to load theme '%s'", path, lineno, val);
                    ok = false;
                    break;
                }
            }
        } else if (streq_ci(key, "bg_color")) {
            if (!parse_hex_color(val, &next.bg_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid bg_color '%s' (expected #RRGGBB or #RRGGBBAA)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "border_color")) {
            if (!parse_hex_color(val, &next.border_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid border_color '%s' (expected #RRGGBB or #RRGGBBAA)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "fg_color")) {
            if (!parse_hex_color(val, &next.fg_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid fg_color '%s' (expected #RRGGBB or #RRGGBBAA)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "muted_color")) {
            if (!parse_hex_color(val, &next.muted_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid muted_color '%s' (expected #RRGGBB or #RRGGBBAA)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "accent_color")) {
            if (!parse_hex_color(val, &next.accent_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid accent_color '%s' (expected #RRGGBB or #RRGGBBAA)",
                        path, lineno, val);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "hover_color")) {
            if (!parse_hex_color(val, &next.hover_color)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid hover_color '%s' (expected #RRGGBB or #RRGGBBAA)",
                        path, lineno, val);
                ok = false;
                break;
            }
            hover_explicit = true;
        } else if (streq_ci(key, "clock_format")) {
            snprintf(next.clock_format, sizeof(next.clock_format), "%s", val);
        } else if (streq_ci(key, "clock_seconds")) {
            if (!parse_bool(val, &next.clock_seconds)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_title")) {
            if (!parse_bool(val, &next.show_title)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_workspaces")) {
            if (!parse_bool(val, &next.show_workspaces)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_cpu")) {
            if (!parse_bool(val, &next.show_cpu)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "cpu_interval")) {
            int ci = 0;
            if (!parse_int_range(val, 1, 60, &ci)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid cpu_interval '%s' (expected integer 1..60)",
                        path, lineno, val);
                ok = false;
                break;
            }
            next.cpu_interval = ci;
        } else if (streq_ci(key, "show_ram")) {
            if (!parse_bool(val, &next.show_ram)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_net")) {
            if (!parse_bool(val, &next.show_net)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_volume")) {
            if (!parse_bool(val, &next.show_volume)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_mic")) {
            if (!parse_bool(val, &next.show_mic)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_brightness")) {
            if (!parse_bool(val, &next.show_brightness)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_battery")) {
            if (!parse_bool(val, &next.show_battery)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "battery_detailed")) {
            if (!parse_bool(val, &next.battery_detailed)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_kb_layout")) {
            if (!parse_bool(val, &next.show_kb_layout)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "show_output")) {
            if (!parse_bool(val, &next.show_output)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "ipc")) {
            if (!parse_bool(val, &next.use_ipc)) {
                stb_log(STB_LOG_WARN, "%s:%d: invalid boolean '%s' for '%s'", path, lineno, val, key);
                ok = false;
                break;
            }
        } else if (streq_ci(key, "output")) {
            set_opt_str(&next.output, streq_ci(val, "auto") ? NULL : val);
        } else if (streq_ci(key, "status_file")) {
            if (val[0] == '\0') {
                set_opt_str(&next.status_file, NULL);
            } else {
                char resolved[560];
                set_opt_str(&next.status_file,
                            stb_expand_path(val, resolved, sizeof(resolved)) ? resolved : val);
            }
        } else if (streq_ci(key, "on_click_wifi")) {
            set_opt_str(&next.on_click_wifi, val);
        } else if (streq_ci(key, "on_click_cpu")) {
            set_opt_str(&next.on_click_cpu, val);
        } else if (streq_ci(key, "on_click_ram")) {
            set_opt_str(&next.on_click_ram, val);
        } else if (streq_ci(key, "on_click_battery")) {
            set_opt_str(&next.on_click_battery, val);
        } else if (streq_ci(key, "on_click_clock")) {
            set_opt_str(&next.on_click_clock, val);
        } else if (streq_ci(key, "on_click_volume")) {
            set_opt_str(&next.on_click_volume, val);
        } else if (streq_ci(key, "on_click_brightness")) {
            set_opt_str(&next.on_click_brightness, val);
        } else if (streq_ci(key, "on_click_kb_layout")) {
            set_opt_str(&next.on_click_kb_layout, val);
        } else if (streq_ci(key, "on_click_status")) {
            set_opt_str(&next.on_click_status, val);
        } else {
            stb_log(STB_LOG_WARN, "%s:%d: unknown key '%s'", path, lineno, key);
            ok = false;
            break;
        }
    }

    if (ok && ferror(f)) {
        stb_log(STB_LOG_WARN, "%s: read error while parsing config file", path);
        ok = false;
    }

    fclose(f);
    if (!ok) {
        stb_config_free(&next);
        return false;
    }

    if (!hover_explicit) {
        next.hover_color = derive_hover_color(next.bg_color);
    }

    stb_config_free(cfg);
    *cfg = next;
    return true;
}

static bool mkdir_p(const char *dir) {
    char tmp[512];
    size_t len = strlen(dir);
    if (len == 0 || len >= sizeof(tmp)) return false;
    memcpy(tmp, dir, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return false;
            *p = '/';
        }
    }
    return (mkdir(tmp, 0755) == 0 || errno == EEXIST);
}

bool stb_config_load_auto(struct stb_config *cfg, const char *override_path) {
    stb_config_init_defaults(cfg);

    if (override_path) {
        return stb_config_load_file(cfg, override_path);
    }
    const char *env = getenv("WLS_TOPBAR_CONFIG");
    if (!env || env[0] == '\0') env = getenv("SCROLLTB_CONFIG");
    if (env && env[0] != '\0') {
        return stb_config_load_file(cfg, env);
    }

    char dir[512];
    char path[560];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0] != '\0') {
        snprintf(dir, sizeof(dir), "%s/wls-topbar", xdg);
    } else if (home && home[0] != '\0') {
        snprintf(dir, sizeof(dir), "%s/.config/wls-topbar", home);
    } else {
        return true;
    }

    snprintf(path, sizeof(path), "%s/config.conf", dir);
    if (access(path, R_OK) != 0 && mkdir_p(dir)) {
        FILE *f = fopen(path, "wx");
        if (f) {
            fwrite(DEFAULT_CONFIG_TEXT, 1, strlen(DEFAULT_CONFIG_TEXT), f);
            fclose(f);
            stb_log(STB_LOG_INFO, "created default config at %s", path);
        }
    }
    if (access(path, R_OK) == 0) {
        return stb_config_load_file(cfg, path);
    }
    return true;
}

void stb_splice_clock_seconds(const char *fmt, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (!fmt || fmt[0] == '\0') {
        snprintf(out, cap, "%%a %%b %%e  %%H:%%M:%%S");
        return;
    }

    /* If format already includes seconds (%S, %T, %X, %r), preserve it verbatim */
    for (const char *p = fmt; *p; p++) {
        if (*p == '%' && p[1] != '\0') {
            if (p[1] == '%') {
                p++;
                continue;
            }
            if (p[1] == 'S' || p[1] == 'T' || p[1] == 'X' || p[1] == 'r') {
                snprintf(out, cap, "%s", fmt);
                return;
            }
        }
    }

    /* Splice :%S after %H:%M, %I:%M, %k:%M, %l:%M, or expand %R -> %H:%M:%S */
    size_t pos = 0;
    bool spliced = false;
    for (const char *p = fmt; *p && pos + 1 < cap; ) {
        if (p[0] == '%' && p[1] == '%') {
            if (pos + 2 < cap) {
                out[pos++] = '%';
                out[pos++] = '%';
            }
            p += 2;
            continue;
        }
        if (!spliced && p[0] == '%' &&
            (p[1] == 'H' || p[1] == 'I' || p[1] == 'k' || p[1] == 'l') &&
            p[2] == ':' && p[3] == '%' && p[4] == 'M') {
            static const char sec[] = ":%S";
            if (pos + 5 + 3 < cap) {
                memcpy(out + pos, p, 5);
                pos += 5;
                memcpy(out + pos, sec, 3);
                pos += 3;
                spliced = true;
                p += 5;
                continue;
            }
        }
        if (!spliced && p[0] == '%' && p[1] == 'R') {
            static const char hms[] = "%H:%M:%S";
            if (pos + 8 < cap) {
                memcpy(out + pos, hms, 8);
                pos += 8;
                spliced = true;
                p += 2;
                continue;
            }
        }
        out[pos++] = *p++;
    }
    out[pos] = '\0';

    if (!spliced) {
        snprintf(out, cap, "%%a %%b %%e  %%H:%%M:%%S");
    }
}

int stb_effective_poll_interval(const struct stb_config *cfg, bool show_seconds) {
    if (show_seconds) return 1;
    if (!cfg) return 5;
    bool any_probe = cfg->show_cpu || cfg->show_ram || cfg->show_battery ||
                     cfg->show_brightness || cfg->show_volume || cfg->show_mic ||
                     cfg->show_net;
    if (!any_probe) return 60;
    return cfg->cpu_interval >= 1 ? cfg->cpu_interval : 5;
}

void stb_compute_next_timer_delay(const struct timespec *now_rt,
                                  bool show_seconds,
                                  int effective_poll_sec,
                                  struct timespec *out_delay) {
    if (!out_delay) return;
    if (effective_poll_sec < 1) effective_poll_sec = 5;
    if (!now_rt) {
        out_delay->tv_sec = (time_t)effective_poll_sec;
        out_delay->tv_nsec = 0;
        return;
    }

    long nsec = now_rt->tv_nsec;
    if (nsec < 0) nsec = 0;
    if (nsec >= 1000000000L) nsec = 999999999L;

    time_t wall_sec;
    long wall_nsec;
    if (show_seconds) {
        if (nsec > 0) {
            wall_sec = 0;
            wall_nsec = 1000000000L - nsec;
        } else {
            wall_sec = 1;
            wall_nsec = 0;
        }
    } else {
        time_t mod60 = now_rt->tv_sec % 60;
        if (mod60 < 0) mod60 += 60;
        wall_sec = 60 - mod60;
        wall_nsec = 0;
        if (nsec > 0) {
            wall_sec -= 1;
            wall_nsec = 1000000000L - nsec;
        }
    }

    if (wall_sec < (time_t)effective_poll_sec) {
        out_delay->tv_sec = wall_sec;
        out_delay->tv_nsec = wall_nsec;
    } else {
        out_delay->tv_sec = (time_t)effective_poll_sec;
        out_delay->tv_nsec = 0;
    }
    if (out_delay->tv_sec == 0 && out_delay->tv_nsec == 0) {
        out_delay->tv_nsec = 1000000L;
    }
}
