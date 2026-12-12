/* open_files - see open_files.h for why this exists. */
#define _POSIX_C_SOURCE 200809L   /* readlink */

#include "open_files.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../common/lg_util.h"

static int already_have(char out[][256], int n, const char *path)
{
    int i;

    for (i = 0; i < n; i++) {
        if (strcmp(out[i], path) == 0) {
            return 1;
        }
    }
    return 0;
}

int v5_open_paths(const char *proc, char out[][256], int max)
{
    DIR *pd;
    struct dirent *pe;
    int n = 0;

    if (proc == NULL || out == NULL || max <= 0) {
        return 0;
    }
    pd = opendir(proc);
    if (pd == NULL) {
        return 0;
    }
    while ((pe = readdir(pd)) != NULL && n < max) {
        char pdir[200], fddir[224];
        DIR *fd;
        struct dirent *fe;

        if (pe->d_name[0] < '0' || pe->d_name[0] > '9') {
            continue;
        }
        if (lg_path_join(pdir, sizeof(pdir), proc, pe->d_name) != 0) {
            continue;
        }
        if (lg_path_join(fddir, sizeof(fddir), pdir, "fd") != 0) {
            continue;
        }
        fd = opendir(fddir);
        if (fd == NULL) {
            continue;                 /* a process that exited mid-scan */
        }
        while ((fe = readdir(fd)) != NULL && n < max) {
            char link[256], target[256];
            ssize_t len;

            if (fe->d_name[0] == '.') {
                continue;
            }
            if (lg_path_join(link, sizeof(link), fddir, fe->d_name) != 0) {
                continue;
            }
            len = readlink(link, target, sizeof(target) - 1);
            if (len <= 0) {
                continue;
            }
            target[len] = '\0';
            if (target[0] != '/') {
                continue;             /* socket:[1], pipe:[2], anon_inode */
            }
            if (strstr(target, " (deleted)") != NULL) {
                continue;             /* already unlinked: no name to protect */
            }
            if (!already_have(out, n, target)) {
                snprintf(out[n], 256, "%s", target);
                n++;
            }
        }
        closedir(fd);
    }
    closedir(pd);
    return n;
}

int v5_path_is_open(const char *path, int is_dir, char held[][256], int n)
{
    size_t len;
    int i;

    if (path == NULL || held == NULL) {
        return 0;
    }
    len = strlen(path);
    for (i = 0; i < n; i++) {
        if (strcmp(held[i], path) == 0) {
            return 1;
        }
        if (is_dir && strncmp(held[i], path, len) == 0 && held[i][len] == '/') {
            return 1;
        }
    }
    return 0;
}
