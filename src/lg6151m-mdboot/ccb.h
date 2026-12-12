/* ccb.h - the CCB user registration the vendor performs before DO_START_MD.
 * Original code, MIT.
 *
 * Contract (2026-11-13, three-way verified: libccci.so disassembly
 * cci_ccb_init_users/ccci_ccb_ctrl_put/ccci_ccb_ctrl_get, the kernel
 * handlers in port/port_smem.c and the structures in cci_core.h):
 *
 *   fd  = open("/dev/ccci_ccb_ctrl", O_RDWR)
 *   ioctl(fd, GET_CCB_CONFIG_LENGTH, &n)
 *   for i in [0, n): e.user_id = i; ioctl(fd, GET_CCB_CONFIG, &e)
 *       -> e = kernel ccb_configs[i] with user_id rebased to CCB-relative
 *   for user in {0, 1, 2}:
 *       ci.user_id = user; ioctl(fd, CCB_CTRL_INFO, &ci)
 *           -> ctrl_offset (in 64-byte units), ctrl_addr, ctrl_length
 *       base = mmap(NULL, ci.ctrl_length, RW, SHARED, fd, 0)
 *       for each config of this user, in table order:
 *           write one 64-byte slot at base + ctrl_offset*64 + k*64
 *
 * One slot is two 32-byte buffer headers (kernel DEBUG_FOR_CCB layout),
 * every field zero except the sizes and the end guards:
 *
 *   DL: [20]=dl_page_size [24]=dl_buff_size [28]=0xEEFF0011
 *   UL: [52]=ul_page_size [56]=ul_buff_size [60]=0xEEFF0011
 *
 * The vendor's init_users ignores every failure (it returns 0 unconditionally
 * and only logs); so does this one.
 */
#ifndef LG_MDBOOT_CCB_H
#define LG_MDBOOT_CCB_H

#include <stddef.h>
#include <stdint.h>

/* kernel cci_core.h: struct cci_ccb_config, 24 bytes as ioctl payload */
struct ccb_config {
    uint32_t user_id;
    uint8_t core_id;
    uint8_t pad[3];
    uint32_t dl_page_size;
    uint32_t ul_page_size;
    uint32_t dl_buff_size;
    uint32_t ul_buff_size;
};

/* kernel cci_core.h: struct ccb_ctrl_info, 16 bytes */
struct ccb_ctrl_info {
    uint32_t user_id;
    uint32_t ctrl_offset; /* in 64-byte slots */
    uint32_t ctrl_addr;   /* physical, for logging */
    uint32_t ctrl_length;
};

#define CCB_GUARD_MAGIC 0xEEFF0011u
#define CCB_SLOT_BYTES 64
#define CCB_USERS 3 /* cci_ccb_init_users registers users 0, 1 and 2 */
#define CCB_MAX_CONFIGS 64

/* Pure, host-testable: write one 64-byte slot (DL header + UL header). */
void ccb_fill_slot(void *slot, const struct ccb_config *cfg);

/* Pure, host-testable: write all slots of `user` at
 * map + ctrl_offset*64, consecutive in table order; returns slot count. */
size_t ccb_write_user_slots(uint8_t *map, uint32_t ctrl_offset,
                            const struct ccb_config *cfgs, size_t n,
                            uint32_t user);

/* Device side: the full vendor sequence above. Logs mdboot.warn lines on
 * failure and always returns 0, exactly like the vendor's init_users. */
int ccb_register_users(void);

#endif /* LG_MDBOOT_CCB_H */
