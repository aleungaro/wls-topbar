#include "wls_topbar.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define STB_WPCTL_TIMEOUT_MS 2000u

uint64_t stb_monotonic_ms(void) {
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
    }
#endif
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint64_t monotonic_ms(void) {
    return stb_monotonic_ms();
}

int stb_cpu_tier(int pct) {
    if (pct >= 75) return 3;
    if (pct >= 50) return 2;
    if (pct >= 25) return 1;
    return 0;
}

int stb_cpu_pct_delta(uint64_t prev_idle, uint64_t prev_total,
                      uint64_t idle_all, uint64_t total) {
    if (prev_total == 0 || total <= prev_total) return -1;
    uint64_t dt = total - prev_total;
    uint64_t di = idle_all >= prev_idle ? (idle_all - prev_idle) : 0;
    if (di > dt) di = dt;
    int pct = (int)(((dt - di) * 100ULL + dt / 2ULL) / dt);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

bool stb_safe_llabs(long long v, long long *out) {
    if (v == LLONG_MIN || !out) return false;
    *out = llabs(v);
    return true;
}

double stb_clamp_bat_watts(double watts) {
    if (!isfinite(watts) || watts < 0.0) return 0.0;
    if (watts > 1000.0) return 1000.0;
    return watts;
}

int stb_brightness_pct(long long cur, long long max_val) {
    if (max_val <= 0) return -1;
    if (cur <= 0) return 0;
    if (cur >= max_val) return 100;
    int pct = (int)(((double)cur * 100.0) / (double)max_val + 0.5);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static void read_cpu(struct stb_sysinfo *si) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return;

    unsigned long long user = 0, nice = 0, sys = 0, idle = 0;
    unsigned long long iowait = 0, irq = 0, softirq = 0, steal = 0;
    int n = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &user, &nice, &sys, &idle, &iowait, &irq, &softirq, &steal);
    fclose(f);
    if (n < 4) return;

    uint64_t idle_all = idle + iowait;
    uint64_t total = user + nice + sys + idle_all + irq + softirq + steal;

    int pct = stb_cpu_pct_delta(si->prev_idle, si->prev_total, idle_all, total);
    if (pct >= 0) {
        si->cpu_pct = pct;
        si->cpu_tier = stb_cpu_tier(pct);
    }
    si->prev_idle = idle_all;
    si->prev_total = total;
}

static void read_mem(struct stb_sysinfo *si) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return;

    unsigned long long total_kb = 0, avail_kb = 0;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "MemTotal:", 9) == 0) {
            sscanf(line + 9, "%llu", &total_kb);
        } else if (strncmp(line, "MemAvailable:", 13) == 0) {
            sscanf(line + 13, "%llu", &avail_kb);
        }
        if (total_kb > 0 && avail_kb > 0) break;
    }
    fclose(f);

    if (total_kb > 0) {
        unsigned long long used_kb = total_kb >= avail_kb ? (total_kb - avail_kb) : 0;
        si->ram_total_gb = (double)total_kb / (1024.0 * 1024.0);
        si->ram_used_gb  = (double)used_kb / (1024.0 * 1024.0);
        si->ram_pct = (int)((used_kb * 100ULL) / total_kb);
    }
}

enum stb_net_kind stb_classify_net_iface(const char *ifname, bool has_device) {
    if (!ifname || ifname[0] == '\0' || ifname[0] == '.' || strcmp(ifname, "lo") == 0) {
        return STB_NET_IGNORED;
    }
    if (strncmp(ifname, "wg", 2) == 0 ||
        strncmp(ifname, "tun", 3) == 0 ||
        strncmp(ifname, "tap", 3) == 0 ||
        strncmp(ifname, "tailscale", 9) == 0 ||
        strncmp(ifname, "ppp", 3) == 0) {
        return STB_NET_VPN;
    }
    if (strncmp(ifname, "virbr", 5) == 0 ||
        strncmp(ifname, "podman", 6) == 0 ||
        strncmp(ifname, "cni", 3) == 0 ||
        strncmp(ifname, "zt", 2) == 0 ||
        strncmp(ifname, "veth", 4) == 0 ||
        strncmp(ifname, "docker", 6) == 0 ||
        strncmp(ifname, "br-", 3) == 0) {
        return STB_NET_IGNORED;
    }
    return has_device ? STB_NET_PHYSICAL : STB_NET_VIRTUAL;
}

static bool is_net_iface_up(const char *ifname, bool allow_unknown_carrier) {
    char path[320];
    snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", ifname);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char state[32] = { 0 };
    bool got = (fgets(state, sizeof(state), f) != NULL);
    fclose(f);
    if (!got) return false;
    if (strncmp(state, "up", 2) == 0) return true;
    if (allow_unknown_carrier && strncmp(state, "unknown", 7) == 0) {
        char cpath[320];
        snprintf(cpath, sizeof(cpath), "/sys/class/net/%s/carrier", ifname);
        FILE *cf = fopen(cpath, "r");
        if (cf) {
            int carrier = 0;
            bool ok = (fscanf(cf, "%d", &carrier) == 1 && carrier == 1);
            fclose(cf);
            return ok;
        }
    }
    return false;
}

