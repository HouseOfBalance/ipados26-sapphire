/*
 * toolsd: root helper daemon for SapphireTools.app (launched by launchd as root).
 * Listens on /var/run/sapphire-toolsd.sock (0666; peers restricted to uid 0 or 501)
 * and executes allowlisted privileged operations on behalf of the GUI app:
 *   SYSCTL_SET <name> <value>   (only kern.sweet_* and kern.hakios.*)
 *   WRITE_METAL_ARGS [content]  (writes /var/tmp/metal.args safely & atomically)
 *   KILL <proc1> [proc2 ...]    (only allowlisted daemons, exact p_comm match)
 *   SSH_START / SSH_STOP
 *   REBOOT
 *   DMESG                       (returns sweetlog / dmesg tail)
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
extern int reboot(int howto);
#ifndef RB_AUTOBOOT
#define RB_AUTOBOOT 0
#endif
#ifndef SZOMB
#define SZOMB 5
#endif

#define SOCK_PATH       "/var/run/sapphire-toolsd.sock"
#define METAL_ARGS_PATH "/var/tmp/metal.args"
#define SWEETLOG_PATH   "/var/log/sweetlog.txt"
#define DMESG_MAX_BYTES (64 * 1024)

static void write_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t w = write(fd, p, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (w == 0) break;
        p += (size_t)w;
        len -= (size_t)w;
    }
}

static int allowed_sysctl(const char *name) {
    return strncmp(name, "kern.sweet_", 11) == 0 ||
           strncmp(name, "kern.hakios.", 12) == 0;
}

static int allowed_proc(const char *name) {
    static const char *const kAllowed[] = {
        "backboardd", "SpringBoard", "fpd", "faced", "btmonitor",
        "vibd", "thermald", "sensord", "mediaserverd",
        "CommCenter", "wifid", "bluetoothd", "camd",
        "sshd", "dropbear", "sharingd", NULL
    };
    for (int i = 0; kAllowed[i]; i++) {
        if (strcmp(name, kAllowed[i]) == 0) return 1;
    }
    return 0;
}

static void kill_by_name(const char *target) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0) return;
    sz += 16 * sizeof(struct kinfo_proc);
    struct kinfo_proc *procs = malloc(sz);
    if (!procs) return;
    if (sysctl(mib, 4, procs, &sz, NULL, 0) == 0) {
        size_t n = sz / sizeof(struct kinfo_proc);
        pid_t self = getpid();
        for (size_t i = 0; i < n; i++) {
            if (procs[i].kp_proc.p_stat == SZOMB) continue;
            if (strcmp(procs[i].kp_proc.p_comm, target) == 0) {
                pid_t pid = procs[i].kp_proc.p_pid;
                if (pid > 1 && pid != self) {
                    kill(pid, SIGKILL);
                }
            }
        }
    }
    free(procs);
}

static int read_sweetlog_tail(char **out_buf, size_t *out_len) {
    int fd = open(SWEETLOG_PATH, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return -1;
    }
    off_t start = 0;
    bool cut = false;
    if (st.st_size > (off_t)DMESG_MAX_BYTES) {
        start = st.st_size - (off_t)DMESG_MAX_BYTES;
        cut = true;
    }
    size_t want = (size_t)(st.st_size - start);
    char *buf = malloc(want + 1);
    if (!buf) {
        close(fd);
        return -1;
    }
    ssize_t r = pread(fd, buf, want, start);
    close(fd);
    if (r <= 0) {
        free(buf);
        return -1;
    }
    buf[r] = '\0';
    char *p = buf;
    size_t len = (size_t)r;
    if (cut) {
        char *nl = memchr(buf, '\n', len);
        if (nl && (size_t)(nl - buf + 1) < len) {
            size_t skip = (size_t)(nl - buf + 1);
            p += skip;
            len -= skip;
            memmove(buf, p, len + 1);
        }
    }
    *out_buf = buf;
    *out_len = len;
    return 0;
}

static int run_dmesg_capture(char **out_buf, size_t *out_len) {
    static const char *const kBins[] = {
        "/sbin/dmesg", "/usr/sbin/dmesg", "/usr/bin/dmesg",
        "/var/jb/usr/sbin/dmesg", "/var/jb/usr/bin/dmesg", NULL
    };
    for (int i = 0; kBins[i]; i++) {
        if (access(kBins[i], X_OK) != 0) continue;
        int pfd[2];
        if (pipe(pfd) != 0) continue;
        fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
        fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);

        char *argv[] = { (char *)kBins[i], NULL };
        pid_t pid = 0;
        int rc = posix_spawn(&pid, kBins[i], &fa, NULL, argv, environ);
        posix_spawn_file_actions_destroy(&fa);
        close(pfd[1]);
        if (rc != 0) {
            close(pfd[0]);
            continue;
        }

        char *buf = malloc(DMESG_MAX_BYTES + 1);
        size_t used = 0;
        struct timespec ts0;
        clock_gettime(CLOCK_MONOTONIC, &ts0);
        int64_t deadline_ms = (int64_t)ts0.tv_sec * 1000 + ts0.tv_nsec / 1000000 + 3000;

        while (buf != NULL) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t left = deadline_ms - ((int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
            if (left <= 0) break;
            struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
            int pr = poll(&pf, 1, (int)left);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) break;
            char chunk[4096];
            ssize_t n = read(pfd[0], chunk, sizeof(chunk));
            if (n <= 0) break;
            if ((size_t)n >= DMESG_MAX_BYTES) {
                memcpy(buf, chunk + ((size_t)n - DMESG_MAX_BYTES), DMESG_MAX_BYTES);
                used = DMESG_MAX_BYTES;
            } else {
                if (used + (size_t)n > DMESG_MAX_BYTES) {
                    size_t drop = (used + (size_t)n) - DMESG_MAX_BYTES;
                    memmove(buf, buf + drop, used - drop);
                    used -= drop;
                }
                memcpy(buf + used, chunk, (size_t)n);
                used += (size_t)n;
            }
        }
        close(pfd[0]);

        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == 0) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        }
        if (buf && used > 0) {
            buf[used] = '\0';
            *out_buf = buf;
            *out_len = used;
            return 0;
        }
        free(buf);
    }
    return -1;
}

static void handle_dmesg(int fd) {
    char *log_buf = NULL;
    size_t log_len = 0;
    if (read_sweetlog_tail(&log_buf, &log_len) == 0 ||
        run_dmesg_capture(&log_buf, &log_len) == 0) {
        write_all(fd, "OK\n", 3);
        if (log_len > 0) {
            write_all(fd, log_buf, log_len);
            if (log_buf[log_len - 1] != '\n') {
                write_all(fd, "\n", 1);
            }
        }
        free(log_buf);
    } else {
        write_all(fd, "ERR ENOENT\n", 11);
    }
}

static void handle_client(int fd) {
    uid_t euid = (uid_t)-1;
    gid_t egid = (gid_t)-1;
    if (getpeereid(fd, &euid, &egid) != 0 || (euid != 0 && euid != 501)) {
        write_all(fd, "ERR EPERM\n", 10);
        return;
    }

    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';

    char resp[512];
    if (strcmp(buf, "PING") == 0 || strncmp(buf, "PING ", 5) == 0) {
        snprintf(resp, sizeof(resp), "OK uid=%d euid=%d\n", (int)getuid(), (int)geteuid());
        write_all(fd, resp, strlen(resp));
    } else if (strncmp(buf, "SYSCTL_SET ", 11) == 0) {
        char *sp = strchr(buf + 11, ' ');
        if (!sp) {
            write_all(fd, "ERR EINVAL\n", 11);
            return;
        }
        *sp = '\0';
        const char *name = buf + 11;
        const char *val = sp + 1;
        if (!allowed_sysctl(name)) {
            write_all(fd, "ERR EPERM\n", 10);
            return;
        }
        char *end = NULL;
        errno = 0;
        long long iv = strtoll(val, &end, 0);
        bool is_num = (*val != '\0' && end != NULL && *end == '\0' && errno == 0);
        int iv32 = (int)iv;
        bool ok = false;
        if (is_num) {
            ok = (sysctlbyname(name, NULL, NULL, &iv32, sizeof(iv32)) == 0 ||
                  sysctlbyname(name, NULL, NULL, &iv, sizeof(iv)) == 0);
        }
        if (!ok) {
            ok = (sysctlbyname(name, NULL, NULL, (void *)val, strlen(val) + 1) == 0 ||
                  sysctlbyname(name, NULL, NULL, (void *)val, strlen(val)) == 0);
        }
        if (ok) {
            write_all(fd, "OK\n", 3);
        } else {
            snprintf(resp, sizeof(resp), "ERR %d %s\n", errno, strerror(errno));
            write_all(fd, resp, strlen(resp));
        }
    } else if (strcmp(buf, "WRITE_METAL_ARGS") == 0 ||
               strncmp(buf, "WRITE_METAL_ARGS\n", 17) == 0 ||
               strncmp(buf, "WRITE_METAL_ARGS ", 17) == 0) {
        const char *body = (buf[16] == '\0') ? "" : (buf + 17);
        while (*body == '\n' || *body == '\r') body++;
        const char *tmp_path = METAL_ARGS_PATH ".tmp";
        unlink(tmp_path);
        int tfd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        if (tfd < 0) {
            snprintf(resp, sizeof(resp), "ERR %d %s\n", errno, strerror(errno));
            write_all(fd, resp, strlen(resp));
            return;
        }
        size_t blen = strlen(body);
        bool write_ok = true;
        if (blen > 0) {
            if (write(tfd, body, blen) != (ssize_t)blen) write_ok = false;
            else if (body[blen - 1] != '\n' && write(tfd, "\n", 1) != 1) write_ok = false;
        }
        (void)fchmod(tfd, 0644);
        (void)fsync(tfd);
        close(tfd);
        if (!write_ok) {
            unlink(tmp_path);
            write_all(fd, "ERR EIO\n", 8);
            return;
        }
        struct stat dst_st;
        if (lstat(METAL_ARGS_PATH, &dst_st) == 0 && S_ISLNK(dst_st.st_mode)) {
            unlink(METAL_ARGS_PATH);
        }
        if (rename(tmp_path, METAL_ARGS_PATH) == 0) {
            write_all(fd, "OK\n", 3);
        } else {
            int e = errno;
            unlink(tmp_path);
            snprintf(resp, sizeof(resp), "ERR %d %s\n", e, strerror(e));
            write_all(fd, resp, strlen(resp));
        }
    } else if (strncmp(buf, "KILL ", 5) == 0) {
        char *p = buf + 5;
        char *tok;
        while ((tok = strsep(&p, " ")) != NULL) {
            if (*tok == '\0') continue;
            if (!allowed_proc(tok)) continue;
            kill_by_name(tok);
        }
        write_all(fd, "OK\n", 3);
    } else if (strcmp(buf, "SSH_START") == 0) {
        const char *bins[] = { "/var/jb/usr/sbin/sshd", "/usr/sbin/sshd", "/usr/local/sbin/sshd", NULL };
        int found = 0, started = 0;
        for (int i = 0; bins[i]; i++) {
            if (access(bins[i], X_OK) != 0) continue;
            found = 1;
            posix_spawn_file_actions_t fa;
            posix_spawn_file_actions_init(&fa);
            posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
            posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
            pid_t pid = 0;
            char *argv[] = { (char *)bins[i], NULL };
            int rc = posix_spawn(&pid, bins[i], &fa, NULL, argv, environ);
            posix_spawn_file_actions_destroy(&fa);
            if (rc == 0) {
                int st = 0;
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
                    started = 1;
                    break;
                }
            }
        }
        if (started) write_all(fd, "OK\n", 3);
        else if (found) write_all(fd, "ERR sshd failed\n", 16);
        else write_all(fd, "ERR sshd not found\n", 19);
    } else if (strcmp(buf, "SSH_STOP") == 0) {
        kill_by_name("sshd");
        kill_by_name("dropbear");
        write_all(fd, "OK\n", 3);
    } else if (strcmp(buf, "DMESG") == 0 || strncmp(buf, "DMESG ", 6) == 0) {
        handle_dmesg(fd);
    } else if (strcmp(buf, "REBOOT") == 0) {
        write_all(fd, "OK\n", 3);
        sync();
        reboot(RB_AUTOBOOT);
    } else {
        write_all(fd, "ERR UNKNOWN\n", 12);
    }
}

static void mkdir_p_mobile(const char *dir) {
    char tmp[512];
    size_t len = strlen(dir);
    if (len == 0 || len >= sizeof(tmp)) return;
    memcpy(tmp, dir, len + 1);
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) == 0) {
                (void)chown(tmp, 501, 501);
                (void)chmod(tmp, 0755);
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) == 0) {
        (void)chown(tmp, 501, 501);
    }
    (void)chmod(tmp, 0755);
    (void)chown(tmp, 501, 501);
}

static void write_mc_meta_root(const char *dir, const char *build) {
    char path[640], xml[512];
    struct stat st;
    mkdir_p_mobile(dir);
    snprintf(path, sizeof(path), "%s/MCMeta.plist", dir);
    if (stat(path, &st) == 0 && st.st_size > 32) {
        (void)chown(path, 501, 501);
        (void)chmod(path, 0644);
        return;
    }
    int n = snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>LastMigratedBuild</key>\n"
        "\t<string>%s</string>\n"
        "\t<key>LastMDMMigratedBuild</key>\n"
        "\t<string>%s</string>\n"
        "</dict>\n"
        "</plist>\n", build, build);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        write_all(fd, xml, (size_t)n);
        close(fd);
        (void)chown(path, 501, 501);
        (void)chmod(path, 0644);
    }
}

static bool file_has_substr(const char *path, const char *needle) {
    char buf[8192];
    size_t nlen = strlen(needle);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t r = read(fd, buf, sizeof(buf));
    close(fd);
    if (r <= 0 || (size_t)r < nlen) return false;
    for (size_t i = 0; i + nlen <= (size_t)r; i++) {
        if (memcmp(buf + i, needle, nlen) == 0) return true;
    }
    return false;
}

static void seed_mc_meta_everywhere(void) {
    char build[32] = "23B85";
    size_t bsz = sizeof(build) - 1;
    (void)sysctlbyname("kern.osversion", build, &bsz, NULL, 0);

    static const char *const kFixedDirs[] = {
        "/private/var/mobile/Library/ConfigurationProfiles",
        "/private/var/mobile/Library/ConfigurationProfiles/UserSettings",
        "/private/var/mobile/Library/ConfigurationProfiles/PublicInfo",
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles",
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/UserSettings",
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/PublicInfo",
        NULL
    };
    for (int i = 0; kFixedDirs[i]; i++) {
        write_mc_meta_root(kFixedDirs[i], build);
    }

    DIR *d = opendir("/private/var/containers/Shared/SystemGroup");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char meta[512], cp[512], us[560], pi[560];
            struct stat st;
            snprintf(meta, sizeof(meta),
                "/private/var/containers/Shared/SystemGroup/%s/.com.apple.mobile_container_manager.metadata.plist",
                de->d_name);
            snprintf(cp, sizeof(cp),
                "/private/var/containers/Shared/SystemGroup/%s/Library/ConfigurationProfiles",
                de->d_name);
            if (strcmp(de->d_name, "systemgroup.com.apple.configurationprofiles") != 0 &&
                stat(cp, &st) != 0 &&
                !file_has_substr(meta, "configurationprofiles")) {
                continue;
            }
            snprintf(us, sizeof(us), "%s/UserSettings", cp);
            snprintf(pi, sizeof(pi), "%s/PublicInfo", cp);
            write_mc_meta_root(cp, build);
            write_mc_meta_root(us, build);
            write_mc_meta_root(pi, build);
        }
        closedir(d);
    }
}

static void rm_tree_contents(const char *dir, int depth) {
    if (depth > 6) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[768];
        snprintf(child, sizeof(child), "%s/%s", dir, de->d_name);
        struct stat st;
        if (lstat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            rm_tree_contents(child, depth + 1);
            (void)rmdir(child);
        } else {
            (void)unlink(child);
        }
    }
    closedir(d);
}

static void purge_stale_icon_caches_once(void) {
    const char *marker = "/private/var/db/.hakios-iconcache-v3";
    struct stat st;
    if (stat(marker, &st) == 0) return;

    rm_tree_contents("/private/var/mobile/Library/Caches/com.apple.IconsCache", 0);

    const char *roots[] = {
        "/private/var/containers/Shared/SystemGroup",
        "/private/var/containers/Data/System",
        NULL
    };
    for (int r = 0; roots[r]; r++) {
        DIR *d = opendir(roots[r]);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char c1[640], c2[640];
            snprintf(c1, sizeof(c1), "%s/%s/Library/Caches/com.apple.IconsCache", roots[r], de->d_name);
            snprintf(c2, sizeof(c2), "%s/%s/Library/Caches/com.apple.iconservices.store", roots[r], de->d_name);
            rm_tree_contents(c1, 0);
            rm_tree_contents(c2, 0);
        }
        closedir(d);
    }

    int fd = open(marker, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        write_all(fd, "v3\n", 3);
        close(fd);
    }
    kill_by_name("iconservicesagent");
}

static void copy_if_present(const char *src, const char *dst) {
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return;
    struct stat st;
    if (fstat(in_fd, &st) != 0 || st.st_size <= 0) {
        close(in_fd);
        return;
    }
    struct stat dst_st;
    if (stat(dst, &dst_st) == 0 && dst_st.st_size == st.st_size) {
        close(in_fd);
        return;
    }
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd >= 0) {
        char buf[16384];
        ssize_t r;
        while ((r = read(in_fd, buf, sizeof(buf))) > 0) {
            write_all(out_fd, buf, (size_t)r);
        }
        close(out_fd);
    }
    close(in_fd);
}

static int pmic_spmi_read(unsigned sid, unsigned addr, uint8_t *out) {
    uint64_t v = (1ull << 56) | ((uint64_t)sid << 48) | ((uint64_t)addr << 32);
    if (sysctlbyname("kern.sweet_spmi", NULL, NULL, &v, sizeof(v)) != 0) return -1;
    uint64_t r = ~0ull;
    size_t n = sizeof(r);
    if (sysctlbyname("kern.sweet_spmi", &r, &n, NULL, 0) != 0 || r > 0xffu) return -1;
    *out = (uint8_t)r;
    return 0;
}

static int read_pmic_rtc_secs(uint32_t *out) {
    uint8_t ctrl = 0;
    if (pmic_spmi_read(0, 0x6046, &ctrl) != 0 || (ctrl & 0x80u) == 0) return -1;
    for (int t = 0; t < 5; t++) {
        uint8_t a[4], b[4];
        for (int i = 0; i < 4; i++) if (pmic_spmi_read(0, 0x6048 + (unsigned)i, &a[i]) != 0) return -1;
        for (int i = 0; i < 4; i++) if (pmic_spmi_read(0, 0x6048 + (unsigned)i, &b[i]) != 0) return -1;
        if (memcmp(a, b, 4) == 0) {
            *out = (uint32_t)a[0] | ((uint32_t)a[1] << 8) | ((uint32_t)a[2] << 16) | ((uint32_t)a[3] << 24);
            return 0;
        }
    }
    return -1;
}

static void sync_pmic_rtc_clock(void) {
    const long kYear2024 = 1704067200L;
    copy_if_present("/var/tmp/rtc_offset", "/var/root/rtc_offset");
    time_t now = time(NULL);
    uint32_t rtc = 0;
    if (read_pmic_rtc_secs(&rtc) != 0) return;

    if (now < kYear2024) {
        long off = 0;
        FILE *f = fopen("/var/root/rtc_offset", "r");
        if (!f) f = fopen("/var/tmp/rtc_offset", "r");
        if (f) {
            int ok = (fscanf(f, "%ld", &off) == 1);
            fclose(f);
            if (ok && (long)rtc + off > kYear2024) {
                struct timeval tv = { .tv_sec = (time_t)((long)rtc + off), .tv_usec = 0 };
                (void)settimeofday(&tv, NULL);
            }
        }
    } else {
        int fd = open("/var/root/rtc_offset.new", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            char buf[64];
            int n = snprintf(buf, sizeof(buf), "%ld\n", (long)now - (long)rtc);
            if (n > 0) write_all(fd, buf, (size_t)n);
            close(fd);
            (void)rename("/var/root/rtc_offset.new", "/var/root/rtc_offset");
        }
    }
}

static void install_staged_bt_fw_and_defaults(void) {
    int one = 1;
    (void)sysctlbyname("kern.sweet_tap_wake", NULL, NULL, &one, sizeof(one));
    const char max_cmd[] = "max";
    (void)sysctlbyname("kern.sweet_cpufreq", NULL, NULL, max_cmd, sizeof(max_cmd));

    (void)mkdir("/private/var/root", 0755);
    (void)mkdir("/private/var/root/btfw", 0755);
    sync_pmic_rtc_clock();
    copy_if_present("/private/var/tmp/apbtfw11.tlv", "/private/var/root/btfw/apbtfw11.tlv");
    copy_if_present("/private/var/tmp/apnv11.bin",   "/private/var/root/btfw/apnv11.bin");
    copy_if_present("/private/var/tmp/apbtfw10.tlv", "/private/var/root/btfw/apbtfw10.tlv");
    copy_if_present("/private/var/tmp/apnv10.bin",   "/private/var/root/btfw/apnv10.bin");
    copy_if_present("/redwood/share/btfw/apbtfw11.tlv", "/private/var/root/btfw/apbtfw11.tlv");
    copy_if_present("/redwood/share/btfw/apnv11.bin",   "/private/var/root/btfw/apnv11.bin");
}

static void run_cmd_bounded(const char *bin, char *const argv[], int timeout_ms) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    int rc = posix_spawn(&pid, bin, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0 || pid <= 0) return;

    int elapsed = 0, st = 0;
    while (elapsed < timeout_ms) {
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid || w < 0) return;
        usleep(20000);
        elapsed += 20;
    }
    kill(pid, SIGKILL);
    (void)waitpid(pid, &st, 0);
}

static void seed_installcoordination_dirs(void) {
    static const char *const kInstallDirs[] = {
        "/private/var/installd",
        "/private/var/installd/Library",
        "/private/var/installd/Library/Caches",
        "/private/var/installd/Library/Caches/com.apple.mobile.installd.staging",
        "/private/var/installd/Library/Logs",
        "/private/var/installd/Library/Logs/MobileInstallation",
        "/private/var/installd/Library/MobileInstallation",
        "/private/var/installd/Library/MobileInstallation/BackedUpState",
        "/private/var/mobile/Library/Logs",
        "/private/var/mobile/Library/Logs/InstallCoordination",
        "/private/var/mobile/Library/MobileInstallation",
        "/private/var/mobile/Library/Application Support",
        "/private/var/mobile/Library/Application Support/InstallCoordination",
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.installcoordinationd",
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.installcoordinationd/Library",
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.installcoordinationd/Library/InstallCoordination",
        "/private/var/containers/Data/System/com.apple.installcoordinationd",
        "/private/var/containers/Data/System/com.apple.installcoordinationd/Library",
        "/private/var/containers/Data/System/com.apple.installcoordinationd/Library/InstallCoordination",
        NULL
    };
    for (int i = 0; kInstallDirs[i]; i++) {
        mkdir_p_mobile(kInstallDirs[i]);
        (void)chmod(kInstallDirs[i], 0777);
    }
}

static void write_disabled_plist_once(void) {
    /* launchd reads this override DB at boot; written directly so it works even without launchctl */
    static const char *const kLabels[] = {
        "com.apple.fairplayd.A2", "com.apple.fairplayd", "com.apple.networking.wifip2pd",
        "com.apple.wifip2pd", "com.apple.watchdogd", "com.apple.PerfPowerServices",
        "com.apple.email.maild", "com.apple.remotemanagementd", "com.apple.assistantd",
        "com.apple.imagent", "com.apple.MessagesBlastDoorService",
        "com.apple.managedappdistributiond", "com.apple.installcoordinationd",
        "com.apple.ReportCrash", "com.apple.ReportCrash.Jetsam", "com.apple.coresymbolicationd",
        "com.apple.siri.sirittsd", "com.apple.textunderstandingd", "com.apple.searchd",
        "com.apple.spotlightknowledged", "com.apple.mediaanalysisd", "com.apple.photoanalysisd",
        "com.apple.CloudTelemetryService", "com.apple.modelmanagerd", "com.apple.voicebankingd",
        "com.apple.biomesyncd", "com.apple.IntelligencePlatformComputeService",
        "com.apple.FitnessIntelligence", "com.apple.momentsd", "com.apple.weatherd",
        "com.apple.diagnosticextensionsd", "com.apple.wirelessinsightsd", "com.apple.watchpresenced",
        "com.apple.eyereliefd", "com.apple.findmy.findmybeaconingd", "com.apple.tvremoted",
        "com.apple.betaenrollmentd", "com.apple.fitcored", "com.apple.pipelined",
        "com.apple.cloudd", "com.apple.searchpartyd", "com.apple.siriknowledged",
        "com.apple.gamed", "com.apple.appstored", "com.apple.triald",
        "com.apple.suggestd", "com.apple.biomed", "com.apple.momentslited",
        "com.apple.analyticsd", "com.apple.softwareupdated",
        NULL
    };
    const char *dir = "/private/var/db/com.apple.xpc.launchd";
    const char *path = "/private/var/db/com.apple.xpc.launchd/disabled.plist";
    const char *marker = "/private/var/db/.hakios-disabled-plist-v5";
    struct stat st;
    if (stat(marker, &st) == 0) return;
    (void)mkdir("/private/var/db", 0755);
    (void)mkdir(dir, 0755);
    /* keep what is already there (root-tweaks seeds labels too): XML is merged, binary is left alone */
    char *old = NULL;
    size_t old_len = 0;
    int rfd = open(path, O_RDONLY);
    if (rfd >= 0) {
        struct stat rs;
        if (fstat(rfd, &rs) == 0 && rs.st_size > 0 && rs.st_size < (1 << 20)) {
            old = malloc((size_t)rs.st_size + 1);
            if (old) {
                ssize_t got = read(rfd, old, (size_t)rs.st_size);
                old_len = got > 0 ? (size_t)got : 0;
                old[old_len] = '\0';
            }
        }
        close(rfd);
    }
    if (old && old_len && strncmp(old, "bplist", 6) == 0) { free(old); return; }
    char *tail = NULL;
    if (old && old_len) {
        tail = strstr(old, "</dict>");
        for (char *p = tail; p && (p = strstr(p + 1, "</dict>")); ) tail = p;
        if (!tail) { free(old); return; }
    }
    int fd = open("/private/var/db/com.apple.xpc.launchd/disabled.plist.new",
                  O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { free(old); return; }
    const char *head = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<dict>\n";
    if (tail) write_all(fd, old, (size_t)(tail - old));
    else write_all(fd, head, strlen(head));
    for (int i = 0; kLabels[i]; i++) {
        char line[160];
        snprintf(line, sizeof(line), "<key>%s</key>", kLabels[i]);
        if (old && strstr(old, line)) continue;
        int n = snprintf(line, sizeof(line), "\t<key>%s</key>\n\t<true/>\n", kLabels[i]);
        if (n > 0) write_all(fd, line, (size_t)n);
    }
    if (tail) write_all(fd, tail, strlen(tail));
    else write_all(fd, "</dict>\n</plist>\n", 17);
    close(fd);
    free(old);
    if (rename("/private/var/db/com.apple.xpc.launchd/disabled.plist.new", path) == 0) {
        int m = open(marker, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (m >= 0) close(m);
    }
}

static void quiet_crashloop_daemons_once(void) {
    write_disabled_plist_once();
    static const char *const kLctl[] = {
        "/var/jb/usr/bin/launchctl", "/usr/bin/launchctl", "/bin/launchctl",
        "/sbin/launchctl", "/var/jb/bin/launchctl", NULL
    };
    const char *lctl = NULL;
    for (int i = 0; kLctl[i]; i++)
        if (access(kLctl[i], X_OK) == 0) { lctl = kLctl[i]; break; }
    if (!lctl) return;

    static const char *const kNoisyJobs[] = {
        "system/com.apple.fairplayd.A2",
        "system/com.apple.fairplayd",
        "system/com.apple.networking.wifip2pd",
        "system/com.apple.wifip2pd",
        "system/com.apple.watchdogd",
        "system/com.apple.PerfPowerServices",
        "system/com.apple.email.maild",
        "system/com.apple.remotemanagementd",
        "system/com.apple.assistantd",
        "system/com.apple.imagent",
        "system/com.apple.MessagesBlastDoorService",
        "user/501/com.apple.MessagesBlastDoorService",
        "system/com.apple.managedappdistributiond",
        "user/501/com.apple.managedappdistributiond",
        "system/com.apple.installcoordinationd",
        "user/501/com.apple.installcoordinationd",
        "system/com.apple.ReportCrash",
        "user/501/com.apple.ReportCrash",
        "system/com.apple.coresymbolicationd",
        "system/com.apple.textunderstandingd",
        "system/com.apple.biomesyncd",
        "system/com.apple.cloudd",
        "user/501/com.apple.cloudd",
        "system/com.apple.searchpartyd",
        "user/501/com.apple.searchpartyd",
        "user/501/com.apple.siriknowledged",
        "user/501/com.apple.gamed",
        "system/com.apple.appstored",
        "user/501/com.apple.appstored",
        "system/com.apple.triald",
        "user/501/com.apple.triald",
        "user/501/com.apple.suggestd",
        "system/com.apple.biomed",
        "user/501/com.apple.biomed",
        "user/501/com.apple.momentslited",
        NULL
    };
    const char *marker = "/private/var/db/.hakios-quiet-daemons-v4";
    struct stat st;
    bool need_disable = (stat(marker, &st) != 0);

    for (int i = 0; kNoisyJobs[i]; i++) {
        if (need_disable) {
            char *dis_argv[] = { (char *)lctl, "disable", (char *)kNoisyJobs[i], NULL };
            run_cmd_bounded(lctl, dis_argv, 250);
        }
        char *out_argv[] = { (char *)lctl, "bootout", (char *)kNoisyJobs[i], NULL };
        run_cmd_bounded(lctl, out_argv, 250);
    }
    if (need_disable) {
        int fd = open(marker, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            write_all(fd, "v3\n", 3);
            close(fd);
        }
    }
}

static void *boot_maint_thread(void *arg) {
    (void)arg;
    quiet_crashloop_daemons_once();
    static const unsigned delays[] = { 3, 5, 7, 15 };
    for (size_t i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
        sleep(delays[i]);
        seed_mc_meta_everywhere();
    }
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    /* Boost Gold cluster to 2803 MHz and enable tap-to-wake immediately before any I/O */
    install_staged_bt_fw_and_defaults();
    write_disabled_plist_once();
    seed_installcoordination_dirs();
    seed_mc_meta_everywhere();
    purge_stale_icon_caches_once();

    pthread_t bg_tid;
    if (pthread_create(&bg_tid, NULL, boot_maint_thread, NULL) == 0) {
        pthread_detach(bg_tid);
    }

    unlink(SOCK_PATH);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) return 1;
    fcntl(srv, F_SETFD, FD_CLOEXEC);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path));

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) return 1;
    chmod(SOCK_PATH, 0666);
    if (listen(srv, 8) != 0) return 1;

    for (;;) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) continue;
        fcntl(c, F_SETFD, FD_CLOEXEC);
        int one = 1;
        setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        handle_client(c);
        close(c);
    }
    return 0;
}
