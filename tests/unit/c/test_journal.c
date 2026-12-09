/* Host test for journal: the pass's record is written, rotated and bounded.
 *
 * Builds its own venue under mkdtemp - no /data, no system path.
 */
#define _POSIX_C_SOURCE 200809L

#include "journal.h"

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

/* Read a whole file into |buf|; returns bytes read, or -1. */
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

static int exists(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0;
}

int main(void)
{
    char tmp[] = "/tmp/v5-journal-XXXXXX";
    char dir[512], log[600], rot[640], buf[1024], err[256];
    const char *missing;

    if (mkdtemp(tmp) == NULL) {
        printf("test_journal: cannot create a venue: %s\n", strerror(errno));
        return 1;
    }
    snprintf(dir, sizeof(dir), "%s/logs", tmp);
    CHECK(mkdir(dir, 0755) == 0, "venue dir: %s", strerror(errno));
    snprintf(log, sizeof(log), "%s/v5disk.log", dir);
    snprintf(rot, sizeof(rot), "%s.1", log);

    /* 1. two lines under the cap: both are there, nothing rotated. */
    CHECK(v5_journal_append(log, 1024, "one", err, sizeof(err)) == 0, "append one: %s", err);
    CHECK(v5_journal_append(log, 1024, "two", err, sizeof(err)) == 0, "append two: %s", err);
    CHECK(slurp(log, buf, sizeof(buf)) == 8, "two lines are 8 bytes, got %ld", slurp(log, buf, sizeof(buf)));
    CHECK(strcmp(buf, "one\ntwo\n") == 0, "content is 'one\\ntwo\\n', got '%s'", buf);
    CHECK(!exists(rot), "no rotation while under the cap");

    /* 2. the append that would cross the cap rotates first: the predecessor
     *    keeps what was there and the new line starts a fresh file. */
    unlink(log);
    CHECK(v5_journal_append(log, 12, "hello", err, sizeof(err)) == 0, "hello: %s", err);
    CHECK(v5_journal_append(log, 12, "world", err, sizeof(err)) == 0, "world: %s", err);
    CHECK(slurp(log, buf, sizeof(buf)) == 12, "two 6-byte lines fit exactly, got %ld",
          slurp(log, buf, sizeof(buf)));
    CHECK(!exists(rot), "an exact fit does not rotate");
    CHECK(v5_journal_append(log, 12, "again", err, sizeof(err)) == 0, "again: %s", err);
    CHECK(slurp(rot, buf, sizeof(buf)) == 12, "the rotated file holds the first two, got %ld",
          slurp(rot, buf, sizeof(buf)));
    CHECK(strcmp(buf, "hello\nworld\n") == 0, "rotated content, got '%s'", buf);
    CHECK(slurp(log, buf, sizeof(buf)) == 6, "the live file starts over, got %ld",
          slurp(log, buf, sizeof(buf)));
    CHECK(strcmp(buf, "again\n") == 0, "live content, got '%s'", buf);

    /* 3. a single line larger than the cap is still written: losing the record
     *    of one event is worse than one oversized line. */
    unlink(log);
    unlink(rot);
    CHECK(v5_journal_append(log, 4, "a long line", err, sizeof(err)) == 0,
          "oversized single line: %s", err);
    CHECK(slurp(log, buf, sizeof(buf)) == 12, "the oversized line is on disk, got %ld",
          slurp(log, buf, sizeof(buf)));

    /* 4. failures are reported, never fatal at the caller's level. */
    err[0] = '\0';
    missing = "/nonexistent-v5-journal-dir/v5disk.log";
    CHECK(v5_journal_append(missing, 1024, "x", err, sizeof(err)) == -1,
          "a missing directory is an error");
    CHECK(err[0] != '\0', "the error says why");
    err[0] = '\0';
    CHECK(v5_journal_append(NULL, 1024, "x", err, sizeof(err)) == -1, "no path is an error");
    CHECK(v5_journal_append(log, 1024, NULL, err, sizeof(err)) == -1, "no line is an error");

    printf("test_journal: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