static void read_net(struct stb_sysinfo *si) {
    si->net_up = false;
    si->net_wifi = false;
    si->vpn_up = false;
    si->net_iface[0] = '\0';

    DIR *dir = opendir("/sys/class/net");
    if (!dir) return;

    bool found_physical = false;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;

        /* Filter ignored and VPN interfaces before calling access() on /device */
        enum stb_net_kind kind = stb_classify_net_iface(ent->d_name, false);
        if (kind == STB_NET_IGNORED) continue;

        if (kind == STB_NET_VPN) {
            if (is_net_iface_up(ent->d_name, true)) {
                si->vpn_up = true;
            }
            continue;
        }

        char devpath[320];
        snprintf(devpath, sizeof(devpath), "/sys/class/net/%s/device", ent->d_name);
        bool has_device = (access(devpath, F_OK) == 0);
        kind = stb_classify_net_iface(ent->d_name, has_device);

        if (!is_net_iface_up(ent->d_name, false)) continue;

        if (kind == STB_NET_PHYSICAL) {
            if (!found_physical) {
                si->net_up = true;
                snprintf(si->net_iface, sizeof(si->net_iface), "%.31s", ent->d_name);
                char wpath[336];
                snprintf(wpath, sizeof(wpath), "/sys/class/net/%s/wireless", ent->d_name);
                si->net_wifi = (access(wpath, F_OK) == 0);
                found_physical = true;
            }
        } else if (!si->net_up) {
            si->net_up = true;
            snprintf(si->net_iface, sizeof(si->net_iface), "%.31s", ent->d_name);
            char wpath[336];
            snprintf(wpath, sizeof(wpath), "/sys/class/net/%s/wireless", ent->d_name);
            si->net_wifi = (access(wpath, F_OK) == 0);
        }
    }
    closedir(dir);
}

static bool read_sysfs_ll_root(const char *root, const char *dir, const char *attr, long long *out) {
    char path[384];
    int n = snprintf(path, sizeof(path), "%s/%s/%s", root, dir, attr);
    if (n <= 0 || (size_t)n >= sizeof(path)) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    long long v = 0;
    bool ok = (fscanf(f, "%lld", &v) == 1);
    fclose(f);
    if (ok) *out = v;
    return ok;
}

static bool read_sysfs_str_root(const char *root, const char *dir, const char *attr, char *buf, size_t cap) {
    char path[384];
    int n = snprintf(path, sizeof(path), "%s/%s/%s", root, dir, attr);
    if (n <= 0 || (size_t)n >= sizeof(path)) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = (fgets(buf, (int)cap, f) != NULL);
    fclose(f);
    if (ok) {
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
            buf[--len] = '\0';
        }
    }
    return ok;
}

static bool read_sysfs_ll(const char *dir, const char *attr, long long *out) {
    return read_sysfs_ll_root("/sys/class/power_supply", dir, attr, out);
}

static bool read_sysfs_str(const char *dir, const char *attr, char *buf, size_t cap) {
    return read_sysfs_str_root("/sys/class/power_supply", dir, attr, buf, cap);
}

static void scan_power_supply_dir(struct stb_sysinfo *si, const char *root) {
    si->bat_name[0] = '\0';
    si->mains_name[0] = '\0';
    si->mains_count = 0;
    si->power_scanned = true;
    uint64_t now = monotonic_ms();
    si->last_power_scan_ms = now > 0 ? now : 1u;

    DIR *dir = opendir(root);
    if (!dir) return;

    bool mains_online_found = false;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char type[32] = { 0 };
        if (!read_sysfs_str_root(root, ent->d_name, "type", type, sizeof(type))) continue;

        if (strcmp(type, "Mains") == 0 || strncmp(type, "USB", 3) == 0) {
            if (si->mains_count < STB_MAX_MAINS) {
                snprintf(si->mains_names[si->mains_count],
                         sizeof(si->mains_names[si->mains_count]), "%.127s", ent->d_name);
                si->mains_count++;
            }
            long long on = 0;
            bool is_on = (read_sysfs_ll_root(root, ent->d_name, "online", &on) && on == 1);
            if (si->mains_name[0] == '\0' || (is_on && !mains_online_found)) {
                snprintf(si->mains_name, sizeof(si->mains_name), "%.127s", ent->d_name);
                mains_online_found = is_on;
            }
        } else if (strcmp(type, "Battery") == 0 && si->bat_name[0] == '\0') {
            char scope[32] = { 0 };
            if (read_sysfs_str_root(root, ent->d_name, "scope", scope, sizeof(scope)) &&
                strcmp(scope, "Device") == 0) {
                continue; /* Ignore Bluetooth/HID peripheral batteries */
            }
            long long dummy_cap = 0;
            if (!read_sysfs_ll_root(root, ent->d_name, "capacity", &dummy_cap)) {
                continue; /* Skip empty/placeholder battery bay without readable capacity */
            }
            snprintf(si->bat_name, sizeof(si->bat_name), "%.127s", ent->d_name);
        }
    }
    closedir(dir);
}

static void scan_power_supply(struct stb_sysinfo *si) {
    scan_power_supply_dir(si, "/sys/class/power_supply");
}

static bool probe_all_mains(struct stb_sysinfo *si, bool *any_failed) {
    bool online = false;
    for (int i = 0; i < si->mains_count; i++) {
        long long on = 0;
        if (read_sysfs_ll(si->mains_names[i], "online", &on)) {
            if (on == 1) {
                online = true;
                snprintf(si->mains_name, sizeof(si->mains_name), "%.127s", si->mains_names[i]);
            }
        } else if (any_failed) {
            *any_failed = true;
        }
    }
    return online;
}

