/* Internal declarations shared across lg6151m-mdfs fs_serve_*.c units. */
#ifndef LG_MDFS_FS_SERVE_INTERNAL_H
#define LG_MDFS_FS_SERVE_INTERNAL_H

#include "fs_serve.h"

#include <dirent.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define FS_FIND_HANDLES 128u
/* the vendor's own buffers: a converted name, and a joined path, are 0x1000
 * each, and a frame cannot carry a name that would fill the second */
#define FS_NAME_MAX 0x1000

#define ERR_NOTFOUND  0xFFFFFFEDu /* -19: no root holds the path */
#define ERR_ENOENT    0xFFFFFFF7u /* -9 */
#define ERR_UNKNOWN   0xFFFFFFFEu /* -2: an op this service never had */
#define ERR_BADHANDLE 0xFFFFFFF6u /* -10: invalid handle */
#define ERR_NOMORE    0xFFFFFFFAu /* -6: no more files */
#define ERR_TOOLONG   0xFFFFFFCFu /* -49: name past vendor buffer */

struct pkt_iter {
    const uint8_t *p;
    size_t left;
};

struct fs_find {
    DIR *stream;                        /* NULL when the slot is free */
    uint8_t need;                       /* attribute bits a listed entry must have */
    uint8_t mask;                       /* attribute bits a listed entry must not have */
    char dir[FS_PATH_MAX * 2u];         /* the directory the stream reads */
    char pattern[FS_PATH_MAX];
};

extern int fs_g_talk;

#define SAY(...)                         \
    do {                                 \
        if (fs_g_talk)                   \
            printf(__VA_ARGS__);         \
    } while (0)

uint32_t fs_rd32(const uint8_t *p);
int fs_pkt_next(struct pkt_iter *it, const uint8_t **data, uint32_t *len);
int fs_name_of(const uint8_t *p, uint32_t len, char *out, size_t cap);
uint32_t fs_errno_code(int e);
int fs_handle_fd(struct fs_server *s, uint32_t handle);

/* fs_serve_dir.c */
int fs_convert_name(const uint8_t *p, uint32_t len, char *out, size_t cap);
size_t fs_serve_create_dir(struct fs_server *s, struct pkt_iter it,
                           uint8_t *reply, size_t cap, uint32_t slot);
size_t fs_serve_remove_dir(struct fs_server *s, struct pkt_iter it,
                           uint8_t *reply, size_t cap, uint32_t slot);
size_t fs_serve_size(struct fs_server *s, struct pkt_iter it,
                     uint8_t *reply, size_t cap, uint32_t slot);
size_t fs_serve_move(struct fs_server *s, struct pkt_iter it,
                     uint8_t *reply, size_t cap, uint32_t slot);

/* fs_serve_find.c */
void fs_find_reset(void);
size_t fs_serve_get_attr(struct pkt_iter it, uint8_t *reply, size_t cap,
                         uint32_t slot);
size_t fs_serve_find_first(struct pkt_iter it, uint8_t *reply, size_t cap,
                           uint32_t slot);
size_t fs_serve_find_next(struct pkt_iter it, uint8_t *reply, size_t cap,
                          uint32_t slot);
size_t fs_serve_find_close(struct pkt_iter it, uint8_t *reply, size_t cap,
                           uint32_t slot);
size_t fs_serve_file_detail(struct pkt_iter it, uint8_t *reply, size_t cap,
                            uint32_t slot);

#endif
