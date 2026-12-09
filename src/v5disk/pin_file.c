/* pin_file - see pin_file.h for why every write is fsynced and read back. */
#define _POSIX_C_SOURCE 200809L

#include "pin_file.h"

#include "storage_core.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PIN_LINE_MAX 512

static int err_set(char *err, size_t errsz, const char *what, const char *detail)
{
    if (err != NULL && errsz > 0) {
        if (detail != NULL) {
            snprintf(err, errsz, "%s: %s", what, detail);
        } else {
            snprintf(err, errsz, "%s", what);
        }
    }
    return -1;
}

int v5_pin_file_lists(const char *list_path, const char *path)
{
    FILE *fh;
    char line[PIN_LINE_MAX];
    char got[V5_STORE_PIN_PATH];
    int found = 0;

    if (list_path == NULL || path == NULL) {
        return 0;
    }
    fh = fopen(list_path, "r");
    if (fh == NULL) {
        return 0;
    }
    while (fgets(line, sizeof(line), fh) != NULL) {
        if (v5_store_parse_pin(line, got, sizeof(got)) == 1 && strcmp(got, path) == 0) {
            found = 1;
            break;
        }
    }
    fclose(fh);
    return found;
}

int v5_pin_file_append(const char *list_path, const char *path, char *err, size_t errsz)
{
    FILE *fh;
    long size = 0;
    int last = '\n';

    if (list_path == NULL || path == NULL || path[0] != '/') {
        return err_set(err, errsz, "pin: a path under /data is required", NULL);
    }
    if (v5_pin_file_lists(list_path, path)) {
        return 0;                                  /* already pinned: nothing to prove */
    }
    fh = fopen(list_path, "a+");
    if (fh == NULL) {
        return err_set(err, errsz, "pin: open", strerror(errno));
    }
    /* A list whose last line has no newline would swallow this one. */
    if (fseek(fh, 0, SEEK_END) != 0 || (size = ftell(fh)) < 0) {
        fclose(fh);
        return err_set(err, errsz, "pin: seek", strerror(errno));
    }
    if (size > 0) {
        if (fseek(fh, size - 1, SEEK_SET) != 0) {
            fclose(fh);
            return err_set(err, errsz, "pin: seek", strerror(errno));
        }
        last = fgetc(fh);
        if (last == EOF) {
            last = '\n';
        }
        if (fseek(fh, 0, SEEK_END) != 0) {
            fclose(fh);
            return err_set(err, errsz, "pin: seek", strerror(errno));
        }
    }
    if (last != '\n' && fputc('\n', fh) == EOF) {
        fclose(fh);
        return err_set(err, errsz, "pin: write", strerror(errno));
    }
    if (fprintf(fh, "%s\n", path) < 0) {
        fclose(fh);
        return err_set(err, errsz, "pin: write", strerror(errno));
    }
    if (fflush(fh) != 0 || fsync(fileno(fh)) != 0) {
        fclose(fh);
        return err_set(err, errsz, "pin: the write did not reach the medium", strerror(errno));
    }
    if (fclose(fh) != 0) {
        return err_set(err, errsz, "pin: close", strerror(errno));
    }
    if (!v5_pin_file_lists(list_path, path)) {
        return err_set(err, errsz, "pin: the list does not show the path after the write",
                       list_path);
    }
    return 0;
}

int v5_pin_file_remove(const char *list_path, const char *path, int *removed, char *err,
                       size_t errsz)
{
    FILE *fh;
    char line[PIN_LINE_MAX];
    char got[V5_STORE_PIN_PATH];
    char kept[V5_STORE_MAX_PINS][V5_STORE_PIN_PATH];
    unsigned n = 0, k;
    int seen = 0;

    if (removed != NULL) {
        *removed = 0;
    }
    if (list_path == NULL || path == NULL) {
        return err_set(err, errsz, "pin: a path and a list are required", NULL);
    }
    fh = fopen(list_path, "r");
    if (fh == NULL) {
        /* No list is not an error for a remove: it says the path is not pinned. */
        return 0;
    }
    while (fgets(line, sizeof(line), fh) != NULL) {
        if (n >= V5_STORE_MAX_PINS) {
            break;
        }
        if (v5_store_parse_pin(line, got, sizeof(got)) != 1) {
            continue;
        }
        if (strcmp(got, path) == 0) {
            seen = 1;
            continue;
        }
        snprintf(kept[n], sizeof(kept[0]), "%s", got);
        n++;
    }
    fclose(fh);
    if (!seen) {
        return 0;
    }
    fh = fopen(list_path, "w");
    if (fh == NULL) {
        return err_set(err, errsz, "pin: open for rewrite", strerror(errno));
    }
    for (k = 0; k < n; k++) {
        if (fprintf(fh, "%s\n", kept[k]) < 0) {
            fclose(fh);
            return err_set(err, errsz, "pin: write", strerror(errno));
        }
    }
    if (fflush(fh) != 0 || fsync(fileno(fh)) != 0) {
        fclose(fh);
        return err_set(err, errsz, "pin: the rewrite did not reach the medium", strerror(errno));
    }
    if (fclose(fh) != 0) {
        return err_set(err, errsz, "pin: close", strerror(errno));
    }
    if (v5_pin_file_lists(list_path, path)) {
        return err_set(err, errsz, "pin: the path is still listed after the rewrite", list_path);
    }
    if (removed != NULL) {
        *removed = 1;
    }
    return 0;
}