static void read_battery(struct stb_sysinfo *si) {
    si->has_battery = false;
    si->ac_online = false;
    si->bat_charging = false;
    si->bat_state = STB_BAT_DISCHARGING;
    si->bat_minutes = -1;
    si->bat_watts = 0.0;

    uint64_t now = monotonic_ms();
    if (!si->power_scanned) {
        scan_power_supply(si);
    }

    long long cap = 0;
    bool have_cap = false;
    bool need_rescan = false;

    if (si->mains_count > 0) {
        si->ac_online = probe_all_mains(si, &need_rescan);
    } else if (si->mains_name[0] != '\0') {
        long long on = 0;
        if (read_sysfs_ll(si->mains_name, "online", &on)) {
            si->ac_online = (on == 1);
        } else {
            need_rescan = true;
        }
    }
    if (si->bat_name[0] != '\0') {
        have_cap = read_sysfs_ll(si->bat_name, "capacity", &cap);
        if (!have_cap) {
            need_rescan = true;
        }
    } else if (si->last_power_scan_ms == 0 || now - si->last_power_scan_ms >= 14800u) {
        /* Late-appearing or hot-plugged battery: re-scan periodically */
        need_rescan = true;
    }

    /* Periodically rescan for dynamically created USB-C PD Mains adapters */
    if (!need_rescan && si->last_power_scan_ms != 0 && now - si->last_power_scan_ms >= 60000u) {
        need_rescan = true;
    }

    if (need_rescan) {
        scan_power_supply(si);
        si->ac_online = probe_all_mains(si, NULL);
        have_cap = (si->bat_name[0] != '\0') &&
                   read_sysfs_ll(si->bat_name, "capacity", &cap);
    }

    if (si->bat_name[0] == '\0' || !have_cap) return;

    const char *bat_name = si->bat_name;
    if (cap < 0) cap = 0;
    if (cap > 100) cap = 100;
    si->has_battery = true;
    si->bat_pct = (int)cap;

    char st[32] = { 0 };
    (void)read_sysfs_str(bat_name, "status", st, sizeof(st));
    /* If battery reports non-discharging while cached mains all report offline,
     * rescan once to pick up a newly plugged dynamic USB-C PD Mains adapter. */
    if (!si->ac_online && !need_rescan &&
        (strcmp(st, "Charging") == 0 || strcmp(st, "Full") == 0 ||
         strcmp(st, "Not charging") == 0)) {
        scan_power_supply(si);
        si->ac_online = probe_all_mains(si, NULL);
    }
    if (strcmp(st, "Charging") == 0) {
        si->bat_state = STB_BAT_CHARGING;
        si->bat_charging = true;
    } else if (strcmp(st, "Discharging") == 0) {
        si->bat_state = STB_BAT_DISCHARGING;
    } else if (strcmp(st, "Full") == 0 || strcmp(st, "Not charging") == 0 || si->ac_online) {
        si->bat_state = STB_BAT_ON_AC;
    } else {
        si->bat_state = STB_BAT_DISCHARGING;
    }

    /* Compute Watts & time remaining (supports both energy_* uWh/uW and charge_* uAh/uA) */
    long long en_now = 0, en_full = 0, pwr_now = 0;
    bool have_energy = read_sysfs_ll(bat_name, "energy_now", &en_now) &&
                       read_sysfs_ll(bat_name, "energy_full", &en_full) &&
                       read_sysfs_ll(bat_name, "power_now", &pwr_now);
    if (have_energy) {
        long long rate = 0;
        if (stb_safe_llabs(pwr_now, &rate) && rate > 100000LL) { /* > 0.1 W */
            si->bat_watts = stb_clamp_bat_watts((double)rate / 1000000.0);
            double mins = -1.0;
            if (si->bat_state == STB_BAT_DISCHARGING && en_now >= 0) {
                mins = ((double)en_now * 60.0) / (double)rate;
            } else if (si->bat_state == STB_BAT_CHARGING && en_full > en_now && en_now >= 0) {
                mins = (((double)en_full - (double)en_now) * 60.0) / (double)rate;
            }
            if (mins >= 0.0 && mins <= 99.0 * 60.0) {
                si->bat_minutes = (int)(mins + 0.5);
            }
        }
        return;
    }

    long long ch_now = 0, ch_full = 0, cur_now = 0, volt_now = 0;
    bool have_charge = read_sysfs_ll(bat_name, "charge_now", &ch_now) &&
                       read_sysfs_ll(bat_name, "charge_full", &ch_full) &&
                       read_sysfs_ll(bat_name, "current_now", &cur_now);
    if (have_charge) {
        long long rate = 0;
        if (stb_safe_llabs(cur_now, &rate) && rate > 10000LL) {
            if (read_sysfs_ll(bat_name, "voltage_now", &volt_now) && volt_now > 0) {
                double w = ((double)rate / 1000000.0) * ((double)volt_now / 1000000.0);
                si->bat_watts = stb_clamp_bat_watts(w);
            }
            double mins = -1.0;
            if (si->bat_state == STB_BAT_DISCHARGING && ch_now >= 0) {
                mins = ((double)ch_now * 60.0) / (double)rate;
            } else if (si->bat_state == STB_BAT_CHARGING && ch_full > ch_now && ch_now >= 0) {
                mins = (((double)ch_full - (double)ch_now) * 60.0) / (double)rate;
            }
            if (mins >= 0.0 && mins <= 99.0 * 60.0) {
                si->bat_minutes = (int)(mins + 0.5);
            }
        }
    }
}

void stb_format_battery(const struct stb_sysinfo *si, bool detailed, char *buf, size_t cap) {
    if (!si || !buf || cap == 0) return;
    buf[0] = '\0';
    if (!si->has_battery) return;

    if (si->bat_state == STB_BAT_ON_AC) {
        snprintf(buf, cap, "AC %d%%", si->bat_pct);
        return;
    }

    const char *prefix = (si->bat_state == STB_BAT_CHARGING) ? "+" : "";
    if (!detailed) {
        snprintf(buf, cap, "%s%d%%", prefix, si->bat_pct);
        return;
    }

    char eta[24] = { 0 };
    if (si->bat_minutes >= 0) {
        int h = si->bat_minutes / 60;
        int m = si->bat_minutes % 60;
        if (h > 0) {
            snprintf(eta, sizeof(eta), "%dh%02dm", h, m);
        } else {
            snprintf(eta, sizeof(eta), "%dm", m);
        }
    }

    int watts = (int)(stb_clamp_bat_watts(si->bat_watts) + 0.5);
    if (eta[0] != '\0' && watts > 0) {
        snprintf(buf, cap, "%s%d%% %s %dW", prefix, si->bat_pct, eta, watts);
    } else if (eta[0] != '\0') {
        snprintf(buf, cap, "%s%d%% %s", prefix, si->bat_pct, eta);
    } else if (si->bat_state == STB_BAT_CHARGING) {
        snprintf(buf, cap, "+%d%% Chg", si->bat_pct);
    } else {
        snprintf(buf, cap, "%d%%", si->bat_pct);
    }
}

