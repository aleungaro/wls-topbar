#define _DEFAULT_SOURCE
#include "wls_topbar.h"

#include <ctype.h>
#include <dirent.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define GLYPH_CACHE_CAP           512
#define GLYPH_PROBE_LEN           4u
#define STB_MAX_FONT_SCAN_ENTRIES 2048

struct cached_glyph {
    uint32_t codepoint;
    int px_size;
    bool bold;
    bool valid;
    int width;
    int rows;
    int left;
    int top;
    int advance_x;
    uint8_t *bitmap;
    size_t bitmap_cap;
};

struct stb_renderer {
    FT_Library ft;
    FT_Face face_reg;
    FT_Face face_bold;
    int cur_px_size;
    int ascender;
    int descender;
    uint32_t evict_cursor;
    struct cached_glyph cache[GLYPH_CACHE_CAP];
};

/* ---------- Premultiplied ARGB8888 Pixel Blending ---------- */

static inline uint32_t pack_premul(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint32_t pr = ((uint32_t)r * a + 127u) / 255u;
    uint32_t pg = ((uint32_t)g * a + 127u) / 255u;
    uint32_t pb = ((uint32_t)b * a + 127u) / 255u;
    return ((uint32_t)a << 24) | (pr << 16) | (pg << 8) | pb;
}

static inline uint32_t div255(uint32_t x) {
    return (x + 1u + (x >> 8)) >> 8;
}

