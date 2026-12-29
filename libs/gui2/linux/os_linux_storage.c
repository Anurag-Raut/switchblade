// Linux Storage service. Wire format and limits match libs/switchblade_host/mac/storage_mac.m:
// one cancellable walk per selected folder, with only the largest two levels crossing into the launcher.
#include "os_linux_internal.h"
#include <inttypes.h>
#include <linux/openat2.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>

#define STORAGE_ROWS     512u
#define STORAGE_CHILDREN 12u
#define STORAGE_HELPERS  5
#define STORAGE_DEPTH    256u
#define STORAGE_BATCH    512u

static struct {
    pthread_mutex_t mu;
    uint64_t        seq;
    char           *text;
    size_t          len;
} g_storage = { .mu = PTHREAD_MUTEX_INITIALIZER };

typedef struct StorageEntry {
    struct StorageEntry  *next_folder;
    struct StorageEntry **children;
    uint32_t              child_count;
    bool                  folder;
    uint64_t              bytes, inode;
    char                  name[];
} StorageEntry;

typedef struct { uint64_t bytes, count, skipped, denied, unreadable, deep; } StorageDelta;

typedef struct {
    int           fd;
    unsigned      depth;
    StorageEntry *row, *child;
} StorageJob;

typedef struct {
    uint64_t        host, seq, available, entries, next_update_ns;
    dev_t           device;
    char           *root;
    const char     *home;
    bool            failed, finished;
    StorageDelta    sum;
    StorageEntry   *rows[STORAGE_ROWS];
    uint32_t        row_count;
    StorageEntry   *folders;
    uint64_t       *links;
    size_t          link_cap, link_count;
    pthread_mutex_t mu;
    pthread_cond_t  work, idle_changed;
    StorageJob      jobs[STORAGE_HELPERS];
    int             queued, idle, helpers;
} StorageScan;

typedef struct {
    uint64_t bytes, inode;
    dev_t    device;
    bool     folder, regular, linked, mount;
} StorageLeaf;

static uint64_t storage_next_seq(void) {
    pthread_mutex_lock(&g_storage.mu);
    uint64_t seq = ++g_storage.seq;
    pthread_mutex_unlock(&g_storage.mu);
    return seq;
}

static bool storage_current(uint64_t seq) {
    pthread_mutex_lock(&g_storage.mu);
    bool current = g_storage.seq == seq;
    pthread_mutex_unlock(&g_storage.mu);
    return current;
}

static void storage_publish(uint64_t host, uint64_t seq, char *text, size_t len) {
    pthread_mutex_lock(&g_storage.mu);
    bool stored = g_storage.seq == seq;
    if (stored) {
        char *old = g_storage.text;
        g_storage.text = text;
        g_storage.len = len;
        text = old;
    }
    pthread_mutex_unlock(&g_storage.mu);
    free(text);
    if (stored) gui2_linux_shell_post_menu(host, SWITCHBLADE_MENU_STORAGE_READY, 0);
}

static bool storage_utf8(const char *name) {
    const unsigned char *p = (const unsigned char *)name;
    while (*p) {
        unsigned n = *p < 0x80u ? 0u : (*p >= 0xC2u && *p <= 0xDFu) ? 1u : (*p & 0xF0u) == 0xE0u ? 2u
                   : (*p >= 0xF0u && *p <= 0xF4u) ? 3u : 4u;
        if (n == 4u) return false;
        if ((*p == 0xE0u && p[1] < 0xA0u) || (*p == 0xEDu && p[1] > 0x9Fu) ||
            (*p == 0xF0u && p[1] < 0x90u) || (*p == 0xF4u && p[1] > 0x8Fu)) return false;
        p++;
        while (n--) if ((*p++ & 0xC0u) != 0x80u) return false;
    }
    return true;
}

static void storage_field(FILE *out, const char *name) {
    for (; *name; name++) {
        switch (*name) {
            case '\\': fputs("\\\\", out); break;
            case '\t': fputs("\\t", out); break;
            case '\r': fputs("\\r", out); break;
            case '\n': fputs("\\n", out); break;
            default: fputc(*name, out);
        }
    }
}