static bool read_backlight_ll(const char *dev, const char *attr, long long *out) {
    char path[320];
    snprintf(path, sizeof(path), "/sys/class/backlight/%s/%s", dev, attr);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    long long v = 0;
    bool ok = (fscanf(f, "%lld", &v) == 1);
    fclose(f);
    if (ok) *out = v;
    return ok;
}

static bool is_aux_backlight(const char *name) {
    return strstr(name, "appletb") != NULL || strstr(name, "kbd") != NULL;
}

static void scan_backlight(struct stb_sysinfo *si) {
    si->bri_name[0] = '\0';
    si->bri_max = 0;
    si->bri_scanned = true;

    DIR *dir = opendir("/sys/class/backlight");
    if (!dir) return;

    char best_name[128] = { 0 };
    long long best_max = -1;
    bool best_is_aux = true;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        long long cur = 0, max_v = 0;
        if (!read_backlight_ll(ent->d_name, "brightness", &cur) ||
            !read_backlight_ll(ent->d_name, "max_brightness", &max_v) ||
            max_v <= 0) {
            continue;
        }
        bool aux = is_aux_backlight(ent->d_name);
        /* Prefer main display backlight over auxiliary (e.g. Touch Bar appletb_backlight),
         * and break ties by highest max_brightness (e.g. gmux_backlight 65535 > 2). */
        if (best_name[0] == '\0' || (best_is_aux && !aux) ||
            (best_is_aux == aux && max_v > best_max)) {
            snprintf(best_name, sizeof(best_name), "%.127s", ent->d_name);
            best_max = max_v;
            best_is_aux = aux;
        }
    }
    closedir(dir);

    if (best_name[0] != '\0') {
        snprintf(si->bri_name, sizeof(si->bri_name), "%.127s", best_name);
        si->bri_max = best_max;
    }
}

static bool read_brightness(struct stb_sysinfo *si) {
    bool old_has = si->has_brightness;
    int old_pct = si->brightness_pct;

    if (!si->bri_scanned) {
        scan_backlight(si);
    }

    long long cur = 0;
    bool ok = false;
    if (si->bri_name[0] != '\0' && si->bri_max > 0) {
        ok = read_backlight_ll(si->bri_name, "brightness", &cur);
        if (!ok) {
            /* Device disappeared or read error: re-scan once */
            scan_backlight(si);
            if (si->bri_name[0] != '\0' && si->bri_max > 0) {
                ok = read_backlight_ll(si->bri_name, "brightness", &cur);
            }
        }
    }

    int pct = ok ? stb_brightness_pct(cur, si->bri_max) : -1;
    if (pct < 0) {
        si->has_brightness = false;
        si->brightness_pct = 0;
    } else {
        si->has_brightness = true;
        si->brightness_pct = pct;
    }

    return (si->has_brightness != old_has) ||
           (si->has_brightness && si->brightness_pct != old_pct);
}

bool stb_sysinfo_refresh_brightness(struct stb_sysinfo *si) {
    if (!si) return false;
    uint64_t now = monotonic_ms();
    si->last_bri_ms = now > 0 ? now : 1u;
    return read_brightness(si);
}

static bool ensure_fd_above_stdio(int *fd) {
    if (!fd || *fd < 0) return false;
    if (*fd > STDERR_FILENO) return true;
    int nfd = fcntl(*fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (nfd < 0) return false;
    close(*fd);
    *fd = nfd;
    return true;
}

static bool spawn_brightnessctl(struct stb_sysinfo *si, char *const argv[]) {
    if (!si || si->brightnessctl_missing || si->bri_pid > 0) return false;

    int pfd[2];
    if (pipe(pfd) != 0) return false;

    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    if (!ensure_fd_above_stdio(&pfd[0]) || !ensure_fd_above_stdio(&pfd[1])) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull >= 0 && !ensure_fd_above_stdio(&devnull)) {
        close(devnull);
        devnull = -1;
    }

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        if (devnull >= 0) close(devnull);
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }

    if (devnull >= 0) {
        (void)posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
        (void)posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
    }
    (void)posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
    (void)posix_spawn_file_actions_addclose(&fa, pfd[0]);
    (void)posix_spawn_file_actions_addclose(&fa, pfd[1]);
    if (devnull >= 0) {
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
        (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    }

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, "brightnessctl", &fa, has_attr ? &attr : NULL, argv, environ);
    if (has_attr) posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    if (devnull >= 0) close(devnull);

    if (rc != 0 || pid <= 0) {
        if (rc == ENOENT) {
            si->brightnessctl_missing = true;
            stb_log(STB_LOG_WARN, "brightnessctl not found; disabling backlight scroll control");
        }
        close(pfd[0]);
        return false;
    }

    si->bri_fd = pfd[0];
    si->bri_pid = pid;
    si->bri_deadline_ms = monotonic_ms() + STB_WPCTL_TIMEOUT_MS;
    return true;
}

static void drain_bri_pipe(struct stb_sysinfo *si) {
    if (si->bri_fd < 0) return;
    for (;;) {
        char tmp[128];
        ssize_t n = read(si->bri_fd, tmp, sizeof(tmp));
        if (n > 0) {
            continue;
        } else if (n == 0) {
            close(si->bri_fd);
            si->bri_fd = -1;
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close(si->bri_fd);
            si->bri_fd = -1;
            break;
        }
    }
}

int stb_sysinfo_bri_fd(const struct stb_sysinfo *si) {
    return si ? si->bri_fd : -1;
}