static inline void blend_premul(uint32_t *dst, uint32_t sa,
                                uint32_t sr, uint32_t sg, uint32_t sb) {
    if (sa == 0) return;
    if (sa == 255u) {
        *dst = (255u << 24) | (sr << 16) | (sg << 8) | sb;
        return;
    }

    uint32_t d = *dst;
    uint32_t da = (d >> 24) & 0xFFu;
    uint32_t dr = (d >> 16) & 0xFFu;
    uint32_t dg = (d >> 8)  & 0xFFu;
    uint32_t db = d & 0xFFu;

    uint32_t inv = 255u - sa;
    uint32_t oa = sa + div255(da * inv + 127u);
    uint32_t or_ = sr + div255(dr * inv + 127u);
    uint32_t og = sg + div255(dg * inv + 127u);
    uint32_t ob = sb + div255(db * inv + 127u);
    if (oa > 255u) oa = 255u;
    if (or_ > 255u) or_ = 255u;
    if (og > 255u) og = 255u;
    if (ob > 255u) ob = 255u;

    *dst = (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

static inline void blend_pixel(uint32_t *dst, struct stb_color col, uint8_t cov) {
    uint32_t sa = ((uint32_t)col.a * (uint32_t)cov + 127u) / 255u;
    if (sa == 0) return;

    uint32_t sr = ((uint32_t)col.r * sa + 127u) / 255u;
    uint32_t sg = ((uint32_t)col.g * sa + 127u) / 255u;
    uint32_t sb = ((uint32_t)col.b * sa + 127u) / 255u;

    blend_premul(dst, sa, sr, sg, sb);
}

static void fill_rect(uint32_t *px, int bw, int bh,
                      int x, int y, int w, int h, struct stb_color col) {
    if (col.a == 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > bw ? bw : x + w;
    int y1 = y + h > bh ? bh : y + h;

    uint32_t sa = col.a;
    uint32_t sr = ((uint32_t)col.r * sa + 127u) / 255u;
    uint32_t sg = ((uint32_t)col.g * sa + 127u) / 255u;
    uint32_t sb = ((uint32_t)col.b * sa + 127u) / 255u;

    if (sa == 255u) {
        uint32_t packed = (255u << 24) | (sr << 16) | (sg << 8) | sb;
        for (int py = y0; py < y1; py++) {
            uint32_t *row = px + py * bw;
            for (int px_i = x0; px_i < x1; px_i++) {
                row[px_i] = packed;
            }
        }
        return;
    }

    for (int py = y0; py < y1; py++) {
        uint32_t *row = px + py * bw;
        for (int px_i = x0; px_i < x1; px_i++) {
            blend_premul(&row[px_i], sa, sr, sg, sb);
        }
    }
}

static void fill_rounded_sdf_region(uint32_t *px, int bw, int bh,
                                    int qx0, int qy0, int qx1, int qy1,
                                    double cx, double cy, double hw, double hh,
                                    double r, struct stb_color col,
                                    uint32_t full_sa, uint32_t full_sr,
                                    uint32_t full_sg, uint32_t full_sb) {
    if (qx0 < 0) qx0 = 0;
    if (qy0 < 0) qy0 = 0;
    if (qx1 > bw) qx1 = bw;
    if (qy1 > bh) qy1 = bh;
    if (qx0 >= qx1 || qy0 >= qy1) return;

    double inner_x = hw - r;
    double inner_y = hh - r;
    for (int py = qy0; py < qy1; py++) {
        double dy = fabs(((double)py + 0.5) - cy) - inner_y;
        if (dy >= r + 0.75) continue;
        uint32_t *row = px + py * bw;
        for (int pxi = qx0; pxi < qx1; pxi++) {
            double dx = fabs(((double)pxi + 0.5) - cx) - inner_x;
            double dist;
            if (dx <= 0.0 && dy <= 0.0) {
                dist = (dx > dy ? dx : dy) - r;
            } else if (dx <= 0.0) {
                dist = dy - r;
            } else if (dy <= 0.0) {
                dist = dx - r;
            } else {
                dist = sqrt(dx * dx + dy * dy) - r;
            }
            if (dist >= 0.75) continue;
            if (dist <= -0.75) {
                blend_premul(&row[pxi], full_sa, full_sr, full_sg, full_sb);
            } else {
                double t = (0.75 - dist) / 1.5;
                uint8_t cov = (uint8_t)(t * 255.0 + 0.5);
                blend_pixel(&row[pxi], col, cov);
            }
        }
    }
}

static void fill_rounded_rect(uint32_t *px, int bw, int bh,
                              double x, double y, double w, double h,
                              double radius, struct stb_color col) {
    if (w <= 0.0 || h <= 0.0 || col.a == 0) return;
    double hw = w * 0.5;
    double hh = h * 0.5;
    double r = radius;
    if (r < 0.0) r = 0.0;
    if (r > hw) r = hw;
    if (r > hh) r = hh;
    double cx = x + hw;
    double cy = y + hh;

    int x0 = (int)floor(x - 1.0);
    int y0 = (int)floor(y - 1.0);
    int x1 = (int)ceil(x + w + 1.0);
    int y1 = (int)ceil(y + h + 1.0);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > bw) x1 = bw;
    if (y1 > bh) y1 = bh;
    if (x0 >= x1 || y0 >= y1) return;

    uint32_t full_sa = col.a;
    uint32_t full_sr = ((uint32_t)col.r * full_sa + 127u) / 255u;
    uint32_t full_sg = ((uint32_t)col.g * full_sa + 127u) / 255u;
    uint32_t full_sb = ((uint32_t)col.b * full_sa + 127u) / 255u;

    /* Integer bounds for full-coverage straight edges (dist <= -0.75) and
     * corner-free interior strips (dx <= 0 / dy <= 0). */
    int fx0 = (int)ceil(x + 0.25);
    int fx1 = (int)floor(x + w - 1.25) + 1;
    int fy0 = (int)ceil(y + 0.25);
    int fy1 = (int)floor(y + h - 1.25) + 1;

    int ix0 = (int)ceil(x + r - 0.5);
    int ix1 = (int)floor(x + w - r - 0.5) + 1;
    int iy0 = (int)ceil(y + r - 0.5);
    int iy1 = (int)floor(y + h - r - 0.5) + 1;

    if (ix0 < fx0) ix0 = fx0;
    if (ix1 > fx1) ix1 = fx1;
    if (iy0 < fy0) iy0 = fy0;
    if (iy1 > fy1) iy1 = fy1;

    if (fx0 < x0) fx0 = x0;
    if (fx0 > x1) fx0 = x1;
    if (fx1 < x0) fx1 = x0;
    if (fx1 > x1) fx1 = x1;
    if (ix0 < x0) ix0 = x0;
    if (ix0 > x1) ix0 = x1;
    if (ix1 < x0) ix1 = x0;
    if (ix1 > x1) ix1 = x1;

    if (fy0 < y0) fy0 = y0;
    if (fy0 > y1) fy0 = y1;
    if (fy1 < y0) fy1 = y0;
    if (fy1 > y1) fy1 = y1;
    if (iy0 < y0) iy0 = y0;
    if (iy0 > y1) iy0 = y1;
    if (iy1 < y0) iy1 = y0;
    if (iy1 > y1) iy1 = y1;

    /* Small shapes / circles with no flat interior: run SDF directly */
    if (ix0 >= ix1 || iy0 >= iy1 || fx0 >= fx1 || fy0 >= fy1) {
        fill_rounded_sdf_region(px, bw, bh, x0, y0, x1, y1,
                                cx, cy, hw, hh, r, col,
                                full_sa, full_sr, full_sg, full_sb);
        return;
    }

    /* 1. Central horizontal band [iy0, iy1): fast fill_rect + 1D left/right AA */
    fill_rect(px, bw, bh, fx0, iy0, fx1 - fx0, iy1 - iy0, col);
    for (int side = 0; side < 2; side++) {
        int sx0 = (side == 0) ? x0 : fx1;
        int sx1 = (side == 0) ? fx0 : x1;
        for (int pxi = sx0; pxi < sx1; pxi++) {
            double dist = fabs(((double)pxi + 0.5) - cx) - hw;
            if (dist >= 0.75) continue;
            uint32_t sa, sr, sg, sb;
            if (dist <= -0.75) {
                sa = full_sa; sr = full_sr; sg = full_sg; sb = full_sb;
            } else {
                double t = (0.75 - dist) / 1.5;
                uint8_t cov = (uint8_t)(t * 255.0 + 0.5);
                sa = ((uint32_t)col.a * (uint32_t)cov + 127u) / 255u;
                if (sa == 0) continue;
                sr = ((uint32_t)col.r * sa + 127u) / 255u;
                sg = ((uint32_t)col.g * sa + 127u) / 255u;
                sb = ((uint32_t)col.b * sa + 127u) / 255u;
            }
            for (int py = iy0; py < iy1; py++) {
                blend_premul(&px[py * bw + pxi], sa, sr, sg, sb);
            }
        }
    }

    /* 2. Top & bottom interior strips [ix0, ix1): fast fill_rect + 1D top/bottom AA */
    if (fy0 < iy0) {
        fill_rect(px, bw, bh, ix0, fy0, ix1 - ix0, iy0 - fy0, col);
    }
    if (iy1 < fy1) {
        fill_rect(px, bw, bh, ix0, iy1, ix1 - ix0, fy1 - iy1, col);
    }
    for (int side = 0; side < 2; side++) {
        int sy0 = (side == 0) ? y0 : fy1;
        int sy1 = (side == 0) ? fy0 : y1;
        for (int py = sy0; py < sy1; py++) {
            double dist = fabs(((double)py + 0.5) - cy) - hh;
            if (dist >= 0.75) continue;
            uint32_t sa, sr, sg, sb;
            if (dist <= -0.75) {
                sa = full_sa; sr = full_sr; sg = full_sg; sb = full_sb;
            } else {
                double t = (0.75 - dist) / 1.5;
                uint8_t cov = (uint8_t)(t * 255.0 + 0.5);
                sa = ((uint32_t)col.a * (uint32_t)cov + 127u) / 255u;
                if (sa == 0) continue;
                sr = ((uint32_t)col.r * sa + 127u) / 255u;
                sg = ((uint32_t)col.g * sa + 127u) / 255u;
                sb = ((uint32_t)col.b * sa + 127u) / 255u;
            }
            uint32_t *row = px + py * bw;
            for (int pxi = ix0; pxi < ix1; pxi++) {
                blend_premul(&row[pxi], sa, sr, sg, sb);
            }
        }
    }

    /* 3. Analytical SDF + sqrt() ONLY on the 4 corner quadrants */
    fill_rounded_sdf_region(px, bw, bh, x0, y0, ix0, iy0,
                            cx, cy, hw, hh, r, col,
                            full_sa, full_sr, full_sg, full_sb);
    fill_rounded_sdf_region(px, bw, bh, ix1, y0, x1, iy0,
                            cx, cy, hw, hh, r, col,
                            full_sa, full_sr, full_sg, full_sb);
    fill_rounded_sdf_region(px, bw, bh, x0, iy1, ix0, y1,
                            cx, cy, hw, hh, r, col,
                            full_sa, full_sr, full_sg, full_sb);
    fill_rounded_sdf_region(px, bw, bh, ix1, iy1, x1, y1,
                            cx, cy, hw, hh, r, col,
                            full_sa, full_sr, full_sg, full_sb);
}

static void fill_circle(uint32_t *px, int bw, int bh,
                        double cx, double cy, double r, struct stb_color col) {
    fill_rounded_rect(px, bw, bh, cx - r, cy - r, r * 2.0, r * 2.0, r, col);
}

/* ---------- FreeType Font Discovery & Glyph Cache ---------- */

static const char *find_first_font(const char *override, const char *const *candidates) {
    if (override && override[0] != '\0' && access(override, R_OK) == 0) {
        return override;
    }
    for (int i = 0; candidates[i]; i++) {
        if (access(candidates[i], R_OK) == 0) {
            return candidates[i];
        }
    }
    return NULL;
}

static bool has_font_ext(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return false;
    const char *ext = name + len - 4;
    if (ext[0] != '.') return false;
    char c1 = (char)tolower((unsigned char)ext[1]);
    char c2 = (char)tolower((unsigned char)ext[2]);
    char c3 = (char)tolower((unsigned char)ext[3]);
    return (c1 == 't' && c2 == 't' && c3 == 'f') ||
           (c1 == 'o' && c2 == 't' && c3 == 'f');
}

static bool scan_font_dir_rec(const char *dir_path, int depth, int *scanned,
                              char *out, size_t cap) {
    if (!dir_path || depth > 4 || !out || cap == 0) return false;
    if (*scanned >= STB_MAX_FONT_SCAN_ENTRIES) return false;
    DIR *dir = opendir(dir_path);
    if (!dir) return false;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (++(*scanned) > STB_MAX_FONT_SCAN_ENTRIES) break;

#ifdef DT_REG
        if (ent->d_type == DT_REG) {
            if (!has_font_ext(ent->d_name)) continue;
            char child[512];
            int n = snprintf(child, sizeof(child), "%s/%s", dir_path, ent->d_name);
            if (n > 0 && (size_t)n < sizeof(child) && access(child, R_OK) == 0) {
                snprintf(out, cap, "%s", child);
                closedir(dir);
                return true;
            }
            continue;
        }
        if (ent->d_type == DT_LNK) {
            /* Never recurse into symlinked directories; allow font file symlinks */
            if (!has_font_ext(ent->d_name)) continue;
            char child[512];
            int n = snprintf(child, sizeof(child), "%s/%s", dir_path, ent->d_name);
            if (n > 0 && (size_t)n < sizeof(child)) {
                struct stat st;
                if (stat(child, &st) == 0 && S_ISREG(st.st_mode) && access(child, R_OK) == 0) {
                    snprintf(out, cap, "%s", child);
                    closedir(dir);
                    return true;
                }
            }
            continue;
        }
        if (ent->d_type != DT_DIR && ent->d_type != DT_UNKNOWN) {
            continue;
        }
#endif

        char child[512];
        int n = snprintf(child, sizeof(child), "%s/%s", dir_path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) continue;

        struct stat st;
        if (lstat(child, &st) != 0) continue;

        if (S_ISREG(st.st_mode)) {
            if (has_font_ext(ent->d_name) && access(child, R_OK) == 0) {
                snprintf(out, cap, "%s", child);
                closedir(dir);
                return true;
            }
        } else if (S_ISDIR(st.st_mode) && depth < 4) {
            if (scan_font_dir_rec(child, depth + 1, scanned, out, cap)) {
                closedir(dir);
                return true;
            }
        }
    }
    closedir(dir);
    return false;
}

static bool scan_font_dir(const char *dir_path, int depth, char *out, size_t cap) {
    int scanned = 0;
    return scan_font_dir_rec(dir_path, depth, &scanned, out, cap);
}

static bool find_home_font(const char *const *rel_candidates, bool allow_scan,
                           char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || home[0] == '\0') return false;

    char base[384];
    int bn = snprintf(base, sizeof(base), "%s/.local/share/fonts", home);
    if (bn < 0 || (size_t)bn >= sizeof(base)) return false;

    for (int i = 0; rel_candidates && rel_candidates[i]; i++) {
        char path[512];
        int pn = snprintf(path, sizeof(path), "%s/%s", base, rel_candidates[i]);
        if (pn > 0 && (size_t)pn < sizeof(path) && access(path, R_OK) == 0) {
            snprintf(out, cap, "%s", path);
            return true;
        }
    }
    if (allow_scan) {
        return scan_font_dir(base, 0, out, cap);
    }
    return false;
}

static void clear_glyph_cache(struct stb_renderer *r) {
    for (int i = 0; i < GLYPH_CACHE_CAP; i++) {
        free(r->cache[i].bitmap);
        r->cache[i].bitmap = NULL;
        r->cache[i].bitmap_cap = 0;
        r->cache[i].valid = false;
    }
}

static void ensure_font_size(struct stb_renderer *r, int px_size) {
    if (px_size < 8) px_size = 8;
    if (px_size > 128) px_size = 128;
    if (r->cur_px_size == px_size) return;

    r->cur_px_size = px_size;

    if (r->face_reg) {
        FT_Set_Pixel_Sizes(r->face_reg, 0, (FT_UInt)px_size);
        r->ascender = (int)(r->face_reg->size->metrics.ascender >> 6);
        r->descender = (int)(r->face_reg->size->metrics.descender >> 6);
    }
    if (r->face_bold) {
        FT_Set_Pixel_Sizes(r->face_bold, 0, (FT_UInt)px_size);
    }
}

struct stb_renderer *stb_renderer_create(const struct stb_config *cfg) {
    struct stb_renderer *r = calloc(1, sizeof(*r));
    if (!r) return NULL;

