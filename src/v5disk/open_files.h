/* open_files - which paths a running process still holds open.
 *
 * Deleting a file that is open is the one deletion that frees nothing: the
 * inode stays alive until the holder exits, the bytes stay charged to the
 * partition, and the content disappears from the tree where nothing can read
 * it back. Measured on the device 2026-11-16: one enforce run unlinked three
 * live daemon logs and the boot's modem log.
 *
 * Kept apart from v5disk.c so a host test can point it at a fake /proc tree it
 * built itself, with no system path involved.
 *
 * Original code, MIT.
 */
#ifndef V5_OPEN_FILES_H
#define V5_OPEN_FILES_H

#include <stddef.h>

/* Read every open handle below |proc| (normally /proc) and keep the absolute
 * paths in |out|, up to |max|. Handles that do not name a path - a socket, a
 * pipe, an already-unlinked file - are skipped. Returns how many were kept. */
int v5_open_paths(const char *proc, char out[][256], int max);

/* Is |path| one of the open paths? For a directory - deleted as a tree - a
 * handle on anything below it counts too. */
int v5_path_is_open(const char *path, int is_dir, char held[][256], int n);

#endif
