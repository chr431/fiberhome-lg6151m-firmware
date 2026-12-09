/* Host test for open_files: which paths a running process holds open.
 *
 * Builds its own venue under mkdtemp - a fake /proc tree whose fd links point
 * at files in a fake store - so no system path is read and no /data exists.
 */
#define _POSIX_C_SOURCE 200809L

#include "open_files.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks, failures;

#define CHECK(cond, ...) do {                       \
        checks++;                                   \
        if (!(cond)) {                              \
            failures++;                             \
            printf("FAIL line %d: ", __LINE__);     \
            printf(__VA_ARGS__);                    \
            printf("\n");                           \
        }                                           \
    } while (0)

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[600];
    char *p;

    snprintf(tmp, sizeof(tmp), "%s", path);
    for (p = tmp + 1; *p != '\0'; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
            return -1;
        }
        *p = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int touch(const char *path)
{
    FILE *fh = fopen(path, "w");

    if (fh == NULL) {
        return -1;
    }
    fclose(fh);
    return 0;
}

/* rm -rf, because a host test cleans up after itself. */
static void rm_rf(const char *path)
{
    DIR *dir = opendir(path);
    struct dirent *de;

    if (dir == NULL) {
        unlink(path);
        return;
    }
    while ((de = readdir(dir)) != NULL) {
        char child[600];

        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        rm_rf(child);
    }
    closedir(dir);
    rmdir(path);
}

int main(void)
{
    char tmp[] = "/tmp/v5-open-XXXXXX";
    char store[512], proc[512], p[600], t[600], held[8][256];
    int n;

    if (mkdtemp(tmp) == NULL) {
        printf("test_open_files: cannot create a venue: %s\n", strerror(errno));
        return 1;
    }
    snprintf(store, sizeof(store), "%s/store", tmp);
    snprintf(proc, sizeof(proc), "%s/proc", tmp);
    CHECK(mkdir_p(store, 0755) == 0, "store dir");
    CHECK(mkdir_p(proc, 0755) == 0, "proc dir");
    snprintf(p, sizeof(p), "%s/a.log", store);
    CHECK(touch(p) == 0, "a.log");
    snprintf(p, sizeof(p), "%s/b.log", store);
    CHECK(touch(p) == 0, "b.log");
    snprintf(p, sizeof(p), "%s/sub", store);
    CHECK(mkdir_p(p, 0755) == 0, "sub dir");
    snprintf(p, sizeof(p), "%s/sub/c.log", store);
    CHECK(touch(p) == 0, "c.log");

    /* Two processes, four handles that name a path, three that do not. */
    snprintf(p, sizeof(p), "%s/11/fd", proc);
    CHECK(mkdir_p(p, 0755) == 0, "pid 11 fd dir");
    snprintf(p, sizeof(p), "%s/11/fd/3", proc);
    snprintf(t, sizeof(t), "%s/a.log", store);
    CHECK(symlink(t, p) == 0, "fd 3 -> a.log");
    snprintf(p, sizeof(p), "%s/11/fd/4", proc);
    CHECK(symlink("socket:[1234]", p) == 0, "fd 4 -> socket");
    snprintf(p, sizeof(p), "%s/11/fd/5", proc);
    snprintf(t, sizeof(t), "%s/b.log (deleted)", store);
    CHECK(symlink(t, p) == 0, "fd 5 -> a deleted name");
    snprintf(p, sizeof(p), "%s/11/fd/6", proc);
    snprintf(t, sizeof(t), "%s/sub/c.log", store);
    CHECK(symlink(t, p) == 0, "fd 6 -> sub/c.log");
    snprintf(p, sizeof(p), "%s/99/fd", proc);
    CHECK(mkdir_p(p, 0755) == 0, "pid 99 fd dir");
    snprintf(p, sizeof(p), "%s/99/fd/7", proc);
    snprintf(t, sizeof(t), "%s/a.log", store);
    CHECK(symlink(t, p) == 0, "fd 7 -> a.log again");
    snprintf(p, sizeof(p), "%s/notanumber/fd", proc);
    CHECK(mkdir_p(p, 0755) == 0, "a non-pid directory");
    snprintf(p, sizeof(p), "%s/notanumber/fd/1", proc);
    snprintf(t, sizeof(t), "%s/b.log", store);
    CHECK(symlink(t, p) == 0, "fd 1 under a non-pid dir");

    n = v5_open_paths(proc, held, 8);
    CHECK(n == 2, "two distinct paths are open, got %d", n);
    snprintf(t, sizeof(t), "%s/a.log", store);
    CHECK(v5_path_is_open(t, 0, held, n) == 1, "a.log is open");
    snprintf(t, sizeof(t), "%s/b.log", store);
    CHECK(v5_path_is_open(t, 0, held, n) == 0, "a deleted handle protects nothing");
    snprintf(t, sizeof(t), "%s/sub", store);
    CHECK(v5_path_is_open(t, 1, held, n) == 1, "the tree holding c.log is open");
    CHECK(v5_path_is_open(t, 0, held, n) == 0, "as a file it is not");
    snprintf(t, sizeof(t), "%s/nothing", store);
    CHECK(v5_path_is_open(t, 1, held, n) == 0, "an unrelated path is not open");

    snprintf(p, sizeof(p), "%s/absent", tmp);
    CHECK(v5_open_paths(p, held, 8) == 0, "a missing proc tree yields nothing");
    CHECK(v5_open_paths(NULL, held, 8) == 0, "no proc argument yields nothing");

    rm_rf(tmp);
    printf("test_open_files: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
