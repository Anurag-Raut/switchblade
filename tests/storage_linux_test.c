// Runs the real Linux Storage service on a temporary home. Run with scripts/test-storage.sh.
#undef NDEBUG
#include "os_linux_internal.h"
#include <assert.h>
#include <ftw.h>
#include <inttypes.h>
#include <semaphore.h>
#include <stdarg.h>

static sem_t wake;
static char  reply[512 * 1024 + 1];

void gui2_linux_shell_post_menu(uint64_t host, int32_t a, int32_t b) {
    assert(host == 1 && a == SWITCHBLADE_MENU_STORAGE_READY && b == 0);
    sem_post(&wake);
}

bool gui2_linux_has_cmd(const char *cmd) { return strcmp(cmd, "gio") == 0 && access("/usr/bin/gio", X_OK) == 0; }

static const char *result(uint64_t seq) {
    char want[4][40];
    static const char *const kinds[] = { "done", "error", "trash" };
    for (int i = 0; i < 3; i++) snprintf(want[i], sizeof(want[i]), "%" PRIu64 "\t%s\t", seq, kinds[i]);
    for (;;) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 10;
        assert(sem_timedwait(&wake, &until) == 0);
        reply[switchblade_mac_storage_read(1, (uint8_t *)reply, sizeof(reply) - 1)] = 0;
        for (int i = 0; i < 3; i++) if (strncmp(reply, want[i], strlen(want[i])) == 0) return reply;
    }
}

static uint64_t start(const char *path) {
    return switchblade_mac_storage_scan(1, (const uint8_t *)path, strlen(path));
}

static const char *scan(const char *path) {
    uint64_t seq = start(path);
    assert(seq);
    return result(seq);
}

__attribute__((format(printf, 1, 2))) static const char *fmt(const char *f, ...) {
    static char bufs[8][PATH_MAX + 512];
    static int at;
    char *b = bufs[at++ & 7];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof(bufs[0]), f, ap);
    va_end(ap);
    return b;
}

static void put(const char *path, size_t bytes) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    for (size_t i = 0; i < bytes; i += 4096) {
        char block[4096];
        memset(block, 'x', sizeof(block));
        assert(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block));
    }
    assert(fsync(fd) == 0 && close(fd) == 0);
}

static uint64_t blocks(const char *path) {
    struct stat st;
    assert(lstat(path, &st) == 0);
    return (uint64_t)st.st_blocks * 512u;
}

static int lines(const char *s) {
    int n = 0;
    for (; *s; s++) n += *s == '\n';
    return n;
}

static int remove_one(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st; (void)type; (void)ftw;
    return remove(path);
}

static const char *record(const char *path) {
    struct stat st;
    assert(lstat(path, &st) == 0);
    return fmt("%" PRIu64 "\t%" PRIu64 "\t%d\t%s", (uint64_t)st.st_dev, (uint64_t)st.st_ino, S_ISDIR(st.st_mode), path);
}

static const char *trash(const char *records) {
    uint64_t seq = switchblade_mac_storage_trash(1, (const uint8_t *)records, strlen(records));
    assert(seq);
    return strrchr(result(seq), '\t') + 1;
}

