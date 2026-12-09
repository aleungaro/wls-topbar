#include "scrolltb.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

    if (si->prev_total > 0 && total > si->prev_total) {
        uint64_t dt = total - si->prev_total;
        uint64_t di = idle_all >= si->prev_idle ? (idle_all - si->prev_idle) : 0;
        int pct = (int)(((dt - di) * 100ULL + dt / 2ULL) / dt);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        si->cpu_pct = pct;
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

static void read_net(struct stb_sysinfo *si) {
    si->net_up = false;
    si->net_wifi = false;
    si->net_iface[0] = '\0';

    DIR *dir = opendir("/sys/class/net");
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.' || strcmp(ent->d_name, "lo") == 0) continue;
        /* Ignore virtual bridges/docker/wireguard if physical interface exists */
        if (strncmp(ent->d_name, "veth", 4) == 0 ||
            strncmp(ent->d_name, "docker", 6) == 0 ||
            strncmp(ent->d_name, "br-", 3) == 0) {
            continue;
        }
        char path[320];
        snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", ent->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char state[32] = { 0 };
        if (fgets(state, sizeof(state), f)) {
            if (strncmp(state, "up", 2) == 0) {
                si->net_up = true;
                snprintf(si->net_iface, sizeof(si->net_iface), "%.31s", ent->d_name);
                char wpath[336];
                snprintf(wpath, sizeof(wpath), "/sys/class/net/%s/wireless", ent->d_name);
                si->net_wifi = (access(wpath, F_OK) == 0);
                fclose(f);
                break;
            }
        }
        fclose(f);
    }
    closedir(dir);
}

static void read_battery(struct stb_sysinfo *si) {
    si->has_battery = false;

    DIR *dir = opendir("/sys/class/power_supply");
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "BAT", 3) != 0) continue;
        char cpath[320], spath[320];
        snprintf(cpath, sizeof(cpath), "/sys/class/power_supply/%s/capacity", ent->d_name);
        snprintf(spath, sizeof(spath), "/sys/class/power_supply/%s/status", ent->d_name);
        FILE *fc = fopen(cpath, "r");
        if (!fc) continue;
        int cap = 0;
        if (fscanf(fc, "%d", &cap) == 1) {
            si->has_battery = true;
            si->bat_pct = cap < 0 ? 0 : (cap > 100 ? 100 : cap);
        }
        fclose(fc);

        FILE *fs = fopen(spath, "r");
        if (fs) {
            char st[32] = { 0 };
            if (fgets(st, sizeof(st), fs)) {
                si->bat_charging = (strncmp(st, "Charging", 8) == 0 ||
                                    strncmp(st, "Full", 4) == 0);
            }
            fclose(fs);
        }
        break;
    }
    closedir(dir);
}

static void read_volume_wpctl(struct stb_sysinfo *si) {
    FILE *p = popen("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", "r");
    if (!p) return;
    char line[128] = { 0 };
    if (fgets(line, sizeof(line), p)) {
        double v = 0.0;
        if (sscanf(line, "Volume: %lf", &v) == 1) {
            si->has_volume = true;
            int pct = (int)(v * 100.0 + 0.5);
            if (pct < 0) pct = 0;
            if (pct > 150) pct = 150;
            si->vol_pct = pct;
            si->vol_muted = (strstr(line, "MUTED") != NULL);
        }
    }
    pclose(p);
}

void stb_sysinfo_init(struct stb_sysinfo *si) {
    memset(si, 0, sizeof(*si));
    stb_sysinfo_update(si, true);
}

void stb_sysinfo_update(struct stb_sysinfo *si, bool probe_volume) {
    if (!si) return;
    read_cpu(si);
    read_mem(si);
    read_net(si);
    read_battery(si);
    if (probe_volume) {
        read_volume_wpctl(si);
    }
}

void stb_sysinfo_adjust_volume(struct stb_sysinfo *si, int delta_pct) {
    if (!si || delta_pct == 0) return;
    char cmd[96];
    int amt = delta_pct > 0 ? delta_pct : -delta_pct;
    snprintf(cmd, sizeof(cmd),
             "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %d%%%c >/dev/null 2>&1",
             amt, delta_pct > 0 ? '+' : '-');
    if (system(cmd) == 0) {
        read_volume_wpctl(si);
    }
}

void stb_sysinfo_toggle_mute(struct stb_sysinfo *si) {
    if (!si) return;
    if (system("wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle >/dev/null 2>&1") == 0) {
        read_volume_wpctl(si);
    }
}
