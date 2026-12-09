/* Host test for pin_file: the list is written, fsynced, read back, and never
 * merges two pins into one line.
 *
 * Builds its own venue under mkdtemp - no /data, no system path.
 */
#define _POSIX_C_SOURCE 200809L

#include "pin_file.h"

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

static long slurp(const char *path, char *buf, size_t bufsz)
{
    FILE *fh = fopen(path, "r");
    size_t n;

    if (fh == NULL) {
        return -1;
    }
    n = fread(buf, 1, bufsz - 1, fh);
    buf[n] = '\0';
    fclose(fh);
    return (long)n;
}

int main(void)
{
    char tmp[] = "/tmp/v5-pinfile-XXXXXX";
    char dir[512], list[600], bare[600], other[600], buf[2048], err[256];
    int removed = 0;

    if (mkdtemp(tmp) == NULL) {
        printf("test_pin_file: cannot create a venue: %s\n", strerror(errno));
        return 1;
    }
    snprintf(dir, sizeof(dir), "%s/data", tmp);
    CHECK(mkdir(dir, 0755) == 0, "venue dir: %s", strerror(errno));
    snprintf(list, sizeof(list), "%s/v5/storage.pin", tmp);
    snprintf(bare, sizeof(bare), "%s/v5", tmp);
    CHECK(mkdir(bare, 0755) == 0, "list dir: %s", strerror(errno));

    /* 1. a new list, one pin */
    err[0] = '\0';
    CHECK(v5_pin_file_append(list, "/data/v5/a.img", err, sizeof(err)) == 0, "append: %s", err);
    CHECK(v5_pin_file_lists(list, "/data/v5/a.img") == 1, "the path is listed");
    CHECK(slurp(list, buf, sizeof(buf)) == 15, "one 15-byte line, got %ld",
          slurp(list, buf, sizeof(buf)));
    CHECK(strcmp(buf, "/data/v5/a.img\n") == 0, "content '%s'", buf);

    /* 2. the same pin twice is not two lines */
    CHECK(v5_pin_file_append(list, "/data/v5/a.img", err, sizeof(err)) == 0, "re-append");
    CHECK(slurp(list, buf, sizeof(buf)) == 15, "still one line, got %ld",
          slurp(list, buf, sizeof(buf)));

    /* 3. a list whose last line has no newline must not swallow the next pin */
    {
        FILE *fh = fopen(list, "w");

        CHECK(fh != NULL, "write a bare list");
        if (fh != NULL) {
            fputs("/data/v5/a.img", fh);
            fclose(fh);
        }
    }
    CHECK(v5_pin_file_append(list, "/data/v5/b.img", err, sizeof(err)) == 0, "append to a bare list");
    CHECK(v5_pin_file_lists(list, "/data/v5/a.img") == 1, "the old pin survived");
    CHECK(v5_pin_file_lists(list, "/data/v5/b.img") == 1, "the new pin is its own line");
    CHECK(slurp(list, buf, sizeof(buf)) == 30, "two lines, got %ld", slurp(list, buf, sizeof(buf)));

    /* 4. remove one, keep the other */
    snprintf(other, sizeof(other), "%s/v5/storage.pin", tmp);
    err[0] = '\0';
    CHECK(v5_pin_file_remove(other, "/data/v5/a.img", &removed, err, sizeof(err)) == 0,
          "remove: %s", err);
    CHECK(removed == 1, "removed flag %d", removed);
    CHECK(v5_pin_file_lists(other, "/data/v5/a.img") == 0, "the removed pin is gone");
    CHECK(v5_pin_file_lists(other, "/data/v5/b.img") == 1, "the other pin is still there");

    /* 5. removing what is not there says so, without failing */
    removed = 1;
    CHECK(v5_pin_file_remove(other, "/data/v5/never.img", &removed, err, sizeof(err)) == 0,
          "remove a stranger: %s", err);
    CHECK(removed == 0, "and it reports nothing removed");

    /* 6. no list at all is "not pinned", not an error */
    {
        char gone[600];

        snprintf(gone, sizeof(gone), "%s/v5/none.pin", tmp);
        removed = 1;
        CHECK(v5_pin_file_remove(gone, "/data/v5/a.img", &removed, err, sizeof(err)) == 0,
              "remove from a missing list: %s", err);
        CHECK(removed == 0, "nothing removed");
        CHECK(v5_pin_file_lists(gone, "/data/v5/a.img") == 0, "and nothing is listed");
    }

    /* 7. failures are reported */
    CHECK(v5_pin_file_append(list, "relative/path", err, sizeof(err)) == -1,
          "a relative path is refused");
    err[0] = '\0';
    CHECK(v5_pin_file_append(bare, "/data/v5/a.img", err, sizeof(err)) == -1,
          "a directory is not a list");
    CHECK(err[0] != '\0', "and it says why");

    printf("test_pin_file: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
