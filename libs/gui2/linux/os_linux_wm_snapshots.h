// Included by os_linux_wm.c (keeps os_linux_wm.c under the 800-line cap).
// ---- Hyprland window snapshots and actions for the workspace view ----
#include <spawn.h>

#define WM_SNAP_MAX        64u
#define WM_SNAP_TIMEOUT_MS 1500
// Hyprland stalls for about 30 ms while it copies the windows, so let the panel appear first.
#define WM_SNAP_DELAY_MS   300
#define WM_SNAP_DIR        "switchblade-windows"

extern char **environ;

static struct {
    pthread_mutex_t mu;
    bool            busy;
    char            prefix[320];
} g_wm_snap = { .mu = PTHREAD_MUTEX_INITIALIZER };

static bool wm_is_hex_id(const char *s) {
    size_t n = strlen(s);
    return n > 0 && n <= 32 && strspn(s, "0123456789abcdefABCDEF") == n;
}

static pid_t wm_snap_spawn(const char *id, const char *path) {
    char *argv[] = { "grim", "-s", "0.2", "-l", "1", "-T", (char *)id, (char *)path, NULL };
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = -1;
    if (posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ) != 0) pid = -1;
    posix_spawn_file_actions_destroy(&fa);
    return pid;
}

static void wm_snap_wait(pid_t *pids, uint32_t n) {
    for (int waited = 0;; waited += 10) {
        bool running = false;
        for (uint32_t i = 0; i < n; i++) {
            if (pids[i] <= 0) continue;
            if (waited >= WM_SNAP_TIMEOUT_MS) kill(pids[i], SIGKILL);
            if (waitpid(pids[i], NULL, waited >= WM_SNAP_TIMEOUT_MS ? 0 : WNOHANG) == 0) running = true;
            else pids[i] = 0;
        }
        if (!running) return;
        nanosleep(&(struct timespec){ .tv_nsec = 10000000L }, NULL);
    }
}

static void wm_snap_remove_old(const char *dir, const char *keep) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.' && strncmp(de->d_name, keep, strlen(keep)) != 0) unlinkat(dirfd(d), de->d_name, 0);
    }
    closedir(d);
}

// Captures every window with grim into <runtime dir>/switchblade-windows/<generation>-<stableId>.png.
static void *wm_snap_run(void *arg) {
    uint64_t host = (uint64_t)(uintptr_t)arg;
    nanosleep(&(struct timespec){ .tv_nsec = WM_SNAP_DELAY_MS * 1000000L }, NULL);
    const char *rt = getenv("XDG_RUNTIME_DIR");
    char dir[256], gen[32], prefix[sizeof(g_wm_snap.prefix)] = { 0 };
    const size_t cap = 262144u;
    char *buf = malloc(cap);
    int dn = snprintf(dir, sizeof(dir), "%s/" WM_SNAP_DIR, rt ? rt : "");
    if (buf && rt && rt[0] == '/' && dn > 0 && (size_t)dn < sizeof(dir) && os_lin_mkdir_p_0700(dir)) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        snprintf(gen, sizeof(gen), "%lld%03ld-", (long long)ts.tv_sec, ts.tv_nsec / 1000000L);
        snprintf(prefix, sizeof(prefix), "%s/%s", dir, gen);

        pid_t pids[WM_SNAP_MAX];
        uint32_t n = 0;
        const char *p = buf, *end = buf + wm_hypr_request("j/clients", buf, cap);
        p = wm_json_ws(p, end);
        if (p < end && *p == '[') p = wm_json_ws(p + 1, end);
        while (p && p < end && *p == '{' && n < WM_SNAP_MAX) {
            char id[64] = { 0 }, cls[128] = { 0 }, path[400];
            wm_json_obj_pair(p, end, "stableId", id, sizeof(id), "class", cls, sizeof(cls));
            if (wm_is_hex_id(id) && strcmp(cls, "switchblade") != 0) {
                snprintf(path, sizeof(path), "%s%s.png", prefix, id);
                pid_t pid = wm_snap_spawn(id, path);
                if (pid > 0) pids[n++] = pid;
            }
            p = wm_json_skip(p, end, 0);
            if (!p) break;
            p = wm_json_ws(p, end);
            if (p < end && *p == ',') p = wm_json_ws(p + 1, end);
        }
        wm_snap_wait(pids, n);
        wm_snap_remove_old(dir, gen);
    }
    free(buf);
    pthread_mutex_lock(&g_wm_snap.mu);
    if (prefix[0]) memcpy(g_wm_snap.prefix, prefix, sizeof(prefix));
    g_wm_snap.busy = false;
    pthread_mutex_unlock(&g_wm_snap.mu);
    gui2_linux_shell_post_menu(host, SWITCHBLADE_MENU_WINDOWS_READY, 0);
    return NULL;
}

static uint64_t g_wm_events_host;

