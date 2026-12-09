/* pin_file - the pin list as a file operation that survives a power cut.
 *
 * /data/v5/storage.pin is a promise: "this path is never deleted". A promise
 * that is only in the page cache is not a promise - measured 2026-11-16, a pin
 * appended seconds before a power cycle came back as a block of NUL bytes and
 * the path it named was silently unpinned, while the tool had printed "pinned".
 *
 * So an append here is: repair a missing trailing newline, append, fsync, close,
 * read the file back through the same parser the enforcer uses, and only then
 * report success. A caller that ignores the result is telling the operator
 * something that may not be true.
 *
 * Original code, MIT.
 */
#ifndef V5_PIN_FILE_H
#define V5_PIN_FILE_H

#include <stddef.h>

/* Append |path| to the list at |list_path| unless it is already there, and
 * prove it by reading the file back. Returns 0 when the path is on the medium
 * and parses, -1 otherwise with |err| set. */
int v5_pin_file_append(const char *list_path, const char *path, char *err, size_t errsz);

/* Remove |path| from the list. *removed is 1 when a line went, 0 when it was
 * not there. Returns 0 on success (including "not there"), -1 on I/O failure. */
int v5_pin_file_remove(const char *list_path, const char *path, int *removed, char *err,
                       size_t errsz);

/* 1 when the list holds exactly |path|, 0 when it does not or cannot be read. */
int v5_pin_file_lists(const char *list_path, const char *path);

#endif
