/* lg6151m-mdfs - the NVRAM bin region. Original code, MIT.
 *
 * The file service's 0x1021 ("restore") names a record under one FsRootDir and
 * expects it to be put back from the bin region. The vendor does that with
 * libnvram's NVM_RestoreFromBinRegion_OneFile -> NVM_CheckData_OneFile ->
 * NVM_RestoreFromFiles_OneFile chain: the backup partition is materialised into
 * two files beside the record tree, and the named record is copied out of them
 * (docs/investigations/ccci-rpcd-fsd.md, round thirty-eight).
 *
 * The two files are the whole contract, and both are laid out by the vendor, not
 * by us:
 *
 *   AllMap   40-byte header, then N entries of 140 bytes, each
 *            { u32 type, u32 start, u32 size, char path[128] }
 *            header word 0 is the self-checksum of AllFile:
 *            alternating xor/add over its 32-bit words, plus the trailing
 *            partial word, xor its length.
 *   AllFile  the concatenation of the entries' data, in offset order.
 *
 * The paths inside AllMap are absolute (not modem drive letters), so a lookup
 * is a plain strcmp against the path this daemon resolved.
 */
#ifndef LG_MDFS_FS_BINREGION_H
#define LG_MDFS_FS_BINREGION_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FS_BINREGION_HDR 40u
#define FS_BINREGION_ENTRY 140u
#define FS_BINREGION_PATH 128u
/* The largest record the map names on this board is 1,076,200 bytes; the
 * largest NVRAM record measured anywhere is 43,808. A restore that asks for
 * more than this is a map we should not trust. */
#define FS_BINREGION_MAX (16u * 1024u * 1024u)

struct fs_binregion_entry {
    uint32_t type;
    uint32_t start;
    uint32_t size;
    char path[FS_BINREGION_PATH];
};

struct fs_binregion {
    int map_fd;
    int file_fd;
    uint32_t entries;
    uint32_t file_size;
    uint32_t checksum;   /* header word 0, the vendor's own self-check */
};

/* Where the region lives. Defaults to /mnt/vendor/nvdata; a bench sets its own
 * tree so a test never reads the device's NVRAM. */
void fs_binregion_set_dir(const char *dir);
const char *fs_binregion_dir(void);

/* Restore one record. Answers 0 when the file now holds the region's bytes
 * (whether they had to be written or already did), or a negative value:
 *   -1  the region could not be opened, or its self-checksum does not hold
 *   -2  the region holds no such record
 *   -3  the record's bytes could not be written or did not read back
 * why (when non-NULL) receives the vendor's own wording for the same arm, and
 * *wrote says whether a write happened. */
int fs_binregion_restore(const char *path, char *why, size_t whycap, int *wrote);

/* The pieces, for a host test that builds a region of its own. */
uint32_t fs_binregion_checksum(int fd, uint32_t *ok);
int fs_binregion_open(struct fs_binregion *br, const char *map_path,
                      const char *file_path);
void fs_binregion_close(struct fs_binregion *br);
int fs_binregion_find(struct fs_binregion *br, const char *path,
                      struct fs_binregion_entry *out);

#ifdef __cplusplus
}
#endif

#endif /* LG_MDFS_FS_BINREGION_H */