bool stb_sysinfo_poll_brightness(struct stb_sysinfo *si) {
    if (!si) return false;
    bool changed = false;

    if (si->bri_fd >= 0) {
        drain_bri_pipe(si);
    }

    if (si->bri_pid > 0) {
        int status = 0;
        pid_t r = waitpid(si->bri_pid, &status, WNOHANG);
        if (r == si->bri_pid || (r < 0 && errno == ECHILD)) {
            if (si->bri_fd >= 0) {
                drain_bri_pipe(si);
                if (si->bri_fd >= 0) {
                    close(si->bri_fd);
                    si->bri_fd = -1;
                }
            }
            si->bri_pid = -1;
            si->bri_deadline_ms = 0;

            if (r > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 127) {
                si->brightnessctl_missing = true;
                si->bri_pending_delta = 0;
                stb_log(STB_LOG_WARN, "brightnessctl exited 127; disabling backlight scroll control");
                return false;
            }

            changed = stb_sysinfo_refresh_brightness(si);

            if (si->bri_pending_delta != 0) {
                int delta = si->bri_pending_delta;
                si->bri_pending_delta = 0;
                stb_sysinfo_adjust_brightness(si, delta);
            }
        } else if (r == 0 && si->bri_deadline_ms > 0 && monotonic_ms() >= si->bri_deadline_ms) {
            (void)kill(si->bri_pid, SIGKILL);
            if (si->bri_fd >= 0) {
                close(si->bri_fd);
                si->bri_fd = -1;
            }
            si->bri_pending_delta = 0;
            pid_t r2 = waitpid(si->bri_pid, &status, WNOHANG);
            if (r2 == si->bri_pid || (r2 < 0 && errno == ECHILD)) {
                si->bri_pid = -1;
                si->bri_deadline_ms = 0;
            } else {
                si->bri_deadline_ms = monotonic_ms() + 100u;
                stb_log(STB_LOG_WARN, "brightnessctl pid %ld did not exit after SIGKILL; retrying reap in 100ms",
                        (long)si->bri_pid);
            }
        }
    }

    return changed;
}

void stb_sysinfo_adjust_brightness(struct stb_sysinfo *si, int delta_pct) {
    if (!si || si->brightnessctl_missing || delta_pct == 0) return;
    if (si->bri_pid > 0) {
        si->bri_pending_delta += delta_pct;
        if (si->bri_pending_delta > 50) si->bri_pending_delta = 50;
        if (si->bri_pending_delta < -50) si->bri_pending_delta = -50;
        return;
    }
    int amt = delta_pct > 0 ? delta_pct : -delta_pct;
    if (amt > 100) amt = 100;
    char arg[24];
    if (delta_pct > 0) {
        snprintf(arg, sizeof(arg), "+%d%%", amt);
    } else {
        snprintf(arg, sizeof(arg), "%d%%-", amt);
    }
    if (si->bri_name[0] != '\0') {
        char *argv[] = { "brightnessctl", "-d", si->bri_name, "set", arg, NULL };
        (void)spawn_brightnessctl(si, argv);
    } else {
        char *argv[] = { "brightnessctl", "-c", "backlight", "set", arg, NULL };
        (void)spawn_brightnessctl(si, argv);
    }
}

static bool parse_wpctl_output(struct stb_sysinfo *si, const char *buf) {
    double v = 0.0;
    if (!buf || sscanf(buf, "Volume: %lf", &v) != 1 || !isfinite(v)) {
        bool changed = (si->has_volume || si->vol_pct != 0 || si->vol_muted);
        si->has_volume = false;
        si->vol_pct = 0;
        si->vol_muted = false;
        return changed;
    }
    if (v < 0.0) v = 0.0;
    if (v > 1.5) v = 1.5;
    int pct = (int)(v * 100.0 + 0.5);
    if (pct < 0) pct = 0;
    if (pct > 150) pct = 150;
    bool muted = (strstr(buf, "MUTED") != NULL);
    bool changed = (!si->has_volume || si->vol_pct != pct || si->vol_muted != muted);
    si->has_volume = true;
    si->vol_pct = pct;
    si->vol_muted = muted;
    return changed;
}

static bool parse_wpctl_mic_output(struct stb_sysinfo *si, const char *buf) {
    double v = 0.0;
    if (!buf || sscanf(buf, "Volume: %lf", &v) != 1 || !isfinite(v)) {
        bool changed = (si->has_mic || si->mic_muted);
        si->has_mic = false;
        si->mic_muted = false;
        return changed;
    }
    bool muted = (strstr(buf, "MUTED") != NULL);
    bool changed = (!si->has_mic || si->mic_muted != muted);
    si->has_mic = true;
    si->mic_muted = muted;
    return changed;
}

static bool spawn_wpctl(struct stb_sysinfo *si, char *const argv[], enum stb_vol_op op) {
    if (!si || si->wpctl_missing || si->vol_pid > 0) return false;

    int pfd[2];
    if (pipe(pfd) != 0) return false;

    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    if (!ensure_fd_above_stdio(&pfd[0]) || !ensure_fd_above_stdio(&pfd[1])) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull >= 0 && !ensure_fd_above_stdio(&devnull)) {
        close(devnull);
        devnull = -1;
    }

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        if (devnull >= 0) close(devnull);
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }

    if (devnull >= 0) {
        (void)posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
        (void)posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
    }
    (void)posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
    (void)posix_spawn_file_actions_addclose(&fa, pfd[0]);
    (void)posix_spawn_file_actions_addclose(&fa, pfd[1]);
    if (devnull >= 0) {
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
        (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    }

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, "wpctl", &fa, has_attr ? &attr : NULL, argv, environ);
    if (has_attr) posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    if (devnull >= 0) close(devnull);

    if (rc != 0 || pid <= 0) {
        if (rc == ENOENT) {
            si->wpctl_missing = true;
        }
        close(pfd[0]);
        return false;
    }

    si->vol_fd = pfd[0];
    si->vol_pid = pid;
    si->vol_op = op;
    si->vol_buf_len = 0;
    si->vol_buf[0] = '\0';
    si->vol_deadline_ms = monotonic_ms() + STB_WPCTL_TIMEOUT_MS;
    return true;
}