    if (FT_Init_FreeType(&r->ft) != 0) {
        stb_log(STB_LOG_ERROR, "FT_Init_FreeType failed");
        free(r);
        return NULL;
    }

    static const char *const REG_FONTS[] = {
        /* Arch Linux */
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/TTF/Inter-Regular.ttf",
        "/usr/share/fonts/inter/Inter-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        /* Debian / Ubuntu */
        "/usr/share/fonts/truetype/inter/Inter-Regular.ttf",
        "/usr/share/fonts/opentype/inter/Inter-Regular.otf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
        /* Fedora / RHEL */
        "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/google-noto-vf/NotoSans[wght].ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf",
        "/usr/share/fonts/inter/Inter-Regular.otf",
        NULL
    };
    static const char *const BOLD_FONTS[] = {
        /* Arch Linux */
        "/usr/share/fonts/TTF/Inter-SemiBold.ttf",
        "/usr/share/fonts/TTF/Inter-Bold.ttf",
        "/usr/share/fonts/inter/Inter-SemiBold.ttf",
        "/usr/share/fonts/inter/Inter-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        /* Debian / Ubuntu */
        "/usr/share/fonts/truetype/inter/Inter-SemiBold.ttf",
        "/usr/share/fonts/truetype/inter/Inter-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation2/LiberationSans-Bold.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        /* Fedora / RHEL */
        "/usr/share/fonts/google-noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
        "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Bold.ttf",
        NULL
    };
    static const char *const HOME_REG_FONTS[] = {
        "Inter-Regular.ttf",
        "Inter-Regular.otf",
        "NotoSans-Regular.ttf",
        "DejaVuSans.ttf",
        "LiberationSans-Regular.ttf",
        NULL
    };
    static const char *const HOME_BOLD_FONTS[] = {
        "Inter-SemiBold.ttf",
        "Inter-Bold.ttf",
        "NotoSans-Bold.ttf",
        "DejaVuSans-Bold.ttf",
        "LiberationSans-Bold.ttf",
        NULL
    };

    char reg_fallback[512] = { 0 };
    char bold_fallback[512] = { 0 };
    const char *reg_path = find_first_font(cfg ? cfg->font_path : NULL, REG_FONTS);
    if (!reg_path && find_home_font(HOME_REG_FONTS, true, reg_fallback, sizeof(reg_fallback))) {
        reg_path = reg_fallback;
    }
    if (!reg_path && scan_font_dir("/usr/share/fonts", 0, reg_fallback, sizeof(reg_fallback))) {
        reg_path = reg_fallback;
    }

    const char *bold_path = find_first_font(cfg ? cfg->font_bold_path : NULL, BOLD_FONTS);
    if (!bold_path && find_home_font(HOME_BOLD_FONTS, false, bold_fallback, sizeof(bold_fallback))) {
        bold_path = bold_fallback;
    }

    if (!reg_path || FT_New_Face(r->ft, reg_path, 0, &r->face_reg) != 0) {
        stb_log(STB_LOG_ERROR, "failed to load font '%s'", reg_path ? reg_path : "(none)");
        FT_Done_FreeType(r->ft);
        free(r);
        return NULL;
    }
    if (bold_path && FT_New_Face(r->ft, bold_path, 0, &r->face_bold) != 0) {
        r->face_bold = NULL;
    }

    stb_log(STB_LOG_INFO, "loaded fonts: reg=%s bold=%s",
            reg_path, (r->face_bold && bold_path) ? bold_path : reg_path);
    ensure_font_size(r, cfg ? cfg->font_size : 13);
    return r;
}

void stb_renderer_destroy(struct stb_renderer *r) {
    if (!r) return;
    clear_glyph_cache(r);
    if (r->face_bold) FT_Done_Face(r->face_bold);
    if (r->face_reg) FT_Done_Face(r->face_reg);
    if (r->ft) FT_Done_FreeType(r->ft);
    free(r);
}

static uint32_t utf8_next(const char **sp) {
    const unsigned char *s = (const unsigned char *)*sp;
    if (*s == 0) return 0;
    uint32_t cp;
    if (s[0] < 0x80u) {
        cp = s[0];
        *sp += 1;
    } else if ((s[0] & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(s[0] & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
        *sp += 2;
    } else if ((s[0] & 0xF0u) == 0xE0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(s[0] & 0x0Fu) << 12) | ((uint32_t)(s[1] & 0x3Fu) << 6) |
             (uint32_t)(s[2] & 0x3Fu);
        *sp += 3;
    } else if ((s[0] & 0xF8u) == 0xF0u && (s[1] & 0xC0u) == 0x80u &&
               (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(s[0] & 0x07u) << 18) | ((uint32_t)(s[1] & 0x3Fu) << 12) |
             ((uint32_t)(s[2] & 0x3Fu) << 6) | (uint32_t)(s[3] & 0x3Fu);
        *sp += 4;
    } else {
        cp = '?';
        *sp += 1;
    }
    return cp;
}

static const struct cached_glyph *get_glyph(struct stb_renderer *r, uint32_t cp, bool bold) {
    int px_size = r->cur_px_size;
    uint32_t h = (cp * 2654435761u) ^ ((uint32_t)px_size * 2246822519u) ^
                 (bold ? 0x9E3779B9u : 0u);
    uint32_t base = (h >> 23) & (GLYPH_CACHE_CAP - 1u);
    struct cached_glyph *empty = NULL;

    for (uint32_t i = 0; i < GLYPH_PROBE_LEN; i++) {
        struct cached_glyph *cand = &r->cache[(base + i) & (GLYPH_CACHE_CAP - 1u)];
        if (cand->valid) {
            if (cand->codepoint == cp && cand->px_size == px_size && cand->bold == bold) {
                return cand;
            }
        } else if (!empty) {
            empty = cand;
        }
    }

    struct cached_glyph *g = empty;
    if (!g) {
        uint32_t victim = (r->evict_cursor++) & (GLYPH_PROBE_LEN - 1u);
        g = &r->cache[(base + victim) & (GLYPH_CACHE_CAP - 1u)];
    }

    FT_Face face = (bold && r->face_bold) ? r->face_bold : r->face_reg;
    if (!face) return NULL;

    if (FT_Load_Char(face, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT | FT_LOAD_NO_BITMAP) != 0) {
        return NULL;
    }

    FT_GlyphSlot gs = face->glyph;
    int gw = (int)gs->bitmap.width;
    int gh = (int)gs->bitmap.rows;

    if (gw > 0 && gh > 0) {
        if (gs->bitmap.pixel_mode != FT_PIXEL_MODE_GRAY ||
            !gs->bitmap.buffer ||
            (size_t)abs(gs->bitmap.pitch) < (size_t)gw) {
            return NULL;
        }
    }

    if (gw > 0 && gh > 0) {
        size_t need = (size_t)gw * (size_t)gh;
        if (need > g->bitmap_cap) {
            uint8_t *nb = realloc(g->bitmap, need);
            if (!nb) {
                g->valid = false;
                return NULL;
            }
            g->bitmap = nb;
            g->bitmap_cap = need;
        }
        size_t pitch = (size_t)abs(gs->bitmap.pitch);
        for (int row = 0; row < gh; row++) {
            memcpy(g->bitmap + (size_t)row * (size_t)gw,
                   gs->bitmap.buffer + (size_t)row * pitch,
                   (size_t)gw);
        }
    }

    g->codepoint = cp;
    g->px_size = px_size;
    g->bold = bold;
    g->valid = true;
    g->width = gw;
    g->rows = gh;
    g->left = gs->bitmap_left;
    g->top = gs->bitmap_top;
    g->advance_x = (int)(gs->advance.x >> 6);
    return g;
}

static int measure_text(struct stb_renderer *r, const char *str, bool bold) {
    if (!str || !*str) return 0;
    int w = 0;
    const char *p = str;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        const struct cached_glyph *g = get_glyph(r, cp, bold);
        if (g) w += g->advance_x;
    }
    return w;
}

static int draw_text(struct stb_renderer *r, uint32_t *px, int bw, int bh,
                     int x, int baseline_y, const char *str, bool bold,
                     struct stb_color col, int max_x) {
    if (!str || !*str) return x;
    int pen_x = x;
    const char *p = str;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        const struct cached_glyph *g = get_glyph(r, cp, bold);
        if (!g) continue;
        if (max_x > 0 && pen_x + g->advance_x > max_x) break;

        if (g->bitmap) {
            int gx0 = pen_x + g->left;
            int gy0 = baseline_y - g->top;
            for (int row = 0; row < g->rows; row++) {
                int py = gy0 + row;
                if (py < 0 || py >= bh) continue;
                uint32_t *drow = px + py * bw;
                const uint8_t *srow = g->bitmap + (size_t)row * (size_t)g->width;
                for (int col_i = 0; col_i < g->width; col_i++) {
                    int pxi = gx0 + col_i;
                    if (pxi < 0 || pxi >= bw) continue;
                    uint8_t cov = srow[col_i];
                    if (cov > 0) blend_pixel(&drow[pxi], col, cov);
                }
            }
        }
        pen_x += g->advance_x;
    }
    return pen_x;
}

/* ---------- Helper Formatters & Micro Icons ---------- */