// Cleanup is limited to the user's own files: no hidden configuration, only items inside ~/.cache.
// Returns the path relative to home, or NULL when the item is protected.
static const char *storage_cleanup_path(const char *path, const char *home) {
    size_t n = home ? strlen(home) : 0u;
    while (n > 1u && home[n - 1u] == '/') n--;
    if (n < 2u || strncmp(path, home, n) != 0 || path[n] != '/' || !storage_utf8(path)) return NULL;
    for (const char *p = path; *p; p++) {
        if ((unsigned char)*p < 0x20u || *p == 0x7F) return NULL;
    }
    const char *relative = path + n + 1u;
    static const char *const keep[] = { "desktop", "documents", "downloads", "music", "pictures",
                                        "public", "templates", "videos" };
    if (!strchr(relative, '/')) {
        for (size_t i = 0u; i < sizeof(keep) / sizeof(keep[0]); i++) {
            if (strcasecmp(relative, keep[i]) == 0) return NULL;
        }
    }
    if (relative[0] == '.' && strncmp(relative, ".cache/", 7u) != 0) return NULL;
    for (const char *p = relative;;) {
        size_t len = strcspn(p, "/");
        if (len == 0u || (len == 1u && p[0] == '.') || (len == 2u && p[0] == '.' && p[1] == '.')) return NULL;
        if (!p[len]) return relative;
        p += len + 1u;
    }
}

// Reposition a growing folder in the bounded leaderboard. Returns the entry that did not fit.
static StorageEntry *storage_rank(StorageEntry **rows, uint32_t *count, uint32_t limit, StorageEntry *item) {
    if (*count == limit && item->bytes < rows[limit - 1u]->bytes) return item;
    if (item->folder) {
        for (uint32_t i = 0u; i < *count; i++) {
            if (rows[i] != item) continue;
            if (i == 0u) return NULL;
            memmove(rows + i, rows + i + 1u, (*count - i - 1u) * sizeof(*rows));
            (*count)--;
            break;
        }
    }
    uint32_t lo = 0u, hi = *count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2u;
        StorageEntry *other = rows[mid];
        if (other->bytes > item->bytes || (other->bytes == item->bytes && strcmp(other->name, item->name) <= 0)) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == limit) return item;
    StorageEntry *evicted = *count == limit ? rows[--(*count)] : NULL;
    memmove(rows + lo + 1u, rows + lo, (*count - lo) * sizeof(*rows));
    rows[lo] = item;
    (*count)++;
    return evicted;
}

// Only a screenful crosses the UI boundary during a walk. The complete ranked list follows on completion.
static void storage_snapshot(StorageScan *s, const char *status, const char *measuring) {
    char *text = NULL;
    size_t len = 0u;
    FILE *out = open_memstream(&text, &len);
    if (!out) return;
    fprintf(out, "%" PRIu64 "\t%s\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t",
            s->seq, status, s->sum.bytes, s->sum.count, s->sum.skipped, s->available);
    if (measuring) storage_field(out, measuring);
    else fprintf(out, "%" PRIu64, s->entries);
    if (s->sum.skipped) fprintf(out, "\t%" PRIu64 ":%" PRIu64 ":%" PRIu64, s->sum.denied, s->sum.unreadable, s->sum.deep);
    fputc('\n', out);
    uint32_t limit = measuring && s->row_count > 32u ? 32u : s->row_count;
    for (uint32_t i = 0u; i < limit; i++) {
        const StorageEntry *item = s->rows[i];
        fprintf(out, "row\t%" PRIu64 "\t%d\t", item->bytes, item->folder);
        storage_field(out, item->name);
        if (!measuring && item->inode) {
            char path[PATH_MAX + NAME_MAX + 2];
            int n = snprintf(path, sizeof(path), "%s/%s", s->root, item->name);
            if (n > 0 && (size_t)n < sizeof(path) && storage_cleanup_path(path, s->home)) {
                fprintf(out, "\t%" PRIu64 "\t%" PRIu64, (uint64_t)s->device, item->inode);
            }
        }
        fputc('\n', out);
    }
    for (uint32_t i = 0u; i < limit && i < 48u; i++) {
        for (uint32_t j = 0u; j < s->rows[i]->child_count; j++) {
            const StorageEntry *child = s->rows[i]->children[j];
            fprintf(out, "%u\t%" PRIu64 "\t%d\t", i, child->bytes, child->folder);
            storage_field(out, child->name);
            fputc('\n', out);
        }
    }
    bool ok = !ferror(out);
    if (fclose(out) == 0 && ok) storage_publish(s->host, s->seq, text, len);
    else free(text);
}