static void check_tree(const char *base) {
    const char *root = strdup(fmt("%s/root", base)), *dir = strdup(fmt("%s/Tab\tFolder", root));
    const char *large = strdup(fmt("%s/large", dir)), *outside = strdup(fmt("%s/outside", base));
    const char *jump = strdup(fmt("%s/jump", root));
    assert(mkdir(root, 0700) == 0 && mkdir(dir, 0700) == 0);
    put(large, 32768);
    put(outside, 32768);
    assert(link(large, fmt("%s/alias", dir)) == 0 && symlink(base, jump) == 0);
    uint64_t row = blocks(large) + blocks(dir);
    const char *s = scan(root);
    assert(strstr(s, fmt("\tdone\t%" PRIu64 "\t4\t0\t", row + blocks(jump))));
    assert(strstr(s, fmt("row\t%" PRIu64 "\t1\tTab\\tFolder\n", row)));
    assert(strstr(s, "\t0\tjump\n") && !strstr(s, "outside"));
    assert(strstr(s, fmt("\n0\t%" PRIu64 "\t0\t", blocks(large))));

    // Undisplayable names are measured, but never listed.
    assert(mkdir(fmt("%s/bad", base), 0700) == 0 && mkdir(fmt("%s/bad/\xff", base), 0700) == 0);
    put(fmt("%s/bad/\xff/data", base), 8192);
    s = scan(fmt("%s/bad", base));
    assert(lines(s) == 1 && strstr(s, fmt("\tdone\t%" PRIu64 "\t2\t0\t", blocks(fmt("%s/bad/\xff", base)) + blocks(fmt("%s/bad/\xff/data", base)))));

    // Sparse files count allocated blocks. Truncating the list keeps the totals.
    const char *many = strdup(fmt("%s/many", base));
    assert(mkdir(many, 0700) == 0);
    for (int i = 0; i < 540; i++) put(fmt("%s/item%03d", many, i), 0);
    put(fmt("%s/sparse", many), 0);
    assert(truncate(fmt("%s/sparse", many), 1 << 30) == 0);
    put(fmt("%s/z-large", many), 32768);
    s = scan(many);
    assert(lines(s) == 513 && strstr(s, "\t542\nrow\t") && strstr(s, fmt("\tdone\t%" PRIu64 "\t542\t", blocks(fmt("%s/z-large", many)))));
    assert(strstr(s, "\t0\tz-large") < strstr(s, "\t0\titem000"));

    // Hard links that cross parallel branches, with more siblings than the outer ring shows.
    const char *tree = strdup(fmt("%s/packages", base));
    assert(mkdir(tree, 0700) == 0 && mkdir(fmt("%s/cache", tree), 0700) == 0);
    uint64_t expected = blocks(outside);
    for (int i = 0; i < 16; i++) {
        const char *inner = strdup(fmt("%s/cache/g%02d/nested", tree, i));
        assert(mkdir(fmt("%s/cache/g%02d", tree, i), 0700) == 0 && mkdir(inner, 0700) == 0);
        assert(link(outside, fmt("%s/shared", inner)) == 0);
        put(fmt("%s/payload", inner), 32768);
        expected += blocks(fmt("%s/payload", inner)) + blocks(inner) + blocks(fmt("%s/cache/g%02d", tree, i));
        free((char *)inner);
    }
    expected += blocks(fmt("%s/cache", tree));
    for (int i = 0; i < 200; i++) {
        s = scan(tree);
        assert(lines(s) == 14 && strstr(s, fmt("\tdone\t%" PRIu64 "\t65\t0\t", expected)));
        assert(strstr(s, fmt("\nrow\t%" PRIu64 "\t1\tcache\n", expected)));
    }

    // A newer scan supersedes a running one, and an empty path cancels.
    for (int i = 0; i < 200; i++) assert(start(tree));
    assert(start("") == 0 && start("relative") == 0);
    s = scan(jump);
    assert(strstr(s, "\terror\t") && strstr(s, "\t0:1:0\n"));
    if (geteuid() != 0) {
        const char *locked = fmt("%s/locked", base);
        assert(mkdir(locked, 0) == 0);
        s = scan(locked);
        assert(strstr(s, "\terror\t") && strstr(s, "\t1:0:0\n"));
        assert(chmod(locked, 0700) == 0);
    }
}

static void check_cleanup(const char *home) {
    const char *names[] = { "Downloads", "Downloads/movie.mp4", ".ssh", ".ssh/key", ".cache", ".cache/app", "notes" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *path = fmt("%s/%s", home, names[i]);
        if (i == 1 || i == 3 || i == 6) put(path, 4096);
        else assert(mkdir(path, 0700) == 0);
    }
    const char *file = strdup(fmt("%s/Downloads/movie.mp4", home));
    assert(symlink(fmt("%s/Downloads", home), fmt("%s/elsewhere", home)) == 0);

    // Identities are present only on rows that cleanup accepts, including below the Disk root.
    const char *s = scan(home);
    assert(strstr(s, "\tDownloads\n") && strstr(s, "\t.ssh\n") && strstr(s, "\t.cache\n") && strstr(s, "\telsewhere\n") && strstr(s, "\tnotes\t"));
    struct stat st;
    assert(lstat(file, &st) == 0);
    s = scan(fmt("/.%s/Downloads", home));
    assert(strstr(s, fmt("\tmovie.mp4\t%" PRIu64 "\t%" PRIu64 "\n", (uint64_t)st.st_dev, (uint64_t)st.st_ino)));

    if (!gui2_linux_has_cmd("gio")) { puts("storage: skipped Trash, gio is missing"); return; }
    const char *refused[] = { "Downloads", ".ssh", ".ssh/key", ".cache", "elsewhere", "elsewhere/movie.mp4" };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        assert(strcmp(trash(record(fmt("%s/%s", home, refused[i]))), "0\n") == 0);
        assert(access(fmt("%s/%s", home, refused[i]), F_OK) == 0);
    }
    const char *stale = strdup(fmt("%" PRIu64 "\t%" PRIu64 "\t0\t%s", (uint64_t)st.st_dev, (uint64_t)st.st_ino + 1, file));
    const char *item = strdup(record(file));
    assert(strcmp(trash(fmt("%s\ninvalid\n%s\n%s\n%s", stale, item, item, record(fmt("%s/.cache/app", home)))), "00101\n") == 0);
    assert(access(file, F_OK) != 0 && access(fmt("%s/.local/share/Trash/files/movie.mp4", home), F_OK) == 0);
    assert(access(fmt("%s/.local/share/Trash/files/app", home), F_OK) == 0);
}

int main(void) {
    char base[] = "/tmp/storage-linux-XXXXXX";
    assert(sem_init(&wake, 0, 0) == 0 && mkdtemp(base));
    const char *home = strdup(fmt("%s/home", base));
    assert(mkdir(home, 0700) == 0 && setenv("HOME", home, 1) == 0 && unsetenv("XDG_DATA_HOME") == 0);
    check_tree(base);
    check_cleanup(home);
    assert(nftw(base, remove_one, 16, FTW_DEPTH | FTW_PHYS) == 0);
    puts("storage: Linux scan, hard links, ranking, cancellation, identities and Trash passed");
}