static void drain_vol_pipe(struct stb_sysinfo *si) {
    if (si->vol_fd < 0) return;
    for (;;) {
        char tmp[128];
        ssize_t n = read(si->vol_fd, tmp, sizeof(tmp));
        if (n > 0) {
            size_t space = (sizeof(si->vol_buf) - 1u) - si->vol_buf_len;
            if (space > 0) {
                size_t copy = (size_t)n < space ? (size_t)n : space;
                memcpy(si->vol_buf + si->vol_buf_len, tmp, copy);
                si->vol_buf_len += copy;
                si->vol_buf[si->vol_buf_len] = '\0';
            }
        } else if (n == 0) {
            close(si->vol_fd);
            si->vol_fd = -1;
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close(si->vol_fd);
            si->vol_fd = -1;
            break;
        }
    }
}

static int open_netlink_route_fd(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return -1;
    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int stb_sysinfo_netlink_fd(const struct stb_sysinfo *si) {
    return si ? si->netlink_fd : -1;
}

void stb_sysinfo_sync_netlink(struct stb_sysinfo *si, bool enable) {
    if (!si) return;
    if (!enable) {
        if (si->netlink_fd >= 0) {
            close(si->netlink_fd);
            si->netlink_fd = -1;
        }
        si->net_dirty = false;
    } else if (si->netlink_fd < 0) {
        si->netlink_fd = open_netlink_route_fd();
    }
}

static bool rescan_net_and_diff(struct stb_sysinfo *si, uint64_t now_ms) {
    bool prev_up = si->net_up;
    bool prev_wifi = si->net_wifi;
    bool prev_vpn = si->vpn_up;
    char prev_iface[32];
    memcpy(prev_iface, si->net_iface, sizeof(prev_iface));

    read_net(si);
    si->last_net_ms = now_ms ? now_ms : 1u;
    si->net_dirty = false;

    return prev_up != si->net_up || prev_wifi != si->net_wifi ||
           prev_vpn != si->vpn_up || strcmp(prev_iface, si->net_iface) != 0;
}

bool stb_sysinfo_poll_netlink(struct stb_sysinfo *si) {
    if (!si || si->netlink_fd < 0) return false;
    bool got_msg = false;
    char buf[4096];
    /* Bound recv() iterations per poll wakeup to prevent event-loop starvation under veth/link storms */
    for (int iter = 0; iter < 128; iter++) {
        ssize_t n = recv(si->netlink_fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
            got_msg = true;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0 && errno == ENOBUFS) {
            got_msg = true;
            continue;
        }
        close(si->netlink_fd);
        si->netlink_fd = -1;
        break;
    }
    if (!got_msg) return false;

    uint64_t now_ms = monotonic_ms();
    if (si->last_net_ms != 0 && now_ms >= si->last_net_ms && now_ms - si->last_net_ms < 100u) {
        si->net_dirty = true;
        return false;
    }

    return rescan_net_and_diff(si, now_ms);
}

bool stb_sysinfo_flush_netlink(struct stb_sysinfo *si) {
    if (!si || !si->net_dirty) return false;
    uint64_t now_ms = monotonic_ms();
    if (si->last_net_ms != 0 && now_ms >= si->last_net_ms && now_ms - si->last_net_ms < 100u) {
        return false;
    }
    return rescan_net_and_diff(si, now_ms);
}

int stb_sysinfo_next_timeout_ms(const struct stb_sysinfo *si) {
    if (!si) return -1;
    int best = -1;
    uint64_t now = monotonic_ms();

    if (si->net_dirty) {
        int rem = 0;
        if (si->last_net_ms != 0 && now >= si->last_net_ms) {
            uint64_t elapsed = now - si->last_net_ms;
            rem = (elapsed >= 100u) ? 0 : (int)(100u - elapsed);
        } else if (si->last_net_ms != 0) {
            rem = 100;
        }
        best = rem;
    }
    if (si->vol_pid > 0 && si->vol_deadline_ms > 0) {
        uint64_t rem_u = (si->vol_deadline_ms > now) ? (si->vol_deadline_ms - now) : 0u;
        int rem = rem_u > (uint64_t)INT_MAX ? INT_MAX : (int)rem_u;
        if (best < 0 || rem < best) best = rem;
    }
    if (si->bri_pid > 0 && si->bri_deadline_ms > 0) {
        uint64_t rem_u = (si->bri_deadline_ms > now) ? (si->bri_deadline_ms - now) : 0u;
        int rem = rem_u > (uint64_t)INT_MAX ? INT_MAX : (int)rem_u;
        if (best < 0 || rem < best) best = rem;
    }
    return best;
}

void stb_sysinfo_init_cfg(struct stb_sysinfo *si, const struct stb_config *cfg) {
    memset(si, 0, sizeof(*si));
    si->vol_fd = -1;
    si->vol_pid = -1;
    si->bri_fd = -1;
    si->bri_pid = -1;
    si->netlink_fd = -1;
    si->bat_minutes = -1;
    if (!cfg || cfg->show_net) {
        si->netlink_fd = open_netlink_route_fd();
    }
    stb_sysinfo_update(si, cfg, true, false);
}

void stb_sysinfo_init(struct stb_sysinfo *si) {
    stb_sysinfo_init_cfg(si, NULL);
}

void stb_sysinfo_destroy(struct stb_sysinfo *si) {
    if (!si) return;
    if (si->vol_fd >= 0) {
        close(si->vol_fd);
        si->vol_fd = -1;
    }
    if (si->vol_pid > 0) {
        (void)kill(si->vol_pid, SIGKILL);
        while (waitpid(si->vol_pid, NULL, 0) < 0 && errno == EINTR) {}
        si->vol_pid = -1;
    }
    si->vol_op = STB_VOL_IDLE;
    if (si->bri_fd >= 0) {
        close(si->bri_fd);
        si->bri_fd = -1;
    }
    if (si->bri_pid > 0) {
        (void)kill(si->bri_pid, SIGKILL);
        while (waitpid(si->bri_pid, NULL, 0) < 0 && errno == EINTR) {}
        si->bri_pid = -1;
    }
    if (si->netlink_fd >= 0) {
        close(si->netlink_fd);
        si->netlink_fd = -1;
    }
}

void stb_sysinfo_probe_volume_async(struct stb_sysinfo *si) {
    if (!si || si->wpctl_missing) return;
    if (si->vol_pid > 0) {
        if (si->vol_op != STB_VOL_GET) {
            si->vol_refresh_pending = true;
        }
        return;
    }
    char *argv[] = { "wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@", NULL };
    (void)spawn_wpctl(si, argv, STB_VOL_GET);
}

void stb_sysinfo_probe_mic_async(struct stb_sysinfo *si) {
    if (!si || si->wpctl_missing) return;
    if (si->vol_pid > 0) {
        if (si->vol_op != STB_VOL_GET_MIC) {
            si->mic_probe_pending = true;
        }
        return;
    }
    char *argv[] = { "wpctl", "get-volume", "@DEFAULT_AUDIO_SOURCE@", NULL };
    (void)spawn_wpctl(si, argv, STB_VOL_GET_MIC);
}

int stb_sysinfo_vol_fd(const struct stb_sysinfo *si) {
    return si ? si->vol_fd : -1;
}

bool stb_sysinfo_poll_volume(struct stb_sysinfo *si) {
    if (!si) return false;
    bool changed = false;

    if (si->vol_fd >= 0) {
        drain_vol_pipe(si);
    }

    if (si->vol_pid > 0) {
        int status = 0;
        pid_t r = waitpid(si->vol_pid, &status, WNOHANG);
        if (r == si->vol_pid || (r < 0 && errno == ECHILD)) {
            if (si->vol_fd >= 0) {
                drain_vol_pipe(si);
                if (si->vol_fd >= 0) {
                    close(si->vol_fd);
                    si->vol_fd = -1;
                }
            }
            enum stb_vol_op finished_op = si->vol_op;
            si->vol_pid = -1;
            si->vol_op = STB_VOL_IDLE;
            si->vol_deadline_ms = 0;

            if (r > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 127) {
                bool had = si->has_volume || si->has_mic;
                si->wpctl_missing = true;
                si->has_volume = false;
                si->vol_pct = 0;
                si->vol_muted = false;
                si->has_mic = false;
                si->mic_muted = false;
                si->vol_refresh_pending = false;
                si->vol_pending_delta = 0;
                si->vol_pending_mute = false;
                si->mic_probe_pending = false;
                si->mic_pending_mute = false;
                return had;
            }

            bool exit_err = (r > 0 && (!WIFEXITED(status) || WEXITSTATUS(status) != 0));
            if (finished_op == STB_VOL_GET) {
                changed = parse_wpctl_output(si, (!exit_err && si->vol_buf_len > 0) ? si->vol_buf : NULL);
            } else if (finished_op == STB_VOL_GET_MIC) {
                changed = parse_wpctl_mic_output(si, (!exit_err && si->vol_buf_len > 0) ? si->vol_buf : NULL);
            }

            if (si->vol_pending_mute) {
                si->vol_pending_mute = false;
                stb_sysinfo_toggle_mute(si);
            } else if (si->mic_pending_mute) {
                si->mic_pending_mute = false;
                stb_sysinfo_toggle_mic_mute(si);
            } else if (si->vol_pending_delta != 0) {
                int delta = si->vol_pending_delta;
                si->vol_pending_delta = 0;
                stb_sysinfo_adjust_volume(si, delta);
            } else if (si->vol_refresh_pending) {
                si->vol_refresh_pending = false;
                stb_sysinfo_probe_volume_async(si);
            } else if (si->mic_probe_pending) {
                si->mic_probe_pending = false;
                stb_sysinfo_probe_mic_async(si);
            }
        } else if (r == 0 && si->vol_deadline_ms > 0 && monotonic_ms() >= si->vol_deadline_ms) {
            (void)kill(si->vol_pid, SIGKILL);
            if (si->vol_fd >= 0) {
                close(si->vol_fd);
                si->vol_fd = -1;
            }
            si->vol_op = STB_VOL_IDLE;
            si->vol_refresh_pending = false;
            si->vol_pending_delta = 0;
            si->vol_pending_mute = false;
            si->mic_probe_pending = false;
            si->mic_pending_mute = false;
            pid_t r2 = waitpid(si->vol_pid, &status, WNOHANG);
            if (r2 == si->vol_pid || (r2 < 0 && errno == ECHILD)) {
                si->vol_pid = -1;
                si->vol_deadline_ms = 0;
            } else {
                si->vol_deadline_ms = monotonic_ms() + 100u;
                stb_log(STB_LOG_WARN, "wpctl pid %ld did not exit after SIGKILL; retrying reap in 100ms",
                        (long)si->vol_pid);
            }
        }
    }

    return changed;
}

void stb_sysinfo_update(struct stb_sysinfo *si, const struct stb_config *cfg,
                        bool force, bool probe_volume) {
    if (!si) return;
    uint64_t now = monotonic_ms();
    bool show_cpu = !cfg || cfg->show_cpu;
    bool show_ram = !cfg || cfg->show_ram;
    bool show_net = !cfg || cfg->show_net;
    bool show_bat = !cfg || cfg->show_battery;
    bool show_bri = !cfg || cfg->show_brightness;
    bool show_vol = !cfg || cfg->show_volume;
    bool show_mic = !cfg || cfg->show_mic;
    int cpu_interval_sec = cfg ? cfg->cpu_interval : 5;

    if (show_cpu) {
        uint64_t cpu_ms = cpu_interval_sec > 0 ? (uint64_t)cpu_interval_sec * 1000u : 0u;
        uint64_t cpu_thresh = cpu_ms > 200u ? (cpu_ms - 200u) : cpu_ms;
        if (force || si->last_cpu_ms == 0 || cpu_thresh == 0 || now - si->last_cpu_ms >= cpu_thresh) {
            read_cpu(si);
            si->last_cpu_ms = now > 0 ? now : 1u;
        }
    }
    if (show_ram) {
        read_mem(si);
    }
    if (show_net) {
        /* When AF_NETLINK (NETLINK_ROUTE) is active, link/IP changes arrive event-driven;
         * only fall back to the 5s /sys/class/net poll when netlink is unavailable. */
        if (force || si->last_net_ms == 0 ||
            (si->netlink_fd < 0 && now - si->last_net_ms >= 4800u)) {
            read_net(si);
            si->last_net_ms = now > 0 ? now : 1u;
            si->net_dirty = false;
        }
    }
    if (show_bat) {
        if (force || si->last_bat_ms == 0 || now - si->last_bat_ms >= 14800u) {
            read_battery(si);
            si->last_bat_ms = now > 0 ? now : 1u;
        }
    }
    if (show_bri) {
        if (force || si->last_bri_ms == 0 || now - si->last_bri_ms >= 14800u) {
            (void)read_brightness(si);
            si->last_bri_ms = now > 0 ? now : 1u;
        }
    }
    if (probe_volume) {
        if (show_vol) {
            stb_sysinfo_probe_volume_async(si);
        }
        if (show_mic) {
            stb_sysinfo_probe_mic_async(si);
        }
    }
}

void stb_sysinfo_adjust_volume(struct stb_sysinfo *si, int delta_pct) {
    if (!si || si->wpctl_missing || delta_pct == 0) return;
    if (si->vol_pid > 0) {
        si->vol_pending_delta += delta_pct;
        if (si->vol_pending_delta > 50) si->vol_pending_delta = 50;
        if (si->vol_pending_delta < -50) si->vol_pending_delta = -50;
        return;
    }
    int amt = delta_pct > 0 ? delta_pct : -delta_pct;
    if (amt > 100) amt = 100;
    char arg[24];
    snprintf(arg, sizeof(arg), "%d%%%c", amt, delta_pct > 0 ? '+' : '-');
    char *argv[] = { "wpctl", "set-volume", "-l", "1.0", "@DEFAULT_AUDIO_SINK@", arg, NULL };
    if (spawn_wpctl(si, argv, STB_VOL_SET)) {
        si->vol_refresh_pending = true;
    }
}

void stb_sysinfo_toggle_mute(struct stb_sysinfo *si) {
    if (!si || si->wpctl_missing) return;
    if (si->vol_pid > 0) {
        si->vol_pending_mute = !si->vol_pending_mute;
        return;
    }
    char *argv[] = { "wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle", NULL };
    if (spawn_wpctl(si, argv, STB_VOL_SET)) {
        si->vol_refresh_pending = true;
    }
}

void stb_sysinfo_toggle_mic_mute(struct stb_sysinfo *si) {
    if (!si || si->wpctl_missing) return;
    if (si->vol_pid > 0) {
        si->mic_pending_mute = !si->mic_pending_mute;
        return;
    }
    char *argv[] = { "wpctl", "set-mute", "@DEFAULT_AUDIO_SOURCE@", "toggle", NULL };
    if (spawn_wpctl(si, argv, STB_VOL_SET_MIC)) {
        si->mic_probe_pending = true;
    }
}

bool stb_read_status_file(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    char next[65];
    next[0] = '\0';

    if (path && path[0] != '\0') {
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY);
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid()) {
                size_t limit = cap - 1u;
                if (limit > 64u) limit = 64u;
                ssize_t n;
                do {
                    n = read(fd, next, limit);
                } while (n < 0 && errno == EINTR);
                if (n > 0) {
                    size_t len = (size_t)n;
                    for (size_t i = 0; i < len; i++) {
                        if (next[i] == '\n' || next[i] == '\r' || next[i] == '\0') {
                            len = i;
                            break;
                        }
                    }
                    /* UTF-8 safe truncation: drop incomplete trailing multibyte sequence */
                    if (len > 0) {
                        size_t i = len - 1u;
                        while (i > 0 && ((unsigned char)next[i] & 0xC0u) == 0x80u) {
                            i--;
                        }
                        unsigned char lead = (unsigned char)next[i];
                        size_t expected = 0;
                        if (lead < 0x80u) expected = 1;
                        else if ((lead & 0xE0u) == 0xC0u) expected = 2;
                        else if ((lead & 0xF0u) == 0xE0u) expected = 3;
                        else if ((lead & 0xF8u) == 0xF0u) expected = 4;
                        if (expected == 0 || (len - i) < expected) {
                            len = i;
                        }
                    }
                    /* Strip ASCII control chars (0x00-0x1F, 0x7F) for defense-in-depth */
                    size_t dst = 0;
                    for (size_t i = 0; i < len; i++) {
                        unsigned char c = (unsigned char)next[i];
                        if (c < 0x20u || c == 0x7Fu) continue;
                        next[dst++] = (char)c;
                    }
                    next[dst] = '\0';
                }
            }
            close(fd);
        }
    }

    if (strcmp(out, next) == 0) return false;
    snprintf(out, cap, "%s", next);
    return true;
}

#ifdef STB_TESTING
bool stb_sysinfo_test_parse_wpctl(struct stb_sysinfo *si, const char *buf) {
    return parse_wpctl_output(si, buf);
}

bool stb_sysinfo_test_parse_wpctl_mic(struct stb_sysinfo *si, const char *buf) {
    return parse_wpctl_mic_output(si, buf);
}

void stb_sysinfo_test_scan_power_supply(struct stb_sysinfo *si, const char *root) {
    scan_power_supply_dir(si, root);
}
#endif
