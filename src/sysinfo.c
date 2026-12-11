#include "scrolltb.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define STB_WPCTL_TIMEOUT_MS 2000u

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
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

static bool parse_wpctl_output(struct stb_sysinfo *si, const char *buf) {
    double v = 0.0;
    if (sscanf(buf, "Volume: %lf", &v) != 1) return false;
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

static bool spawn_wpctl(struct stb_sysinfo *si, char *const argv[], enum stb_vol_op op) {
    if (!si || si->vol_pid > 0) return false;

    int pfd[2];
    if (pipe(pfd) != 0) return false;

    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);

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
        sigset_t sigdef;
        sigemptyset(&sigdef);
        sigaddset(&sigdef, SIGPIPE);
        (void)posix_spawnattr_setsigdefault(&attr, &sigdef);
        (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
    }

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, "wpctl", &fa, has_attr ? &attr : NULL, argv, environ);
    if (has_attr) posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    if (devnull >= 0) close(devnull);

    if (rc != 0 || pid <= 0) {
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

void stb_sysinfo_init(struct stb_sysinfo *si) {
    memset(si, 0, sizeof(*si));
    si->vol_fd = -1;
    si->vol_pid = -1;
    stb_sysinfo_update(si, false);
}

void stb_sysinfo_destroy(struct stb_sysinfo *si) {
    if (!si) return;
    if (si->vol_fd >= 0) {
        close(si->vol_fd);
        si->vol_fd = -1;
    }
    if (si->vol_pid > 0) {
        (void)kill(si->vol_pid, SIGKILL);
        (void)waitpid(si->vol_pid, NULL, WNOHANG);
        si->vol_pid = -1;
    }
    si->vol_op = STB_VOL_IDLE;
}

void stb_sysinfo_probe_volume_async(struct stb_sysinfo *si) {
    if (!si) return;
    if (si->vol_pid > 0) {
        if (si->vol_op == STB_VOL_SET) {
            si->vol_refresh_pending = true;
        }
        return;
    }
    char *argv[] = { "wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@", NULL };
    (void)spawn_wpctl(si, argv, STB_VOL_GET);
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

            if (finished_op == STB_VOL_GET && si->vol_buf_len > 0) {
                changed = parse_wpctl_output(si, si->vol_buf);
            }

            if (si->vol_pending_mute) {
                si->vol_pending_mute = false;
                stb_sysinfo_toggle_mute(si);
            } else if (si->vol_pending_delta != 0) {
                int delta = si->vol_pending_delta;
                si->vol_pending_delta = 0;
                stb_sysinfo_adjust_volume(si, delta);
            } else if (si->vol_refresh_pending) {
                si->vol_refresh_pending = false;
                stb_sysinfo_probe_volume_async(si);
            }
        } else if (r == 0 && si->vol_deadline_ms > 0 && monotonic_ms() >= si->vol_deadline_ms) {
            (void)kill(si->vol_pid, SIGKILL);
            if (si->vol_fd >= 0) {
                close(si->vol_fd);
                si->vol_fd = -1;
            }
            si->vol_op = STB_VOL_IDLE;
            si->vol_deadline_ms = 0;
            si->vol_refresh_pending = false;
            si->vol_pending_delta = 0;
            si->vol_pending_mute = false;
            pid_t r2 = waitpid(si->vol_pid, &status, WNOHANG);
            if (r2 == si->vol_pid || (r2 < 0 && errno == ECHILD)) {
                si->vol_pid = -1;
            }
        }
    }

    return changed;
}

void stb_sysinfo_update(struct stb_sysinfo *si, bool probe_volume) {
    if (!si) return;
    read_cpu(si);
    read_mem(si);
    read_net(si);
    read_battery(si);
    if (probe_volume) {
        stb_sysinfo_probe_volume_async(si);
    }
}

void stb_sysinfo_adjust_volume(struct stb_sysinfo *si, int delta_pct) {
    if (!si || delta_pct == 0) return;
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
    if (!si) return;
    if (si->vol_pid > 0) {
        si->vol_pending_mute = !si->vol_pending_mute;
        return;
    }
    char *argv[] = { "wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle", NULL };
    if (spawn_wpctl(si, argv, STB_VOL_SET)) {
        si->vol_refresh_pending = true;
    }
}
