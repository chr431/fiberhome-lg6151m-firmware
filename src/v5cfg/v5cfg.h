/* v5cfg - versioned JSON configuration: atomic write, backup, restore.
 *
 * On-disk envelope: {"schema":"v5.cfg.v1","version":N,"updated_at":"...","data":{...}}
 * A legacy bare JSON object is accepted and migrated to version 1 on load.
 */
#ifndef V5CFG_H
#define V5CFG_H

#include <stddef.h>

#include "lg_json.h"

#define V5_CFG_SCHEMA "v5.cfg.v1"
#define V5_CFG_VERSION 1

struct v5_cfg_doc {
    unsigned long long version;
    char updated_at[32];
    struct lg_json *data; /* always an object while loaded */
};

void v5_cfg_init_doc(struct v5_cfg_doc *doc);
void v5_cfg_free_doc(struct v5_cfg_doc *doc);
/* 1 == loaded, 0 == absent (new empty doc), -1 == error. */
int v5_cfg_load(const char *path, struct v5_cfg_doc *doc, char *err, size_t errsz);
int v5_cfg_save(const char *path, struct v5_cfg_doc *doc, char *err, size_t errsz);
int v5_cfg_backup(const char *path, char *err, size_t errsz);
int v5_cfg_restore(const char *path, char *err, size_t errsz);
const struct lg_json *v5_cfg_get_node(const struct v5_cfg_doc *doc, const char *dotted);
int v5_cfg_set_text(struct v5_cfg_doc *doc, const char *dotted, const char *value,
                    char *err, size_t errsz);
int v5_cfg_delete(struct v5_cfg_doc *doc, const char *dotted, char *err, size_t errsz);
int v5_cfg_validate(const struct v5_cfg_doc *doc, char *err, size_t errsz);

#endif