static void format_app_name(const char *app_id, char *out, size_t cap) {
    if (!app_id || app_id[0] == '\0') {
        snprintf(out, cap, "wls-wm");
        return;
    }
    /* Strip reverse-DNS prefix like "org.mozilla.firefox" -> "Firefox" */
    const char *last_dot = strrchr(app_id, '.');
    const char *base = (last_dot && last_dot[1] != '\0') ? (last_dot + 1) : app_id;
    snprintf(out, cap, "%s", base);
    if (out[0] != '\0') {
        out[0] = (char)toupper((unsigned char)out[0]);
    }
}

static void truncate_text_to_width(struct stb_renderer *r, const char *src, bool bold,
                                   int max_w, char *out, size_t cap) {
    if (!src || max_w <= 16) {
        out[0] = '\0';
        return;
    }
    if (measure_text(r, src, bold) <= max_w) {
        snprintf(out, cap, "%s", src);
        return;
    }
    int ell_w = measure_text(r, "...", bold);
    int target = max_w - ell_w;
    if (target <= 0) {
        out[0] = '\0';
        return;
    }
    size_t pos = 0;
    int w = 0;
    const char *p = src;
    while (*p && pos + 5 < cap) {
        const char *prev = p;
        uint32_t cp = utf8_next(&p);
        const struct cached_glyph *g = get_glyph(r, cp, bold);
        int adv = g ? g->advance_x : 0;
        if (w + adv > target) break;
        size_t bytes = (size_t)(p - prev);
        if (pos + bytes + 4 >= cap) break;
        memcpy(out + pos, prev, bytes);
        pos += bytes;
        w += adv;
    }
    memcpy(out + pos, "...", 4);
}

static void add_hitbox(struct stb_hitbox *hits, int *cnt, double scale,
                       enum stb_hit_kind kind, int idx, int px0, int px1) {
    if (!hits || !cnt || *cnt >= STB_MAX_HITBOXES) return;
    hits[*cnt] = (struct stb_hitbox){
        .kind = kind,
        .index = idx,
        .x0 = (int)llround((double)px0 / scale),
        .x1 = (int)llround((double)px1 / scale),
        .px0 = px0,
        .px1 = px1,
    };
    (*cnt)++;
}

static void draw_brand_glyph(uint32_t *px, int bw, int bh,
                             double x, double cy, double sc, struct stb_color col) {
    /* Minimalist geometric macOS-calm twin-column scroll mark */
    double h = 11.0 * sc;
    double y = cy - h * 0.5;
    fill_rounded_rect(px, bw, bh, x, y, 5.0 * sc, h, 2.0 * sc, col);
    struct stb_color dim = col;
    dim.a = (uint8_t)((unsigned)col.a * 65u / 100u);
    fill_rounded_rect(px, bw, bh, x + 7.0 * sc, y + 1.5 * sc, 5.0 * sc, h - 3.0 * sc, 2.0 * sc, dim);
}

static void draw_battery_icon(uint32_t *px, int bw, int bh,
                              double x, double cy, double sc,
                              int pct, enum stb_bat_state state,
                              struct stb_color bg, struct stb_color fg, struct stb_color acc) {
    double w = 18.0 * sc;
    double h = 9.5 * sc;
    double y = cy - h * 0.5;
    struct stb_color outline = fg;
    outline.a = 160;
    fill_rounded_rect(px, bw, bh, x, y, w, h, 2.2 * sc, outline);
    /* Hollow interior derived from bar background color (light & dark theme safe) */
    struct stb_color cut = { bg.r, bg.g, bg.b, 255 };
    fill_rounded_rect(px, bw, bh, x + 1.4 * sc, y + 1.4 * sc, w - 2.8 * sc, h - 2.8 * sc, 1.2 * sc, cut);
    /* Battery terminal nub */
    fill_rounded_rect(px, bw, bh, x + w + 0.8 * sc, cy - 2.0 * sc, 1.8 * sc, 4.0 * sc, 0.8 * sc, outline);
    /* Charge fill */
    int clamped = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
    double fill_w = (w - 4.4 * sc) * ((double)clamped / 100.0);
    if (fill_w > 1.0) {
        bool light_bg = stb_color_is_light(bg);
        struct stb_color fill_c = fg;
        if (state == STB_BAT_CHARGING) {
            fill_c = light_bg
                ? (struct stb_color){ 22, 148, 72, 255 }
                : (struct stb_color){ 90, 224, 140, 255 };
        } else if (state == STB_BAT_ON_AC) {
            fill_c = acc;
        } else if (clamped <= 15) {
            fill_c = light_bg
                ? (struct stb_color){ 208, 38, 38, 255 }
                : (struct stb_color){ 255, 95, 90, 255 };
        } else if (clamped <= 30) {
            fill_c = light_bg
                ? (struct stb_color){ 192, 112, 0, 255 }
                : (struct stb_color){ 255, 198, 88, 255 };
        }
        fill_rounded_rect(px, bw, bh, x + 2.2 * sc, y + 2.2 * sc, fill_w, h - 4.4 * sc, 1.0 * sc, fill_c);
    }
}

static void draw_sun_icon(uint32_t *px, int bw, int bh,
                          double cx, double cy, double sc, struct stb_color col) {
    /* Crisp minimalist macOS-style sun: center disc + 8 radial rays */
    fill_circle(px, bw, bh, cx, cy, 2.5 * sc, col);
    struct stb_color ray_c = col;
    ray_c.a = (uint8_t)((unsigned)col.a * 85u / 100u);
    static const double cos8[8] = {
        1.0, 0.70710678, 0.0, -0.70710678, -1.0, -0.70710678, 0.0, 0.70710678
    };
    static const double sin8[8] = {
        0.0, 0.70710678, 1.0, 0.70710678, 0.0, -0.70710678, -1.0, -0.70710678
    };
    double rad = 4.8 * sc;
    double dot_r = 0.85 * sc;
    for (int i = 0; i < 8; i++) {
        fill_circle(px, bw, bh, cx + cos8[i] * rad, cy + sin8[i] * rad, dot_r, ray_c);
    }
}

static struct stb_color cpu_tier_color(int tier, bool light_bg) {
    if (light_bg) {
        switch (tier) {
        case 3:  return (struct stb_color){ 196, 32, 32, 255 };   /* 75-100%: deep crimson */
        case 2:  return (struct stb_color){ 180, 102, 0, 255 };   /* 50-74%:  deep amber */
        case 1:  return (struct stb_color){ 22, 140, 68, 245 };   /* 25-49%:  forest green */
        default: return (struct stb_color){ 108, 118, 136, 220 }; /* 0-24%:   slate gray */
        }
    }
    switch (tier) {
    case 3:  return (struct stb_color){ 255, 98, 92, 255 };   /* 75-100%: coral red */
    case 2:  return (struct stb_color){ 255, 198, 88, 245 };  /* 50-74%:  warm amber */
    case 1:  return (struct stb_color){ 90, 224, 140, 235 };  /* 25-49%:  soft green */
    default: return (struct stb_color){ 148, 160, 180, 220 }; /* 0-24%:   muted gray */
    }
}

static void draw_cpu_bars(uint32_t *px, int bw, int bh,
                          double x, double cy, double sc, int tier,
                          struct stb_color fg, bool light_bg) {
    if (tier < 0) tier = 0;
    if (tier > 3) tier = 3;
    const double bar_w = 2.8 * sc;
    const double bar_gap = 1.8 * sc;
    const double base_y = cy + 5.5 * sc;
    const double heights[4] = { 4.5, 7.0, 9.5, 12.0 };
    struct stb_color active_c = cpu_tier_color(tier, light_bg);
    struct stb_color idle_c = { fg.r, fg.g, fg.b, 38 };
    for (int i = 0; i < 4; i++) {
        double h = heights[i] * sc;
        double bx = x + (double)i * (bar_w + bar_gap);
        double by = base_y - h;
        fill_rounded_rect(px, bw, bh, bx, by, bar_w, h, 1.0 * sc,
                          (i <= tier) ? active_c : idle_c);
    }
}

static void format_output_indicator(const struct stb_wm_state *wm, char *out, size_t cap) {
    if (!wm || !out || cap == 0) return;
    out[0] = '\0';
    char sc_buf[16] = { 0 };
    if (wm->output_scale_100 > 0) {
        if (wm->output_scale_100 % 100 == 0) {
            snprintf(sc_buf, sizeof(sc_buf), "%dx", wm->output_scale_100 / 100);
        } else if (wm->output_scale_100 % 10 == 0) {
            snprintf(sc_buf, sizeof(sc_buf), "%.1fx", (double)wm->output_scale_100 / 100.0);
        } else {
            snprintf(sc_buf, sizeof(sc_buf), "%.2fx", (double)wm->output_scale_100 / 100.0);
        }
    }
    if (wm->output_name[0] != '\0' && sc_buf[0] != '\0') {
        snprintf(out, cap, "%s %s", wm->output_name, sc_buf);
    } else if (wm->output_name[0] != '\0') {
        snprintf(out, cap, "%s", wm->output_name);
    } else if (wm->output_width > 0 && wm->output_height > 0 && sc_buf[0] != '\0') {
        snprintf(out, cap, "%dx%d %s", wm->output_width, wm->output_height, sc_buf);
    } else if (sc_buf[0] != '\0') {
        snprintf(out, cap, "%s", sc_buf);
    }
}

