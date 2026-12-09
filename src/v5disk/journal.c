/* journal - see journal.h for why this is bounded and why it is not fatal. */
#define _POSIX_C_SOURCE 200809L

#include "journal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define JOURNAL_PATH_MAX 512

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

static unsigned long long file_size(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0 || st.st_size < 0) {
        return 0;
    }
    return (unsigned long long)st.st_size;
}

int v5_journal_append(const char *path, unsigned long long cap_bytes,
                      const char *line, char *err, size_t errsz)
{
    char rotated[JOURNAL_PATH_MAX];
    unsigned long long size;
    size_t len;
    int n;
    FILE *fh;

    if (path == NULL || path[0] == '\0' || line == NULL) {
        return err_set(err, errsz, "journal: no path or no line", NULL);
    }
    len = strlen(line);
    if (len > (size_t)0x7fffffff) {
        return err_set(err, errsz, "journal: line too long", path);
    }
    size = file_size(path);
    /* Rotate only an existing, non-empty journal: a first line that is larger
     * than the cap is still worth writing. */
    if (cap_bytes > 0 && size > 0 && size + len + 1 > cap_bytes) {
        n = snprintf(rotated, sizeof(rotated), "%s.1", path);
        if (n < 0 || (size_t)n >= sizeof(rotated)) {
            return err_set(err, errsz, "journal: path too long to rotate", path);
        }
        if (rename(path, rotated) != 0) {
            return err_set(err, errsz, "journal: rotate", strerror(errno));
        }
    }
    fh = fopen(path, "a");
    if (fh == NULL) {
        return err_set(err, errsz, "journal: open", strerror(errno));
    }
    if (fputs(line, fh) == EOF || fputc('\n', fh) == EOF) {
        fclose(fh);
        return err_set(err, errsz, "journal: write", strerror(errno));
    }
    if (fclose(fh) != 0) {
        return err_set(err, errsz, "journal: close", strerror(errno));
    }
    return 0;
}