// Posts WINDOWS_READY whenever Hyprland reports a workspace or window change.
static void *wm_events_run(void *arg) {
    (void)arg;
    const char *rt = getenv("XDG_RUNTIME_DIR"), *his = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    char path[256];
    int n = snprintf(path, sizeof(path), "%s/hypr/%s/.socket2.sock", rt ? rt : "", his ? his : "");
    int fd = n > 0 && (size_t)n < sizeof(path) ? wm_unix_connect(path) : -1;
    FILE *f = fd >= 0 ? fdopen(fd, "r") : NULL;
    if (!f) {
        if (fd >= 0) close(fd);
        return NULL;
    }
    static const char *const names[] = { "workspacev2>>", "focusedmonv2>>", "openwindow>>", "closewindow>>", "movewindowv2>>" };
    // wm_unix_connect sets a one second timeout; events may be hours apart.
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &(struct timeval){ 0 }, sizeof(struct timeval));
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) > 0) {
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            if (strncmp(line, names[i], strlen(names[i])) != 0) continue;
            gui2_linux_shell_post_menu(g_wm_events_host, SWITCHBLADE_MENU_WINDOWS_READY, 0);
            break;
        }
    }
    free(line);
    fclose(f);
    return NULL;
}

static void wm_events_start(void) {
    pthread_t th;
    if (pthread_create(&th, NULL, wm_events_run, NULL) == 0) pthread_detach(th);
}

uint64_t switchblade_mac_windows_request(uint64_t host) {
    if (gui2_linux_shell_is_headless(host) || wm_backend() != WM_HYPRLAND) return 0;
    static pthread_once_t events_once = PTHREAD_ONCE_INIT;
    g_wm_events_host = host;
    pthread_once(&events_once, wm_events_start);
    if (!os_lin_has_cmd("grim")) return 0;
    pthread_mutex_lock(&g_wm_snap.mu);
    bool start = !g_wm_snap.busy;
    if (start) {
        pthread_t th;
        g_wm_snap.busy = pthread_create(&th, NULL, wm_snap_run, (void *)(uintptr_t)host) == 0;
        if (g_wm_snap.busy) pthread_detach(th);
    }
    bool busy = g_wm_snap.busy;
    pthread_mutex_unlock(&g_wm_snap.mu);
    return busy ? 1u : 0u;
}

// The path prefix of the newest finished snapshots; append "<stableId>.png".
uint64_t switchblade_mac_windows_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (gui2_linux_shell_is_headless(host) || !buf) return 0;
    pthread_mutex_lock(&g_wm_snap.mu);
    size_t n = strlen(g_wm_snap.prefix);
    if (n > cap) n = 0;
    memcpy(buf, g_wm_snap.prefix, n);
    pthread_mutex_unlock(&g_wm_snap.mu);
    return (uint64_t)n;
}

// The active Hyprland workspace, or 0 for a named one, another compositor or an error.
int64_t os_lin_hypr_workspace(void) {
    if (wm_backend() != WM_HYPRLAND) return 0;
    char buf[2048];
    size_t n = wm_hypr_request("j/activeworkspace", buf, sizeof(buf) - 1u);
    buf[n] = '\0';
    const char *id = strstr(buf, "\"id\":");
    long long v = id ? strtoll(id + 5, NULL, 10) : 0;
    return v > 0 ? (int64_t)v : 0;
}

void os_lin_hypr_workspace_focus(int64_t id) {
    char cmd[96], reply[64];
    snprintf(cmd, sizeof(cmd), "dispatch hl.dsp.focus({ workspace = %" PRId64 " })", id);
    (void)wm_hypr_request(cmd, reply, sizeof(reply));
}

// Hyprland's Lua config takes dispatchers as Lua expressions.
uint64_t switchblade_mac_windows_action(uint64_t host, uint64_t wid, uint64_t pid, uint64_t op) {
    if (gui2_linux_shell_is_headless(host) || wm_backend() != WM_HYPRLAND) return 0;
    char cmd[160], reply[256] = { 0 };
    switch (op) {
        case SWITCHBLADE_WIN_OP_FOCUS:
            snprintf(cmd, sizeof(cmd), "dispatch hl.dsp.focus({ window = \"address:0x%" PRIx64 "\" })", wid);
            break;
        case SWITCHBLADE_WIN_OP_CLOSE:
            snprintf(cmd, sizeof(cmd), "dispatch hl.dsp.window.close({ window = \"address:0x%" PRIx64 "\" })", wid);
            break;
        case SWITCHBLADE_WIN_OP_WORKSPACE:
            snprintf(cmd, sizeof(cmd), "dispatch hl.dsp.focus({ workspace = %" PRIu64 " })", wid);
            break;
        case SWITCHBLADE_WIN_OP_QUIT:
            return pid > 1 && pid <= INT32_MAX && pid != (uint64_t)getpid() && kill((pid_t)pid, SIGTERM) == 0 ? 1u : 0u;
        default:
            return 0;
    }
    return wm_hypr_request(cmd, reply, sizeof(reply) - 1u) > 0 && strncmp(reply, "ok", 2) == 0 ? 1u : 0u;
}