static void storage_skip(StorageDelta *delta, int err) {
    delta->skipped++;
    if (err == EACCES || err == EPERM) delta->denied++;
    else delta->unreadable++;
}

// Below the second level, each worker accumulates a batch of metadata without locks or per-file objects.
static void storage_merge(StorageScan *s, StorageEntry *row, StorageEntry *child, StorageDelta delta, bool new_row) {
    StorageEntry *lost_row = NULL, *lost_child = NULL;
    pthread_mutex_lock(&s->mu);
    s->sum.bytes += delta.bytes;
    s->sum.count += delta.count;
    s->sum.skipped += delta.skipped;
    s->sum.denied += delta.denied;
    s->sum.unreadable += delta.unreadable;
    s->sum.deep += delta.deep;
    if (new_row) s->entries++;
    if (row) {
        row->bytes += delta.bytes;
        lost_row = storage_rank(s->rows, &s->row_count, STORAGE_ROWS, row);
        if (child) {
            child->bytes += delta.bytes;
            lost_child = child->bytes ? storage_rank(row->children, &row->child_count, STORAGE_CHILDREN, child) : child;
        }
    }
    uint64_t now = os_lin_mono_ns();
    if (now >= s->next_update_ns && s->row_count && s->sum.bytes) {
        s->next_update_ns = now + 200000000uLL;
        storage_snapshot(s, "scan", row ? row->name : "");
    }
    pthread_mutex_unlock(&s->mu);
    // A folder that falls out is still owned by its running jobs and can re-enter as it grows.
    if (lost_row && !lost_row->folder) free(lost_row);
    if (lost_child && !lost_child->folder) free(lost_child);
}

static size_t storage_link_slot(const uint64_t *links, size_t cap, uint64_t inode) {
    size_t i = (size_t)((inode * 11400714819323198485uLL) >> 20) & (cap - 1u);
    while (links[i] && links[i] != inode) i = (i + 1u) & (cap - 1u);
    return i;
}

// A second name for the same inode is counted as an item, but its blocks are charged only once.
static bool storage_duplicate(StorageScan *s, uint64_t inode) {
    bool duplicate = false;
    pthread_mutex_lock(&s->mu);
    if ((s->link_count + 1u) * 2u > s->link_cap) {
        size_t cap = s->link_cap ? s->link_cap * 2u : 1024u;
        uint64_t *grown = calloc(cap, sizeof(*grown));
        if (grown) {
            for (size_t i = 0u; i < s->link_cap; i++) {
                if (s->links[i]) grown[storage_link_slot(grown, cap, s->links[i])] = s->links[i];
            }
            free(s->links);
            s->links = grown;
            s->link_cap = cap;
        }
    }
    if (s->link_count + 1u < s->link_cap) {
        size_t i = storage_link_slot(s->links, s->link_cap, inode);
        duplicate = s->links[i] == inode;
        if (duplicate) {
            s->sum.count++;
        } else {
            s->links[i] = inode;
            s->link_count++;
        }
    }
    pthread_mutex_unlock(&s->mu);
    return duplicate;
}

static bool storage_stat(int fd, const char *name, StorageLeaf *leaf) {
    struct statx st;
    if (statx(fd, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_STATX_DONT_SYNC,
              STATX_TYPE | STATX_NLINK | STATX_INO | STATX_BLOCKS, &st) != 0) return false;
    *leaf = (StorageLeaf){
        .bytes = st.stx_blocks * 512u, .inode = st.stx_ino, .device = makedev(st.stx_dev_major, st.stx_dev_minor),
        .folder = S_ISDIR(st.stx_mode), .regular = S_ISREG(st.stx_mode), .linked = st.stx_nlink > 1u,
        .mount = (st.stx_attributes & STATX_ATTR_MOUNT_ROOT) != 0,
    };
    return true;
}

