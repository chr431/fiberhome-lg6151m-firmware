/* v5disk - enforce the /data storage budget, and refuse a write that would
 * break it.
 *
 * Why this exists: /data filled up because every flash left a 32 MB kernel
 * image and a 13 MB rootfs behind, and nothing ever dropped one. On 2026-11-16
 * the partition had 0 bytes available for a normal writer and carried ten
 * boot images (327 MB), 414 MB of rollback and 179 MB of update staging. The
 * budget and the policy to enforce it are in configs/storage/classes.tsv and
 * docs/reference/storage-budget.md; this binary is the only thing that deletes.
 *
 * Subcommands:
 *   status                     show every class against its cap, exit 1 if over
 *   enforce [--dry-run]        delete what the policy says, then report
 *   claim <class> <size> [--path P]
 *                              make room for a write of <size> (e.g. 32M) and
 *                              refuse it if the class or the reserve says no;
 *                              --path pins the file so enforce never drops it
 *   pin <path> | unpin <path>  edit the pin list by hand
 *
 * Exit: 0 ok, 1 over budget / refused, 2 usage or config error.
 *
 * Original code, MIT.
 */
#define _GNU_SOURCE
#include "storage_core.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../common/lg_util.h"
#include "journal.h"
#include "open_files.h"
#include "pin_file.h"

#define DEFAULT_CONFIG "/etc/v5/storage/classes.tsv"
#define DEFAULT_PINS "/data/v5/storage.pin"
#define DEFAULT_PROC "/proc"
/* The pass deletes at boot, when nobody is watching: the record is the only
 * way a later session can tell what went. Capped, rotated, one writer. */
#define DEFAULT_JOURNAL "/data/v5/logs/v5disk.log"
#define JOURNAL_CAP (256ULL * 1024ULL)
#define MAX_HELD 64

static const char *prog = "v5disk";

struct world {
    struct v5_store_class cls[V5_STORE_MAX_CLASSES];
    unsigned ncls;
    unsigned long long reserve;
    unsigned long long total;
    struct v5_store_entry ent[V5_STORE_MAX_ENTRIES];
    unsigned nent;
    char pins[V5_STORE_MAX_PINS][V5_STORE_PIN_PATH];
    unsigned npins;
    int pins_ok;                             /* 0 = the list is missing: do not delete */
    unsigned long long free_bytes;
    unsigned long long pinned_bytes;
    char proc[192];                          /* where to read open handles */
    char journal[192];                       /* where a deletion is recorded */
    char held[MAX_HELD][256];
    int nheld;
};

static void usage(FILE *out)
{
    fprintf(out,
        "usage:\n"
        "  %s status [--config PATH]\n"
        "  %s enforce [--dry-run] [--config PATH]\n"
        "  %s claim <class> <size> [--path PATH] [--config PATH]\n"
        "  %s pin <path> | %s unpin <path>\n"
        "\n"
        "  --proc PATH   where to read open handles (default %s)\n"
        "  --journal PATH  where a deletion is recorded (default %s)\n"
        "\n"
        "The budget table is %s; the pin list is %s.\n",
        prog, prog, prog, prog, prog, DEFAULT_PROC, DEFAULT_JOURNAL, DEFAULT_CONFIG,
        DEFAULT_PINS);
}