/* ---------- Main Bar Composition ---------- */

void stb_format_clock(const struct stb_config *cfg, bool show_seconds, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    buf[0] = '\0';
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    size_t n = 0;
    if (show_seconds) {
        char fmt_buf[80];
        stb_splice_clock_seconds(cfg ? cfg->clock_format : NULL, fmt_buf, sizeof(fmt_buf));
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
        n = strftime(buf, cap, fmt_buf, &tm_now);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    } else if (cfg && cfg->clock_format[0] != '\0') {
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
        n = strftime(buf, cap, cfg->clock_format, &tm_now);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    }
    if (n == 0) {
        n = strftime(buf, cap, show_seconds ? "%a %b %e  %H:%M:%S" : "%a %b %e  %H:%M", &tm_now);
        if (n == 0) buf[0] = '\0';
    }
}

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
                             struct stb_hitbox *out_hits, int *out_hit_count) {
    if (!r || !pixels || phys_w <= 0 || phys_h <= 0 || !cfg) return;
    if (!isfinite(scale) || scale <= 0.0) scale = 1.0;
    if (zones == 0u) zones = STB_ZONE_ALL;
    bool draw_full = (zones == STB_ZONE_ALL);
    if (draw_full && out_hit_count) *out_hit_count = 0;
    if (out_right_x0) *out_right_x0 = phys_w;

    int px_font = (int)llround((double)cfg->font_size * scale);
    ensure_font_size(r, px_font);

    /* Measure center clock early so partial center-zone clears never clip wider digits */
    char clock_buf[64] = { 0 };
    const char *clock_txt = clock_str;
    if (!clock_txt) {
        stb_format_clock(cfg, cfg->clock_seconds, clock_buf, sizeof(clock_buf));
        clock_txt = clock_buf;
    }
    int clock_tw = measure_text(r, clock_txt, true);
    int clock_pad = (int)llround(10.0 * scale);
    int clock_x0 = (phys_w - clock_tw) / 2 - clock_pad;
    int clock_x1 = (phys_w + clock_tw) / 2 + clock_pad;

    /* 1. Clear only the dirty horizontal strip (or full bar on full repaint) + hairline */
    uint32_t bg_u32 = pack_premul(cfg->bg_color.r, cfg->bg_color.g, cfg->bg_color.b, cfg->bg_color.a);
    int cx0 = draw_full ? 0 : clear_x0;
    int cx1 = draw_full ? phys_w : clear_x1;
    if (!draw_full && zones == STB_ZONE_CENTER) {
        if (clock_x0 - 2 < cx0) cx0 = clock_x0 - 2;
        if (clock_x1 + 2 > cx1) cx1 = clock_x1 + 2;
    }
    if (cx0 < 0) cx0 = 0;
    if (cx1 > phys_w) cx1 = phys_w;
    if (cx0 == 0 && cx1 == phys_w) {
        size_t total = (size_t)phys_w * (size_t)phys_h;
        for (size_t i = 0; i < total; i++) {
            pixels[i] = bg_u32;
        }
        fill_rect(pixels, phys_w, phys_h, 0, phys_h - 1, phys_w, 1, cfg->border_color);
    } else if (cx1 > cx0) {
        for (int y = 0; y < phys_h; y++) {
            uint32_t *row = pixels + (size_t)y * (size_t)phys_w;
            for (int x = cx0; x < cx1; x++) {
                row[x] = bg_u32;
            }
        }
        fill_rect(pixels, phys_w, phys_h, cx0, phys_h - 1, cx1 - cx0, 1, cfg->border_color);
    }

    int baseline = (phys_h + r->ascender + r->descender) / 2;
    double cy = (double)phys_h * 0.5;
    double pill_pad_y = 3.0 * scale;
    double pill_h = (double)phys_h - 2.0 * pill_pad_y;
    double pill_r = 5.0 * scale;
    int pad_edge = (int)llround(10.0 * scale);
    int gap = (int)llround(10.0 * scale);

    /* 2. CENTER ZONE: Calm macOS Date & Clock */
    if (zones & STB_ZONE_CENTER) {
        int clock_hit_idx = (draw_full && out_hit_count) ? *out_hit_count : 0;
        if (hover_idx >= 0 && hover_idx == clock_hit_idx) {
            fill_rounded_rect(pixels, phys_w, phys_h,
                              clock_x0, pill_pad_y, clock_x1 - clock_x0, pill_h,
                              pill_r, cfg->hover_color);
        }
        draw_text(r, pixels, phys_w, phys_h, (phys_w - clock_tw) / 2, baseline,
                  clock_txt, true, cfg->fg_color, phys_w);
    }
    if (draw_full) {
        add_hitbox(out_hits, out_hit_count, scale, STB_HIT_CLOCK, 0, clock_x0, clock_x1);
    } else if ((zones & STB_ZONE_CENTER) && out_hits && out_hit_count &&
               *out_hit_count > 0 && out_hits[0].kind == STB_HIT_CLOCK) {
        out_hits[0].px0 = clock_x0;
        out_hits[0].px1 = clock_x1;
        out_hits[0].x0 = (int)llround((double)clock_x0 / scale);
        out_hits[0].x1 = (int)llround((double)clock_x1 / scale);
    }

    /* 3. LEFT ZONE: Brand glyph + macOS Active App Name + Workspace Pills + Window Title */
    bool light_bg = stb_color_is_light(cfg->bg_color);
    bool wm_conn = (wm && wm->connected);
    bool ipc_live = (wm_conn && !wm->standalone);
    bool multi_out = (wm_conn && wm->output_len > 1);
    bool focused_out = (!wm_conn || !wm->output_unfocused);
    if (!(zones & STB_ZONE_LEFT)) goto right_zone;
    int lx = pad_edge;

    /* 3a. Brand mark (click = Scale Overview, right-click = Hotkeys when connected to wls-wm IPC) */
    int brand_w = (int)llround(26.0 * scale);
    int brand_hit = out_hit_count ? *out_hit_count : -1;
    if (ipc_live && ((hover_idx >= 0 && hover_idx == brand_hit) || wm->overview)) {
        struct stb_color hc = wm->overview ? cfg->accent_color : cfg->hover_color;
        if (wm->overview) hc.a = 48;
        fill_rounded_rect(pixels, phys_w, phys_h, lx, pill_pad_y, brand_w, pill_h, pill_r, hc);
    }
    struct stb_color brand_col = cfg->fg_color;
    if (ipc_live && wm->overview) brand_col = cfg->accent_color;
    else if (multi_out && focused_out) brand_col = cfg->accent_color;
    else if (multi_out && !focused_out) brand_col = cfg->muted_color;
    draw_brand_glyph(pixels, phys_w, phys_h, lx + 7.0 * scale, cy, scale, brand_col);
    if (wm_conn && wm->has_urgent) {
        struct stb_color urg_dot = light_bg
            ? (struct stb_color){ 214, 88, 0, 245 }
            : (struct stb_color){ 255, 152, 72, 240 };
        fill_circle(pixels, phys_w, phys_h,
                    (double)(lx + brand_w) - 4.5 * scale, pill_pad_y + 4.5 * scale,
                    2.5 * scale, urg_dot);
    }
    if (ipc_live) {
        add_hitbox(out_hits, out_hit_count, scale, STB_HIT_BRAND, 0, lx, lx + brand_w);
    }
    lx += brand_w + (int)llround(6.0 * scale);

    /* 3b. Active App Name (bold, macOS style; clickable only under wls-wm IPC) */
    if (wm_conn) {
        char app_name[96];
        format_app_name(wm->has_focused ? wm->focused_app : NULL, app_name, sizeof(app_name));
        int app_tw = measure_text(r, app_name, true);
        int app_pad = (int)llround(8.0 * scale);
        int title_hit = out_hit_count ? *out_hit_count : -1;
        if (lx + app_tw + app_pad * 2 < clock_x0 - gap) {
            if (ipc_live && hover_idx >= 0 && hover_idx == title_hit) {
                fill_rounded_rect(pixels, phys_w, phys_h,
                                  lx, pill_pad_y, app_tw + app_pad * 2, pill_h,
                                  pill_r, cfg->hover_color);
            }
            draw_text(r, pixels, phys_w, phys_h, lx + app_pad, baseline,
                      app_name, true, (multi_out && !focused_out) ? cfg->muted_color : cfg->fg_color,
                      clock_x0 - gap);
            if (ipc_live) {
                add_hitbox(out_hits, out_hit_count, scale, STB_HIT_TITLE, 0, lx, lx + app_tw + app_pad * 2);
            }
            lx += app_tw + app_pad * 2 + (int)llround(6.0 * scale);
        }
    }

    /* 3c. Compact clickable Workspace + Strip Column Pills (sliding 8-pill window around active) */
    if (wm && wm->connected && cfg->show_workspaces && wm->ws_len > 0) {
        int ws_start = 0;
        int ws_end = wm->ws_len;
        if (wm->ws_len > 8) {
            int active_pos = 0;
            for (int i = 0; i < wm->ws_len; i++) {
                if (wm->workspaces[i].active) { active_pos = i; break; }
            }
            ws_start = active_pos - 3;
            if (ws_start < 0) ws_start = 0;
            if (ws_start + 8 > wm->ws_len) ws_start = wm->ws_len - 8;
            ws_end = ws_start + 8;
        }
        for (int i = ws_start; i < ws_end; i++) {
            const struct stb_workspace_info *wsi = &wm->workspaces[i];
            /* Skip trailing empty inactive workspace if there's only 1 occupied */
            if (!wsi->active && wsi->columns == 0 && i == wm->ws_len - 1 && wm->ws_len > 1) {
                continue;
            }
            char num[12];
            snprintf(num, sizeof(num), "%d", wsi->index + 1);
            int nw = measure_text(r, num, wsi->active);
            int cols_shown = wsi->columns > 5 ? 5 : wsi->columns;
            int dots_w = (wsi->active && cols_shown > 0)
                ? (int)llround((double)cols_shown * 6.0 * scale + 4.0 * scale)
                : 0;
            int pw = nw + dots_w + (int)llround(14.0 * scale);
            if (lx + pw >= clock_x0 - gap) break;

            int ws_hit = out_hit_count ? *out_hit_count : -1;
            if (wsi->active) {
                struct stb_color pill_c = (multi_out && focused_out)
                    ? (struct stb_color){ cfg->accent_color.r, cfg->accent_color.g, cfg->accent_color.b, 42 }
                    : (struct stb_color){ cfg->fg_color.r, cfg->fg_color.g, cfg->fg_color.b,
                                          (multi_out && !focused_out) ? 20 : 28 };
                fill_rounded_rect(pixels, phys_w, phys_h, lx, pill_pad_y, pw, pill_h, pill_r, pill_c);
            } else if (wsi->urgent) {
                struct stb_color urg_c = light_bg
                    ? (struct stb_color){ 214, 98, 0, 38 }
                    : (struct stb_color){ 255, 168, 76, 42 };
                fill_rounded_rect(pixels, phys_w, phys_h, lx, pill_pad_y, pw, pill_h, pill_r, urg_c);
            } else if (hover_idx >= 0 && hover_idx == ws_hit) {
                fill_rounded_rect(pixels, phys_w, phys_h, lx, pill_pad_y, pw, pill_h, pill_r, cfg->hover_color);
            }

            int tx = lx + (int)llround(7.0 * scale);
            struct stb_color urg_fg = light_bg
                ? (struct stb_color){ 180, 72, 0, 255 }
                : (struct stb_color){ 255, 184, 96, 255 };
            struct stb_color ws_fg = wsi->active
                ? ((multi_out && focused_out) ? cfg->accent_color
                   : ((multi_out && !focused_out) ? cfg->muted_color : cfg->fg_color))
                : (wsi->urgent ? urg_fg : cfg->muted_color);
            draw_text(r, pixels, phys_w, phys_h, tx, baseline, num, wsi->active, ws_fg, lx + pw);
            if (wsi->urgent && !wsi->active) {
                struct stb_color urg_dot = light_bg
                    ? (struct stb_color){ 214, 88, 0, 245 }
                    : (struct stb_color){ 255, 152, 72, 240 };
                fill_circle(pixels, phys_w, phys_h,
                            (double)(lx + pw) - 4.0 * scale, pill_pad_y + 4.5 * scale,
                            2.0 * scale, urg_dot);
            }

            /* Tiny column dots inside active workspace pill (niri strip preview) */
            if (wsi->active && cols_shown > 0) {
                double dx = (double)(tx + nw) + 7.0 * scale;
                for (int c = 0; c < cols_shown; c++) {
                    bool is_foc = (c == wsi->focused_column);
                    struct stb_color dc = is_foc ? cfg->accent_color : cfg->muted_color;
                    if (!is_foc) dc.a = 150;
                    fill_circle(pixels, phys_w, phys_h, dx, cy, (is_foc ? 2.2 : 1.6) * scale, dc);
                    dx += 6.0 * scale;
                }
            }

            add_hitbox(out_hits, out_hit_count, scale, STB_HIT_WORKSPACE, wsi->index, lx, lx + pw);
            lx += pw + (int)llround(4.0 * scale);
        }
        lx += (int)llround(6.0 * scale);
    }

    /* 3d. Subtle Window Title (truncated gracefully before center clock) */
    if (cfg->show_title && wm && wm->connected && wm->has_focused && wm->focused_title[0] != '\0') {
        int avail = clock_x0 - gap - lx;
        if (avail > (int)llround(60.0 * scale)) {
            char trunc[192];
            truncate_text_to_width(r, wm->focused_title, false, avail, trunc, sizeof(trunc));
            if (trunc[0] != '\0') {
                draw_text(r, pixels, phys_w, phys_h, lx, baseline, trunc, false,
                          cfg->muted_color, clock_x0 - gap);
            }
        }
    }

    /* 4. RIGHT ZONE: macOS Menu Bar Status Gadgets (priority-budgeted, drawn right-to-left) */
right_zone:
    if (!(zones & STB_ZONE_RIGHT)) return;
    int rx = phys_w - pad_edge;
    int min_rx = clock_x1 + gap;
    int sm_gap = (int)llround(6.0 * scale);
    /* When repainting only the right zone, preserve existing left/center hitboxes and rebuild right ones */
    if (!draw_full && out_hits && out_hit_count) {
        int keep = 0;
        for (int i = 0; i < *out_hit_count; i++) {
            enum stb_hit_kind k = out_hits[i].kind;
            if (k == STB_HIT_CLOCK || k == STB_HIT_BRAND ||
                k == STB_HIT_TITLE || k == STB_HIT_WORKSPACE) {
                if (keep != i) out_hits[keep] = out_hits[i];
                keep++;
            }
        }
        *out_hit_count = keep;
    }

    /* Pass 1: Prepare & measure all active right-zone items */
    char bstr[40] = { 0 };
    int bat_icon_w = (int)llround(24.0 * scale);
    int bat_pad = (int)llround(6.0 * scale);
    int bat_w = 0;
    if (cfg->show_battery && sys && sys->has_battery) {
        stb_format_battery(sys, bat_detailed, bstr, sizeof(bstr));
        bat_w = bat_icon_w + measure_text(r, bstr, false) + bat_pad * 2;
    }

    char vstr[24] = { 0 };
    int vol_pad = (int)llround(7.0 * scale);
    int vol_w = 0;
    if (cfg->show_volume && sys && sys->has_volume) {
        if (sys->vol_muted) snprintf(vstr, sizeof(vstr), "Mute");
        else snprintf(vstr, sizeof(vstr), "Vol %d%%", sys->vol_pct);
        vol_w = measure_text(r, vstr, false) + vol_pad * 2;
    }

    static const char *const mic_str = "Mic Off";
    int mic_pad = (int)llround(7.0 * scale);
    int mic_w = 0;
    if (cfg->show_mic && sys && sys->has_mic && sys->mic_muted) {
        mic_w = measure_text(r, mic_str, true) + mic_pad * 2;
    }

    char brstr[16] = { 0 };
    int bri_icon_w = (int)llround(15.0 * scale);
    int bri_pad = (int)llround(6.0 * scale);
    int bri_w = 0;
    if (cfg->show_brightness && sys && sys->has_brightness) {
        snprintf(brstr, sizeof(brstr), "%d%%", sys->brightness_pct);
        bri_w = bri_icon_w + measure_text(r, brstr, false) + bri_pad * 2;
    }

    const char *nstr = NULL;
    bool net_online = false;
    int net_dot_w = (int)llround(10.0 * scale);
    int net_pad = cfg->on_click_wifi ? (int)llround(6.0 * scale) : 0;
    int net_gap = cfg->on_click_wifi ? sm_gap : gap;
    int net_w = 0;
    if (cfg->show_net && sys) {
        if (sys->net_up) {
            if (sys->net_wifi) {
                nstr = sys->vpn_up ? "Wi-Fi \xC2\xB7 VPN" : "Wi-Fi";
            } else {
                nstr = sys->vpn_up ? "Eth \xC2\xB7 VPN" : "Eth";
            }
        } else {
            nstr = sys->vpn_up ? "VPN" : "Offline";
        }
        net_online = sys->net_up || sys->vpn_up;
        net_w = net_dot_w + measure_text(r, nstr, false) + net_pad * 2;
    }

    char rstr[32] = { 0 };
    int ram_pad = cfg->on_click_ram ? (int)llround(6.0 * scale) : 0;
    int ram_gap = cfg->on_click_ram ? sm_gap : gap;
    int ram_w = 0;
    if (cfg->show_ram && sys && sys->ram_total_gb > 0.1) {
        snprintf(rstr, sizeof(rstr), "RAM %.1fG", sys->ram_used_gb);
        ram_w = measure_text(r, rstr, false) + ram_pad * 2;
    }

    char cstr[24] = { 0 };
    int cpu_tw = 0;
    int cpu_bars_w = (int)llround(18.0 * scale);
    int cpu_bars_gap = (int)llround(5.0 * scale);
    int cpu_pad = (int)llround(6.0 * scale);
    int cpu_w = 0;
    if (cfg->show_cpu && sys) {
        if (show_cpu_pct) snprintf(cstr, sizeof(cstr), "CPU %d%%", sys->cpu_pct);
        else snprintf(cstr, sizeof(cstr), "CPU");
        cpu_tw = measure_text(r, cstr, false);
        cpu_w = cpu_tw + cpu_bars_gap + cpu_bars_w + cpu_pad * 2;
    }

    char out_str[64] = { 0 };
    int out_pad = (int)llround(6.0 * scale);
    int out_w = 0;
    if (cfg->show_output && wm && wm->connected && wm->has_output_info) {
        format_output_indicator(wm, out_str, sizeof(out_str));
        if (out_str[0] != '\0') {
            out_w = measure_text(r, out_str, false) + out_pad * 2;
        }
    }

    int st_pad = (int)llround(7.0 * scale);
    int st_w = 0;
    if (sys && sys->status_text[0] != '\0') {
        st_w = measure_text(r, sys->status_text, false) + st_pad * 2;
    }

    int kb_pad = (int)llround(6.0 * scale);
    int kb_w = 0;
    if (cfg->show_kb_layout && wm && wm->connected && wm->kb_layout[0] != '\0') {
        kb_w = measure_text(r, wm->kb_layout, false) + kb_pad * 2;
    }

    char sp_str[24] = { 0 };
    int sp_pad = (int)llround(7.0 * scale);
    int sp_w = 0;
    if (wm && wm->connected && wm->scratchpad_count > 0) {
        snprintf(sp_str, sizeof(sp_str), "SP %d", wm->scratchpad_count);
        sp_w = measure_text(r, sp_str, true) + sp_pad * 2;
    }

    const char *mode_tag = NULL;
    struct stb_color mode_bc = { 0, 0, 0, 0 };
    struct stb_color mode_fc = { 0, 0, 0, 0 };
    int mode_pad = (int)llround(7.0 * scale);
    int mode_w = 0;
    if (wm && wm->connected && wm->has_focused &&
        (wm->focused_sticky || wm->focused_floating || wm->focused_maximized)) {
        if (wm->focused_sticky) {
            mode_tag = "PiP";
            mode_bc = light_bg
                ? (struct stb_color){ 196, 118, 0, 38 }
                : (struct stb_color){ 255, 194, 90, 44 };
            mode_fc = light_bg
                ? (struct stb_color){ 148, 78, 0, 255 }
                : (struct stb_color){ 255, 204, 110, 255 };
        } else if (wm->focused_floating) {
            mode_tag = "Float";
            mode_bc = (struct stb_color){ cfg->accent_color.r, cfg->accent_color.g,
                                          cfg->accent_color.b, light_bg ? 36 : 40 };
            mode_fc = cfg->accent_color;
        } else {
            mode_tag = "Max";
            mode_bc = light_bg
                ? (struct stb_color){ 22, 138, 68, 36 }
                : (struct stb_color){ 130, 226, 168, 42 };
            mode_fc = light_bg
                ? (struct stb_color){ 16, 108, 52, 255 }
                : (struct stb_color){ 130, 232, 170, 255 };
        }
        mode_w = measure_text(r, mode_tag, true) + mode_pad * 2;
    }

    /* Priority budget allocation: PiP/Float/Max mode badge, scratchpad & status_file are prioritized
     * ahead of low-priority telemetry (RAM/CPU/output) so narrow bars never starve them. */
    int avail = (rx - min_rx) - 1;
    bool fit_mode = false, fit_sp = false, fit_st = false, fit_mic = false, fit_bat = false;
    bool fit_vol = false, fit_net = false, fit_bri = false, fit_kb = false;
    bool fit_cpu = false, fit_ram = false, fit_out = false;
    int placed = 0;

#define TRY_ALLOC_ITEM(flag, w_px, gap_px)                                  \
    do {                                                                    \
        if ((w_px) > 0) {                                                   \
            int need__ = (w_px) + (placed > 0 ? (gap_px) : 0);              \
            if (need__ <= avail) {                                          \
                (flag) = true;                                              \
                avail -= need__;                                            \
                placed++;                                                   \
            }                                                               \
        }                                                                   \
    } while (0)

    TRY_ALLOC_ITEM(fit_mode, mode_w, sm_gap);
    TRY_ALLOC_ITEM(fit_sp,   sp_w,   sm_gap);
    TRY_ALLOC_ITEM(fit_st,   st_w,   sm_gap);
    TRY_ALLOC_ITEM(fit_mic,  mic_w,  sm_gap);
    TRY_ALLOC_ITEM(fit_bat,  bat_w,  sm_gap);
    TRY_ALLOC_ITEM(fit_vol,  vol_w,  sm_gap);
    TRY_ALLOC_ITEM(fit_net,  net_w,  net_gap);
    TRY_ALLOC_ITEM(fit_bri,  bri_w,  sm_gap);
    TRY_ALLOC_ITEM(fit_kb,   kb_w,   sm_gap);
    TRY_ALLOC_ITEM(fit_cpu,  cpu_w,  sm_gap);
    TRY_ALLOC_ITEM(fit_ram,  ram_w,  ram_gap);
    TRY_ALLOC_ITEM(fit_out,  out_w,  sm_gap);

#undef TRY_ALLOC_ITEM

    /* Pass 2: Draw allocated items right-to-left in clean visual order */

    /* 4a. Battery (laptops only — click toggles detailed ETA/W vs compact %) */
    if (fit_bat && rx - bat_w > min_rx) {
        rx -= bat_w;
        int bat_hit = out_hit_count ? *out_hit_count : -1;
        if (hover_idx >= 0 && hover_idx == bat_hit) {
            fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y, bat_w, pill_h,
                              pill_r, cfg->hover_color);
        }
        struct stb_color btxt = cfg->fg_color;
        if (sys->bat_state == STB_BAT_CHARGING) {
            btxt = light_bg
                ? (struct stb_color){ 16, 116, 56, 255 }
                : (struct stb_color){ 120, 232, 160, 255 };
        } else if (sys->bat_state == STB_BAT_ON_AC) {
            btxt = cfg->accent_color;
        } else if (sys->bat_pct <= 15) {
            btxt = light_bg
                ? (struct stb_color){ 186, 28, 28, 255 }
                : (struct stb_color){ 255, 110, 105, 255 };
        }
        draw_battery_icon(pixels, phys_w, phys_h, (double)(rx + bat_pad), cy, scale,
                          sys->bat_pct, sys->bat_state,
                          cfg->bg_color, cfg->fg_color, cfg->accent_color);
        draw_text(r, pixels, phys_w, phys_h, rx + bat_pad + bat_icon_w, baseline, bstr, false,
                  btxt, phys_w);
        add_hitbox(out_hits, out_hit_count, scale, STB_HIT_BATTERY, 0, rx, rx + bat_w);
        rx -= sm_gap;
    }

    /* 4b. Audio Volume (interactive: scroll adjusts +/-5%, click mutes) */
    if (fit_vol && rx - vol_w > min_rx) {
        rx -= vol_w;
        int vol_hit = out_hit_count ? *out_hit_count : -1;
        if (hover_idx >= 0 && hover_idx == vol_hit) {
            fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y, vol_w, pill_h,
                              pill_r, cfg->hover_color);
        }
        draw_text(r, pixels, phys_w, phys_h, rx + vol_pad, baseline, vstr, false,
                  sys->vol_muted ? cfg->muted_color : cfg->fg_color, phys_w);
        add_hitbox(out_hits, out_hit_count, scale, STB_HIT_VOLUME, 0, rx, rx + vol_w);
        rx -= sm_gap;
    }

    /* 4b1. Microphone Muted Badge (auto-hidden when unmuted or no source; click unmutes) */
    if (fit_mic && rx - mic_w > min_rx) {
        rx -= mic_w;
        int mic_hit = out_hit_count ? *out_hit_count : -1;
        bool mic_hov = (hover_idx >= 0 && hover_idx == mic_hit);
        struct stb_color mbg = light_bg
            ? (struct stb_color){ 208, 38, 38, mic_hov ? 56 : 34 }
            : (struct stb_color){ 255, 95, 90, mic_hov ? 64 : 40 };
        struct stb_color mfg = light_bg
            ? (struct stb_color){ 178, 24, 24, 255 }
            : (struct stb_color){ 255, 118, 112, 255 };
        fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y + 1.0 * scale,
                          mic_w, pill_h - 2.0 * scale, 4.0 * scale, mbg);
        draw_text(r, pixels, phys_w, phys_h, rx + mic_pad, baseline, mic_str, true, mfg, phys_w);
        add_hitbox(out_hits, out_hit_count, scale, STB_HIT_MIC, 0, rx, rx + mic_w);
        rx -= sm_gap;
    }

    /* 4b2. Backlight Brightness (laptops only — scroll adjusts +/-5%, click hooks/refreshes) */
    if (fit_bri && rx - bri_w > min_rx) {
        rx -= bri_w;
        int bri_hit = out_hit_count ? *out_hit_count : -1;
        if (hover_idx >= 0 && hover_idx == bri_hit) {
            fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y, bri_w, pill_h,
                              pill_r, cfg->hover_color);
        }
        draw_sun_icon(pixels, phys_w, phys_h,
                      (double)(rx + bri_pad) + 5.5 * scale, cy, scale, cfg->fg_color);
        draw_text(r, pixels, phys_w, phys_h, rx + bri_pad + bri_icon_w, baseline, brstr, false,
                  cfg->fg_color, phys_w);
        add_hitbox(out_hits, out_hit_count, scale, STB_HIT_BRIGHTNESS, 0, rx, rx + bri_w);
        rx -= sm_gap;
    }

    /* 4c. Network status dot + short label (with VPN suffix when active) */
    if (fit_net && nstr && rx - net_w > min_rx) {
        rx -= net_w;
        if (cfg->on_click_wifi) {
            int net_hit = out_hit_count ? *out_hit_count : -1;
            if (hover_idx >= 0 && hover_idx == net_hit) {
                fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y, net_w, pill_h,
                                  pill_r, cfg->hover_color);
            }
            add_hitbox(out_hits, out_hit_count, scale, STB_HIT_NET, 0, rx, rx + net_w);
        }
        struct stb_color dc = net_online
            ? (light_bg ? (struct stb_color){ 22, 148, 72, 240 }
                        : (struct stb_color){ 90, 224, 140, 230 })
            : (light_bg ? (struct stb_color){ 120, 128, 144, 160 }
                        : (struct stb_color){ 160, 165, 180, 140 });
        fill_circle(pixels, phys_w, phys_h, (double)(rx + net_pad) + 3.0 * scale, cy, 2.8 * scale, dc);
        draw_text(r, pixels, phys_w, phys_h, rx + net_pad + net_dot_w, baseline, nstr, false,
                  net_online ? cfg->fg_color : cfg->muted_color, phys_w);
        rx -= net_gap;
    }

    /* 4d. RAM usage */
    if (fit_ram && rx - ram_w > min_rx) {
        rx -= ram_w;
        if (cfg->on_click_ram) {
            int ram_hit = out_hit_count ? *out_hit_count : -1;
            if (hover_idx >= 0 && hover_idx == ram_hit) {
                fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y, ram_w, pill_h,
                                  pill_r, cfg->hover_color);
            }
            add_hitbox(out_hits, out_hit_count, scale, STB_HIT_RAM, 0, rx, rx + ram_w);
        }
        draw_text(r, pixels, phys_w, phys_h, rx + ram_pad, baseline, rstr, false,
                  cfg->muted_color, phys_w);
        rx -= ram_gap;
    }

    /* 4e. CPU usage (calm 4-segment color-graded micro-bar; click toggles numeric %) */
    if (fit_cpu && rx - cpu_w > min_rx) {
        rx -= cpu_w;
        int cpu_hit = out_hit_count ? *out_hit_count : -1;
        if (hover_idx >= 0 && hover_idx == cpu_hit) {
            fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y, cpu_w, pill_h,
                              pill_r, cfg->hover_color);
        }
        struct stb_color cc = (sys->cpu_tier >= 2) ? cpu_tier_color(sys->cpu_tier, light_bg) : cfg->muted_color;
        draw_text(r, pixels, phys_w, phys_h, rx + cpu_pad, baseline, cstr, false, cc, phys_w);
        draw_cpu_bars(pixels, phys_w, phys_h,
                      (double)(rx + cpu_pad + cpu_tw + cpu_bars_gap), cy, scale,
                      sys->cpu_tier, cfg->fg_color, light_bg);
        add_hitbox(out_hits, out_hit_count, scale, STB_HIT_CPU, 0, rx, rx + cpu_w);
        rx -= sm_gap;
    }

    /* 4e1. Optional clickable active output / scale indicator (from wls-wm IPC get-state) */
    if (fit_out && rx - out_w > min_rx) {
        rx -= out_w;
        int out_hit = out_hit_count ? *out_hit_count : -1;
        struct stb_color obg = (multi_out && focused_out)
            ? (struct stb_color){ cfg->accent_color.r, cfg->accent_color.g, cfg->accent_color.b, 28 }
            : (struct stb_color){ cfg->fg_color.r, cfg->fg_color.g, cfg->fg_color.b, 18 };
        fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y + 1.0 * scale,
                          out_w, pill_h - 2.0 * scale, 4.0 * scale, obg);
        if (ipc_live && hover_idx >= 0 && hover_idx == out_hit) {
            fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y,
                              out_w, pill_h, pill_r, cfg->hover_color);
        }
        draw_text(r, pixels, phys_w, phys_h, rx + out_pad, baseline, out_str, false,
                  (multi_out && focused_out) ? cfg->accent_color : cfg->muted_color, phys_w);
        if (ipc_live) {
            add_hitbox(out_hits, out_hit_count, scale, STB_HIT_OUTPUT, 0, rx, rx + out_w);
        }
        rx -= sm_gap;
    }

    /* 4f. Optional status_file pill (inotify-watched single-line custom status) */
    if (fit_st && rx - st_w > min_rx) {
        rx -= st_w;
        int st_hit = out_hit_count ? *out_hit_count : -1;
        struct stb_color sbg = { cfg->fg_color.r, cfg->fg_color.g, cfg->fg_color.b, 20 };
        fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y + 1.0 * scale,
                          st_w, pill_h - 2.0 * scale, 4.0 * scale, sbg);
        if (cfg->on_click_status) {
            if (hover_idx >= 0 && hover_idx == st_hit) {
                fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y,
                                  st_w, pill_h, pill_r, cfg->hover_color);
            }
            add_hitbox(out_hits, out_hit_count, scale, STB_HIT_STATUS, 0, rx, rx + st_w);
        }
        draw_text(r, pixels, phys_w, phys_h, rx + st_pad, baseline, sys->status_text, false,
                  cfg->fg_color, phys_w);
        rx -= sm_gap;
    }

    /* 4g. Optional clickable keyboard layout pill (from wls-wm IPC kb_layout) */
    if (fit_kb && rx - kb_w > min_rx) {
        rx -= kb_w;
        bool kb_clickable = (ipc_live || cfg->on_click_kb_layout != NULL);
        int kb_hit = out_hit_count ? *out_hit_count : -1;
        struct stb_color kbg = { cfg->fg_color.r, cfg->fg_color.g, cfg->fg_color.b, 22 };
        fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y + 1.0 * scale,
                          kb_w, pill_h - 2.0 * scale, 4.0 * scale, kbg);
        if (kb_clickable && hover_idx >= 0 && hover_idx == kb_hit) {
            fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y,
                              kb_w, pill_h, pill_r, cfg->hover_color);
        }
        draw_text(r, pixels, phys_w, phys_h, rx + kb_pad, baseline, wm->kb_layout, false,
                  cfg->fg_color, phys_w);
        if (kb_clickable) {
            add_hitbox(out_hits, out_hit_count, scale, STB_HIT_KB_LAYOUT, 0, rx, rx + kb_w);
        }
        rx -= sm_gap;
    }

    /* 4g1. Optional clickable scratchpad badge (shown when scratchpad_count > 0) */
    if (fit_sp && sp_str[0] != '\0' && rx - sp_w > min_rx) {
        rx -= sp_w;
        int sp_hit = out_hit_count ? *out_hit_count : -1;
        bool sp_hov = (ipc_live && hover_idx >= 0 && hover_idx == sp_hit);
        struct stb_color sp_bc = light_bg
            ? (struct stb_color){ 110, 72, 196, sp_hov ? 56 : 34 }
            : (struct stb_color){ 176, 148, 255, sp_hov ? 64 : 40 };
        struct stb_color sp_fc = light_bg
            ? (struct stb_color){ 92, 52, 178, 255 }
            : (struct stb_color){ 196, 174, 255, 255 };
        fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y + 1.0 * scale,
                          sp_w, pill_h - 2.0 * scale, 4.0 * scale, sp_bc);
        draw_text(r, pixels, phys_w, phys_h, rx + sp_pad, baseline, sp_str, true, sp_fc, phys_w);
        if (ipc_live) {
            add_hitbox(out_hits, out_hit_count, scale, STB_HIT_SCRATCHPAD, 0, rx, rx + sp_w);
        }
        rx -= sm_gap;
    }

    /* 4h. Optional subtle mode badge (PiP / Float / Max) */
    if (fit_mode && mode_tag && rx - mode_w > min_rx) {
        rx -= mode_w;
        fill_rounded_rect(pixels, phys_w, phys_h, rx, pill_pad_y + 1.0 * scale,
                          mode_w, pill_h - 2.0 * scale, 4.0 * scale, mode_bc);
        draw_text(r, pixels, phys_w, phys_h, rx + mode_pad, baseline, mode_tag, true, mode_fc, phys_w);
    }
    if (out_right_x0) *out_right_x0 = rx;
}

void stb_renderer_draw(struct stb_renderer *r,
                       uint32_t *pixels, int phys_w, int phys_h, double scale,
                       const struct stb_config *cfg,
                       const struct stb_wm_state *wm,
                       const struct stb_sysinfo *sys,
                       const char *clock_str,
                       bool show_cpu_pct,
                       bool bat_detailed,
                       int hover_idx,
                       struct stb_hitbox *out_hits, int *out_hit_count) {
    stb_renderer_draw_zones(r, pixels, phys_w, phys_h, scale, cfg, wm, sys,
                            clock_str, show_cpu_pct, bat_detailed, hover_idx,
                            STB_ZONE_ALL, 0, phys_w, NULL, out_hits, out_hit_count);
}
