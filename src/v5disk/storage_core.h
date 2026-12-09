/* storage_core - the /data budget policy, with no I/O.
 *
 * The point of this module is that the decision can be tested on a host: the
 * caller (v5disk) walks the filesystem and fills the entry list, and everything
 * that decides what to delete, in which order, and whether a new write may be
 * admitted lives here.
 *
 * Original code, MIT.
 */
#ifndef V5_STORAGE_CORE_H
#define V5_STORAGE_CORE_H

#include <stddef.h>

/* The table's row count is a data decision (classes.tsv); this is only the
 * room the parser and the plan hold for it. It sat at 16 while the table grew
 * to 18 (three sink classes, 2026-12-06): the box's v5disk refused the table,
 * exited 2, and no class was ever trimmed. The host suite's loader cut the
 * extra rows in silence, so only the box saw it - the loader now refuses a
 * table it cannot hold in full. */
#define V5_STORE_MAX_CLASSES 24
#define V5_STORE_MAX_ENTRIES 512
#define V5_STORE_MAX_PINS 256
#define V5_STORE_PIN_PATH 256

struct v5_store_class {
    char name[24];
    char path[192];
    char glob[24];
    unsigned long long cap_bytes;
    unsigned keep_newest;      /* 0 = no count limit; only droppable entries count */
    unsigned evict_order;      /* higher = gives up space first */
    char owner[48];
};

struct v5_store_entry {
    char path[256];
    unsigned long long bytes;
    long mtime;                /* seconds; ties broken by path */
    int cls;                   /* index into the class table, -1 = unclassified */
    int pinned;                /* never deleted (the rollback floor) */
    int held;                  /* still open by a process: counted, never deleted */
    int dir;                   /* 1 = a directory: deleted as a tree */
};

struct v5_store_plan {
    int del[V5_STORE_MAX_ENTRIES];   /* entry indices, in deletion order */
    unsigned n;
    unsigned long long freed;
    int admit;                        /* claim: 1 may write, 0 refused */
    char reason[128];                 /* why the last deletion or refusal */
};

/* Parse one line of the pin list into |out|, with a trailing CR/LF removed.
 * Returns 1 when the line is a pin (an absolute path), 0 when it is blank or
 * not a path, -1 when |out| cannot hold it. The list is read by the caller: this
 * module stays free of file I/O, and the caller must distinguish "no list" from
 * "no pins" - a pin is absolute (ADR-0017). The loader, the enforcer and the
 * pin-file writer share this one reading: the list is a promise, and two
 * readings of it are two promises. */
int v5_store_parse_pin(const char *line, char *out, size_t outsz);

/* Parse one TSV row of the class table. Returns 0, or -1 with |err| set. */
int v5_store_parse_class(const char *line, struct v5_store_class *out,
                         char *err, size_t errsz);

/* The class an entry named |name| in directory |dir| belongs to: the first
 * row in table order whose path is that directory and whose glob names it,
 * or -1 when no row does. A row with a narrower glob placed before a wider
 * one takes its entries out of the wider class. */
int v5_store_class_of(const struct v5_store_class *classes, unsigned ncls,
                      const char *dir, const char *name);

/* Whole-table sanity: unique names, non-empty path, cap > 0, and the caps do
 * not sum past |total_bytes|. Returns 0, or -1 with |err| set. */
int v5_store_config_ok(const struct v5_store_class *classes, unsigned ncls,
                       unsigned long long total_bytes, char *err, size_t errsz);

/* Parse the "#reserve_bytes	N" / "#total_cap_bytes	N" header line.
 * Returns 1 and sets |out| when the line is one of those, 0 otherwise. */
int v5_store_parse_header(const char *line, unsigned long long *reserve,
                          unsigned long long *total);

/* Decide what to delete. With |request_bytes| > 0 the plan also answers
 * whether that write may proceed (plan->admit), after making room for it.
 *
 * An entry that is |pinned| or |held| is never selected and never counted as
 * space a class could give up; it still counts towards the class total and the
 * cap, because the bytes really are on the partition. |held| means a running
 * process still has the file open: unlinking it frees nothing until that
 * process exits and loses content nobody can read back (measured 2026-11-16,
 * three daemon logs). The caller sets it.
 *
 * Rules, in this order:
 *   1. a class over its cap, or holding more *droppable* entries than
 *      keep_newest, drops its oldest deletable entries until it fits, or says
 *      it cannot. Pinned and open entries count towards the cap - the bytes are
 *      really there - but never towards keep_newest: a pinned file is retained
 *      by someone else's decision, so letting it consume the count would evict
 *      every new arrival in that class. Measured 2026-11-16: two pinned rootfs
 *      images filled a keep_newest 2, and the pass deleted the freshly staged
 *      image it had not seen before;
 *   2. while free + freed < reserve + request_bytes, the class with the
 *      highest evict_order that still has a deletable entry gives up its
 *      oldest one; classes with evict_order 0 and classes whose entries are all
 *      pinned or held never yield;
 *   3. the request is admitted when its class fits its cap afterwards and the
 *      reserve holds; otherwise plan->admit is 0 and plan->reason says which
 *      rule failed.
 *
 * Returns 0 when a plan was produced (admit may still be 0), or -1 on bad
 * arguments. */
int v5_store_plan(const struct v5_store_class *classes, unsigned ncls,
                  struct v5_store_entry *entries, unsigned nent,
                  unsigned long long reserve, unsigned long long free_bytes,
                  int request_cls, unsigned long long request_bytes,
                  struct v5_store_plan *plan);

#endif