static int load_config(struct world *w, const char *path, char *err, size_t errsz)
{
    FILE *fh = fopen(path, "r");
    char line[512];
    int seen_header_row = 0;

    if (fh == NULL) {
        snprintf(err, errsz, "cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), fh) != NULL) {
        unsigned long long value = 0;

        if (line[0] == '#') {
            if (v5_store_parse_header(line, &w->reserve, &w->total)) {
                continue;
            }
            continue;
        }
        if (line[0] == '\n' || line[0] == '\0') {
            continue;
        }
        if (w->ncls >= V5_STORE_MAX_CLASSES) {
            fclose(fh);
            snprintf(err, errsz, "more than %d classes", V5_STORE_MAX_CLASSES);
            return -1;
        }
        {
            struct v5_store_class candidate;
            int rc = v5_store_parse_class(line, &candidate, err, errsz);

            if (rc == 1) {                       /* the header row */
                seen_header_row = 1;
                continue;
            }
            if (rc != 0) {
                fclose(fh);
                return -1;
            }
            w->cls[w->ncls++] = candidate;
        }
        (void)value;
    }
    fclose(fh);
    if (!seen_header_row) {
        snprintf(err, errsz, "%s: no class header row", path);
        return -1;
    }
    if (w->reserve == 0) {
        snprintf(err, errsz, "%s: no reserve_bytes line", path);
        return -1;
    }
    return v5_store_config_ok(w->cls, w->ncls, w->total, err, errsz);
}

/* The tool only ever deletes under /data: a typo in the table must not reach
 * the root filesystem. */
static int path_is_safe(const char *path)
{
    return path != NULL && strncmp(path, "/data/", 6) == 0 && strstr(path, "..") == NULL;
}

/* Read the pin list. Returns 0 when it was read, -1 when it cannot be opened -
 * and that is not the same as "no pins": see cmd_plan. */
static int load_pins(struct world *w)
{
    FILE *fh = fopen(DEFAULT_PINS, "r");
    char line[V5_STORE_PIN_PATH];
    int rc;

    if (fh == NULL) {
        return -1;
    }
    while (w->npins < V5_STORE_MAX_PINS && fgets(line, sizeof(line), fh) != NULL) {
        rc = v5_store_parse_pin(line, w->pins[w->npins], sizeof(w->pins[0]));
        if (rc > 0) {
            w->npins++;
        } else if (rc < 0) {
            fprintf(stderr, "%s: %s: a pin path is longer than %d bytes; ignored\n",
                    prog, DEFAULT_PINS, V5_STORE_PIN_PATH);
        }
    }
    fclose(fh);
    return 0;
}



static int is_pinned(const struct world *w, const char *path)
{
    unsigned i;

    for (i = 0; i < w->npins; i++) {
        if (strcmp(w->pins[i], path) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Apparent size of a directory tree, bounded: 6 levels and 4096 files. A
 * probe directory that nobody cleans up is exactly the kind of growth this is
 * for, so directories are entries too - they are just deleted as a tree. */
static unsigned long long tree_bytes(const char *path, int depth)
{
    DIR *dir;
    struct dirent *de;
    unsigned long long total = 0;
    unsigned seen = 0;

    if (depth > 6) {
        return 0;
    }
    dir = opendir(path);
    if (dir == NULL) {
        return 0;
    }
    while ((de = readdir(dir)) != NULL && seen < 4096) {
        char full[256];
        struct stat st;

        if (de->d_name[0] == '.') {
            continue;
        }
        if (lg_path_join(full, sizeof(full), path, de->d_name) != 0) {
            continue;
        }
        if (lstat(full, &st) != 0) {
            continue;
        }
        seen++;
        if (S_ISDIR(st.st_mode)) {
            total += tree_bytes(full, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            total += (unsigned long long)st.st_size;
        }
    }
    closedir(dir);
    return total;
}

/* Remove a file, or a directory tree when the entry is one. */
static int remove_entry(const struct v5_store_entry *e)
{
    DIR *dir;
    struct dirent *de;
    int rc = 0;

    if (!e->dir) {
        return unlink(e->path);
    }
    dir = opendir(e->path);
    if (dir == NULL) {
        return rmdir(e->path);
    }
    while ((de = readdir(dir)) != NULL) {
        char full[256];
        struct stat st;
        struct v5_store_entry child;

        if (de->d_name[0] == '.') {
            continue;
        }
        if (lg_path_join(full, sizeof(full), e->path, de->d_name) != 0) {
            continue;
        }
        if (lstat(full, &st) != 0) {
            continue;
        }
        memset(&child, 0, sizeof(child));
        snprintf(child.path, sizeof(child.path), "%s", full);
        child.dir = S_ISDIR(st.st_mode) ? 1 : 0;
        if (remove_entry(&child) != 0) {
            rc = -1;
        }
    }
    closedir(dir);
    if (rmdir(e->path) != 0) {
        rc = -1;
    }
    return rc;
}

/* Fill the entry list from the filesystem: one class each, the first matching
 * row in table order wins. */
static void scan(struct world *w)
{
    unsigned i;

    w->nent = 0;
    w->nheld = v5_open_paths(w->proc, w->held, MAX_HELD);
    for (i = 0; i < w->ncls; i++) {
        DIR *dir = opendir(w->cls[i].path);
        struct dirent *de;

        if (dir == NULL) {
            continue;
        }
        while ((de = readdir(dir)) != NULL && w->nent < V5_STORE_MAX_ENTRIES) {
            char full[256];
            struct stat st;
            unsigned j;
            int taken = 0;

            if (de->d_name[0] == '.') {
                continue;
            }
            /* First row in table order wins: an entry a narrower row before
             * this one names is that class's, not this one's. */
            if (v5_store_class_of(w->cls, w->ncls, w->cls[i].path, de->d_name) != (int)i) {
                continue;
            }
            if (lg_path_join(full, sizeof(full), w->cls[i].path, de->d_name) != 0) {
                continue;
            }
            if (lstat(full, &st) != 0) {
                continue;
            }
            if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
                continue;
            }
            for (j = 0; j < w->nent; j++) {
                if (strcmp(w->ent[j].path, full) == 0) {
                    taken = 1;
                    break;
                }
            }
            if (taken) {
                continue;
            }
            snprintf(w->ent[w->nent].path, sizeof(w->ent[0].path), "%s", full);
            w->ent[w->nent].bytes = S_ISDIR(st.st_mode)
                ? tree_bytes(full, 0) : (unsigned long long)st.st_size;
            w->ent[w->nent].mtime = (long)st.st_mtime;
            w->ent[w->nent].cls = (int)i;
            w->ent[w->nent].pinned = is_pinned(w, full) ? 1 : 0;
            w->ent[w->nent].held =
                v5_path_is_open(full, S_ISDIR(st.st_mode), w->held, w->nheld) ? 1 : 0;
            w->ent[w->nent].dir = S_ISDIR(st.st_mode) ? 1 : 0;
            w->nent++;
        }
        closedir(dir);
    }
    /* Files listed in the pin file but not matched by a class are still
     * accounted: they occupy the partition. */
    for (i = 0; i < w->npins; i++) {
        struct stat st;

        if (stat(w->pins[i], &st) == 0 && S_ISREG(st.st_mode)) {
            w->pinned_bytes += (unsigned long long)st.st_size;
        }
    }
}

/* How many entries are open, and how many bytes they account for. */
static unsigned held_entries(const struct world *w, unsigned *count,
                             unsigned long long *bytes)
{
    unsigned e, n = 0;
    unsigned long long total = 0;

    for (e = 0; e < w->nent; e++) {
        if (w->ent[e].held) {
            n++;
            total += w->ent[e].bytes;
        }
    }
    if (count != NULL) {
        *count = n;
    }
    if (bytes != NULL) {
        *bytes = total;
    }
    return n;
}

static int cmd_status(struct world *w)
{
    unsigned i;
    unsigned long long used_total = 0;
    unsigned held_n = 0;
    unsigned long long held_bytes = 0;
    int over = 0;

    printf("%s: /data free %llu B, reserve %llu B%s\n", prog, w->free_bytes,
           w->reserve, w->free_bytes < w->reserve ? "  <-- BELOW RESERVE" : "");
    printf("%-10s %-24s %12s %12s %5s %6s\n", "class", "path", "used", "cap", "files", "pins");
    for (i = 0; i < w->ncls; i++) {
        unsigned long long bytes = 0;
        unsigned count = 0, pins = 0, e;

        for (e = 0; e < w->nent; e++) {
            if (w->ent[e].cls == (int)i) {
                bytes += w->ent[e].bytes;
                count++;
                if (w->ent[e].pinned) {
                    pins++;
                }
            }
        }
        used_total += bytes;
        if (bytes > w->cls[i].cap_bytes) {
            over = 1;
        }
        printf("%-10s %-24s %12llu %12llu %5u %6u%s\n", w->cls[i].name, w->cls[i].path,
               bytes, w->cls[i].cap_bytes, count, pins,
               bytes > w->cls[i].cap_bytes ? "  OVER" : "");
    }
    printf("%-10s %-24s %12llu %12llu\n", "total", "/data/v5", used_total, w->total);
    if (w->total != 0 && used_total > w->total) {
        over = 1;
        printf("%s: /data/v5 is over total_cap_bytes\n", prog);
    }
    if (w->free_bytes < w->reserve) {
        over = 1;
    }
    if (held_entries(w, &held_n, &held_bytes) > 0) {
        printf("%s: %d open entries are counted but never deleted (%llu B)\n", prog,
               (int)held_n, held_bytes);
    }
    if (!w->pins_ok) {
        printf("%s: %s is missing or unreadable: enforce and claim refuse until it exists\n",
               prog, DEFAULT_PINS);
    }
    return over ? 1 : 0;
}

/* The pin is a promise that has to survive the next power cut, so the module
 * that writes it fsyncs and reads the file back before this reports success. */
static int write_pin(const char *path)
{
    char err[256];

    if (v5_pin_file_append(DEFAULT_PINS, path, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s: %s\n", prog, err);
        return -1;
    }
    printf("%s: pinned %s\n", prog, path);
    return 0;
}

/* One line to the console and, when the pass is real, to the journal. A dry run
 * writes nothing: it is a question, not a decision. The journal's own failure
 * is reported and never changes the decision the line describes. */
static void note(struct world *w, int dry_run, int to_stderr, const char *fmt, ...)
{
    char line[512];
    char err[160];
    va_list ap;
    FILE *out = to_stderr ? stderr : stdout;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(out, "%s\n", line);
    fflush(out);
    if (dry_run || w->journal[0] == '\0') {
        return;
    }
    if (v5_journal_append(w->journal, JOURNAL_CAP, line, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s: journal: %s\n", prog, err);
    }
}

static int cmd_plan(struct world *w, int dry_run, const char *req_class,
                    unsigned long long req_bytes, const char *req_path)
{
    struct v5_store_plan plan;
    int cls = -1;
    unsigned i;
    unsigned held_n = 0;
    unsigned long long held_bytes = 0;

    /* A pin is absolute (ADR-0017). Deleting with no pin list is not "no pins":
     * it is an accident that would take the rollback floor with it, and the one
     * thing this tool must never do. An empty file is a decision; a missing one
     * stops the pass and says which command creates it. */
    if (!w->pins_ok) {
        fprintf(stderr,
                "%s: refusing to delete anything: %s is missing or unreadable\n"
                "  every path is deletable without that list, the rollback floor\n"
                "  included, so an empty file is a decision and a missing one is\n"
                "  an accident. Pin the floor first (this creates the file):\n"
                "    %s pin %s\n",
                prog, DEFAULT_PINS, prog, "<path>");
        return 2;
    }
    if (req_class != NULL) {
        for (i = 0; i < w->ncls; i++) {
            if (strcmp(w->cls[i].name, req_class) == 0) {
                cls = (int)i;
                break;
            }
        }
        if (cls < 0) {
            fprintf(stderr, "%s: no such class: %s\n", prog, req_class);
            return 2;
        }
    }
    if (v5_store_plan(w->cls, w->ncls, w->ent, w->nent, w->reserve, w->free_bytes,
                      cls, req_bytes, &plan) != 0) {
        fprintf(stderr, "%s: the policy could not run\n", prog);
        return 2;
    }
    for (i = 0; i < plan.n; i++) {
        const struct v5_store_entry *e = &w->ent[plan.del[i]];

        if (dry_run) {
            printf("%s: would delete %s (%llu B, class %s)\n", prog, e->path, e->bytes,
                   e->cls >= 0 ? w->cls[e->cls].name : "?");
        } else if (remove_entry(e) == 0) {
            note(w, dry_run, 0, "%s: deleted %s (%llu B, class %s)", prog, e->path, e->bytes,
                 e->cls >= 0 ? w->cls[e->cls].name : "?");
        } else {
            note(w, dry_run, 1, "%s: could not delete %s: %s", prog, e->path, strerror(errno));
        }
    }
    if (plan.n == 0) {
        note(w, dry_run, 0, "%s: nothing to delete", prog);
    }
    if (held_entries(w, &held_n, &held_bytes) > 0) {
        note(w, dry_run, 0, "%s: kept %d open entries (%llu B)", prog, (int)held_n,
             held_bytes);
    }
    note(w, dry_run, 0, "%s: freed %llu B, reserve %llu B, free was %llu B", prog,
         plan.freed, w->reserve, w->free_bytes);
    if (req_bytes > 0) {
        if (!plan.admit) {
            note(w, dry_run, 1, "%s: REFUSED %llu B into %s: %s", prog, req_bytes, req_class,
                 plan.reason);
            return 1;
        }
        note(w, dry_run, 0, "%s: admitted %llu B into %s (%s)", prog, req_bytes, req_class,
             plan.reason);
        if (req_path != NULL) {
            if (!path_is_safe(req_path)) {
                fprintf(stderr, "%s: refusing to pin %s: not under /data\n", prog, req_path);
                return 2;
            }
            if (write_pin(req_path) != 0) {
                return 2;
            }
        }
    }
    if (plan.reason[0] != '\0' && req_bytes == 0) {
        printf("%s: %s\n", prog, plan.reason);
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct world w;
    const char *config = DEFAULT_CONFIG;
    const char *cmd;
    int dry_run = 0;
    int i;
    char err[256] = "";

    memset(&w, 0, sizeof(w));
    snprintf(w.proc, sizeof(w.proc), "%s", DEFAULT_PROC);
    snprintf(w.journal, sizeof(w.journal), "%s", DEFAULT_JOURNAL);
    if (argc < 2) {
        usage(stderr);
        return 2;
    }
    cmd = argv[1];
    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
        usage(stdout);
        return 0;
    }
    /* options may appear anywhere after the subcommand */
    for (i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = 1;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config = argv[++i];
        } else if (strcmp(argv[i], "--proc") == 0 && i + 1 < argc) {
            snprintf(w.proc, sizeof(w.proc), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--journal") == 0 && i + 1 < argc) {
            snprintf(w.journal, sizeof(w.journal), "%s", argv[++i]);
        }
    }
    if (strcmp(cmd, "pin") == 0 || strcmp(cmd, "unpin") == 0) {
        const char *path = argc > 2 ? argv[2] : NULL;

        if (path == NULL || !path_is_safe(path)) {
            fprintf(stderr, "%s: %s needs a path under /data\n", prog, cmd);
            return 2;
        }
        if (strcmp(cmd, "pin") == 0) {
            return write_pin(path) == 0 ? 0 : 2;
        }
        {
            char perr[256];
            int removed = 0;

            if (v5_pin_file_remove(DEFAULT_PINS, path, &removed, perr, sizeof(perr)) != 0) {
                fprintf(stderr, "%s: %s\n", prog, perr);
                return 2;
            }
            printf("%s: %s %s\n", prog, removed ? "unpinned" : "was not pinned:", path);
            return 0;
        }
    }
    if (lg_dir_free_bytes("/data", &w.free_bytes) != 0) {
        w.free_bytes = 0;
    }
    w.pins_ok = load_pins(&w) == 0;
    if (load_config(&w, config, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s: %s\n", prog, err);
        return 2;
    }
    scan(&w);

    if (strcmp(cmd, "status") == 0) {
        return cmd_status(&w);
    }
    if (strcmp(cmd, "enforce") == 0) {
        return cmd_plan(&w, dry_run, NULL, 0, NULL);
    }
    if (strcmp(cmd, "claim") == 0) {
        unsigned long long bytes = 0;
        const char *req_path = NULL;

        if (argc < 4) {
            usage(stderr);
            return 2;
        }
        for (i = 4; i < argc - 1; i++) {
            if (strcmp(argv[i], "--path") == 0) {
                req_path = argv[i + 1];
            }
        }
        if (lg_parse_size(argv[3], &bytes) != 0 || bytes == 0) {
            fprintf(stderr, "%s: size %s: use bytes or a suffix (e.g. 32M)\n", prog, argv[3]);
            return 2;
        }
        return cmd_plan(&w, dry_run, argv[2], bytes, req_path);
    }
    fprintf(stderr, "%s: unknown command %s\n", prog, cmd);
    usage(stderr);
    return 2;
}