static const int storage_open_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

static void storage_descend(StorageScan *s, int fd, unsigned depth, StorageEntry *row, StorageEntry *child, StorageDelta *batch);

static void storage_subtree(StorageScan *s, int fd, unsigned depth, StorageEntry *row, StorageEntry *child) {
    StorageDelta batch = {0};
    storage_descend(s, fd, depth, row, child, &batch);
    if (batch.count || batch.skipped) storage_merge(s, row, child, batch, false);
}

// Never wait for a helper while holding a directory: hand over a subtree only when a helper is idle.
static void storage_schedule(StorageScan *s, int fd, unsigned depth, StorageEntry *row, StorageEntry *child, StorageDelta *batch) {
    pthread_mutex_lock(&s->mu);
    bool handed = s->idle > s->queued;
    if (handed) {
        s->jobs[s->queued++] = (StorageJob){ .fd = fd, .depth = depth, .row = row, .child = child };
        pthread_cond_signal(&s->work);
    }
    pthread_mutex_unlock(&s->mu);
    if (handed) return;
    if (depth <= 2u) storage_subtree(s, fd, depth, row, child);
    else storage_descend(s, fd, depth, row, child, batch);
}

static void *storage_helper(void *arg) {
    StorageScan *s = arg;
    pthread_mutex_lock(&s->mu);
    for (;;) {
        s->idle++;
        pthread_cond_signal(&s->idle_changed);
        while (!s->queued && !s->finished) pthread_cond_wait(&s->work, &s->mu);
        if (!s->queued) break;
        StorageJob job = s->jobs[--s->queued];
        s->idle--;
        pthread_mutex_unlock(&s->mu);
        storage_subtree(s, job.fd, job.depth, job.row, job.child);
        pthread_mutex_lock(&s->mu);
    }
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

static void storage_visible(StorageScan *s, const char *name, const StorageLeaf *leaf, int subdir, unsigned depth, StorageEntry *parent) {
    StorageDelta delta = { .bytes = leaf->bytes, .count = 1u };
    size_t len = strlen(name);
    StorageEntry *item = storage_utf8(name) ? calloc(1u, sizeof(*item) + len + 1u) : NULL;
    if (item && depth == 0u && leaf->folder) {
        item->children = calloc(STORAGE_CHILDREN, sizeof(*item->children));
        if (!item->children) { free(item); item = NULL; }
    }
    if (item) {
        memcpy(item->name, name, len);
        item->folder = leaf->folder;
        item->inode = leaf->regular || leaf->folder ? leaf->inode : 0u;
        if (item->folder) {
            pthread_mutex_lock(&s->mu);
            item->next_folder = s->folders;
            s->folders = item;
            pthread_mutex_unlock(&s->mu);
        }
    }
    // A name the launcher can't show still counts toward its parent and the total.
    StorageEntry *row = depth == 0u ? item : parent;
    StorageEntry *child = depth == 0u ? NULL : item;
    storage_merge(s, row, child, delta, depth == 0u);
    if (subdir >= 0) storage_schedule(s, subdir, depth + 1u, row, child, NULL);
}

static void storage_leaf(StorageScan *s, int fd, const char *name, unsigned depth, StorageEntry *row, StorageEntry *child, StorageDelta *batch) {
    StorageLeaf leaf;
    if (!storage_stat(fd, name, &leaf)) { storage_skip(batch, errno); return; }
    if (leaf.device != s->device || leaf.mount) return;
    int subdir = -1;
    if (leaf.folder) {
        if (depth >= STORAGE_DEPTH) { batch->skipped++; batch->deep++; return; }
        subdir = openat(fd, name, storage_open_flags);
        if (subdir < 0) { storage_skip(batch, errno); return; }
    } else if (leaf.linked && storage_duplicate(s, leaf.inode)) {
        return;
    }
    // Below an unlisted top-level folder there is no row to attach a child to.
    if (depth == 0u || (depth == 1u && row)) {
        storage_visible(s, name, &leaf, subdir, depth, row);
        return;
    }
    batch->bytes += leaf.bytes;
    batch->count++;
    if (batch->count >= STORAGE_BATCH) {
        storage_merge(s, row, child, *batch, false);
        *batch = (StorageDelta){0};
    }
    if (subdir >= 0) storage_schedule(s, subdir, depth + 1u, row, child, batch);
}

static void storage_descend(StorageScan *s, int fd, unsigned depth, StorageEntry *row, StorageEntry *child, StorageDelta *batch) {
    if (!storage_current(s->seq)) { close(fd); return; }
    DIR *dir = fdopendir(fd);
    int err = dir ? 0 : errno;
    if (!dir) close(fd);
    for (unsigned seen = 1u; dir; seen++) {
        errno = 0;
        const struct dirent *e = readdir(dir);
        if (!e) { err = errno; break; }
        if ((seen & 255u) == 0u && !storage_current(s->seq)) break;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        storage_leaf(s, fd, e->d_name, depth, row, child, batch);
    }
    if (dir) closedir(dir);
    if (err) {
        storage_skip(batch, err);
        if (depth == 0u) s->failed = true;
    }
}

static void storage_free(StorageScan *s) {
    for (uint32_t i = 0u; i < s->row_count; i++) {
        if (!s->rows[i]->folder) free(s->rows[i]);
    }
    for (StorageEntry *f = s->folders; f; f = f->next_folder) {
        for (uint32_t i = 0u; i < f->child_count; i++) {
            if (!f->children[i]->folder) free(f->children[i]);
        }
    }
    while (s->folders) {
        StorageEntry *f = s->folders;
        s->folders = f->next_folder;
        free(f->children);
        free(f);
    }
    pthread_cond_destroy(&s->idle_changed);
    pthread_cond_destroy(&s->work);
    pthread_mutex_destroy(&s->mu);
    free(s->links);
    free(s->root);
    free(s);
}

static void *storage_walk(void *arg) {
    StorageScan *s = arg;
    // On Linux this lowers only the calling thread; helpers inherit it.
    (void)setpriority(PRIO_PROCESS, 0, 10);
    int fd = open(s->root, storage_open_flags);
    struct stat base;
    if (fd < 0 || fstat(fd, &base) != 0) {
        storage_skip(&s->sum, errno);
        if (fd >= 0) close(fd);
        storage_snapshot(s, "error", NULL);
        storage_free(s);
        return NULL;
    }
    struct statvfs volume;
    if (fstatvfs(fd, &volume) == 0) s->available = (uint64_t)volume.f_bavail * volume.f_frsize;
    s->device = base.st_dev;
    // "/." is the launcher's Disk root. Below it, cleanup compares ordinary absolute paths.
    if (strncmp(s->root, "/./", 3u) == 0) memmove(s->root, s->root + 2, strlen(s->root) - 1u);
    s->next_update_ns = os_lin_mono_ns() + 75000000uLL;
    pthread_t helpers[STORAGE_HELPERS];
    while (s->helpers < STORAGE_HELPERS && pthread_create(&helpers[s->helpers], NULL, storage_helper, s) == 0) s->helpers++;
    storage_subtree(s, fd, 0u, NULL, NULL);
    pthread_mutex_lock(&s->mu);
    while (s->queued || s->idle < s->helpers) pthread_cond_wait(&s->idle_changed, &s->mu);
    s->finished = true;
    pthread_cond_broadcast(&s->work);
    pthread_mutex_unlock(&s->mu);
    for (int i = 0; i < s->helpers; i++) pthread_join(helpers[i], NULL);
    if (storage_current(s->seq)) storage_snapshot(s, s->failed ? "error" : "done", NULL);
    storage_free(s);
    return NULL;
}

uint64_t switchblade_mac_storage_scan(uint64_t host, const uint8_t *path, uint64_t len) {
    uint64_t seq = storage_next_seq();
    if (!host || !path || !len || len >= PATH_MAX || path[0] != '/' || memchr(path, 0, len)) return 0;
    StorageScan *s = calloc(1u, sizeof(*s));
    if (!s) return 0;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->work, NULL);
    pthread_cond_init(&s->idle_changed, NULL);
    s->host = host;
    s->seq = seq;
    s->home = getenv("HOME");
    s->root = strndup((const char *)path, len);
    pthread_t th;
    if (!s->root || pthread_create(&th, NULL, storage_walk, s) != 0) { storage_free(s); return 0; }
    pthread_detach(th);
    return seq;
}

uint64_t switchblade_mac_storage_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0;
    pthread_mutex_lock(&g_storage.mu);
    size_t n = g_storage.len;
    if (n > cap) {
        n = cap;
        while (n > 0u && g_storage.text[n - 1u] != '\n') n--;
    }
    if (n > 0u) memcpy(buf, g_storage.text, n);
    g_storage.len = 0u;
    pthread_mutex_unlock(&g_storage.mu);
    return n;
}

static bool storage_gio_trash(char *path) {
    char *argv[] = { (char *)"gio", (char *)"trash", (char *)"--", path, NULL };
    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) return false;
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    int status = 0;
    return rc == 0 && os_lin_waitpid_nointr(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// The scan's device and inode travel with the item. Recheck the whole path below home, without
// following links, before moving it.
static bool storage_recycle(char *record, const char *home, int home_fd, const struct stat *home_st) {
    char *f[4];
    for (int i = 0; i < 4; i++) {
        f[i] = i < 3 ? strsep(&record, "\t") : record;
        if (!f[i]) return false;
    }
    if (strcmp(f[2], "0") != 0 && strcmp(f[2], "1") != 0) return false;
    const char *relative = storage_cleanup_path(f[3], home);
    if (!relative) return false;
    struct open_how how = { .flags = O_PATH | O_NOFOLLOW | O_CLOEXEC, .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV };
    int fd = (int)syscall(SYS_openat2, home_fd, relative, &how, sizeof(how));
    if (fd < 0) return false;
    struct stat st;
    char id[64];
    bool ok = fstat(fd, &st) == 0 && st.st_dev == home_st->st_dev && st.st_uid == getuid() &&
              (f[2][0] == '1' ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
    if (ok) {
        snprintf(id, sizeof(id), "%" PRIu64, (uint64_t)st.st_dev);
        ok = strcmp(f[0], id) == 0;
        snprintf(id, sizeof(id), "%" PRIu64, (uint64_t)st.st_ino);
        ok = ok && strcmp(f[1], id) == 0;
    }
    ok = ok && storage_gio_trash(f[3]);
    close(fd);
    return ok;
}

typedef struct { uint64_t host, seq; char *records; } StorageTrash;

static void *storage_trash_run(void *arg) {
    StorageTrash *job = arg;
    const char *home = getenv("HOME");
    int home_fd = home ? open(home, O_PATH | O_DIRECTORY | O_CLOEXEC) : -1;
    struct stat home_st;
    bool ready = home_fd >= 0 && fstat(home_fd, &home_st) == 0;
    char *text = NULL;
    size_t len = 0u;
    FILE *out = open_memstream(&text, &len);
    if (out) {
        fprintf(out, "%" PRIu64 "\ttrash\t", job->seq);
        char *rest = job->records;
        for (char *record; (record = strsep(&rest, "\n"));) {
            fputc(ready && storage_recycle(record, home, home_fd, &home_st) ? '1' : '0', out);
        }
        fputc('\n', out);
        if (fclose(out) == 0) storage_publish(job->host, job->seq, text, len);
        else free(text);
    }
    if (home_fd >= 0) close(home_fd);
    free(job->records);
    free(job);
    return NULL;
}

uint64_t switchblade_mac_storage_trash(uint64_t host, const uint8_t *bytes, uint64_t len) {
    if (!host || !bytes || !len || len > 512u * 1024u || memchr(bytes, 0, len)) return 0;
    size_t records = 1u;
    for (uint64_t i = 0u; i < len; i++) records += bytes[i] == '\n';
    if (records > STORAGE_ROWS || !os_lin_has_cmd("gio")) return 0;
    StorageTrash *job = calloc(1u, sizeof(*job));
    if (!job) return 0;
    job->host = host;
    job->records = strndup((const char *)bytes, len);
    uint64_t seq = job->seq = storage_next_seq();
    pthread_t th;
    if (!job->records || pthread_create(&th, NULL, storage_trash_run, job) != 0) {
        free(job->records);
        free(job);
        return 0;
    }
    pthread_detach(th);
    return seq;
}
