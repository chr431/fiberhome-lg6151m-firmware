/* ccb.c - CCB user registration for lg6151m-mdboot. Original code, MIT.
 * The contract comment in ccb.h carries the provenance; this file stays
 * byte-faithful to the vendor writes (instruction-level: libccci.so
 * cci_ccb_ctrl_put 0x2334-0x24dc, 2026-11-13).
 */
#include "ccb.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define CCB_CTRL_DEV "/dev/ccci_ccb_ctrl"
#define CCI_IOC_MAGIC 'C'
#define CCI_IOC_GET_CCB_CONFIG_LENGTH _IOR(CCI_IOC_MAGIC, 63, unsigned int)
#define CCI_IOC_GET_CCB_CONFIG _IOWR(CCI_IOC_MAGIC, 64, struct ccb_config)
#define CCI_IOC_CCB_CTRL_INFO _IOWR(CCI_IOC_MAGIC, 71, struct ccb_ctrl_info)

void ccb_fill_slot(void *slot, const struct ccb_config *cfg)
{
    uint32_t *w = slot;

    memset(w, 0, CCB_SLOT_BYTES);
    w[5] = cfg->dl_page_size;  /* +20 */
    w[6] = cfg->dl_buff_size;  /* +24 */
    w[7] = CCB_GUARD_MAGIC;    /* +28: dl_guard_band_e */
    w[13] = cfg->ul_page_size; /* +52 */
    w[14] = cfg->ul_buff_size; /* +56 */
    w[15] = CCB_GUARD_MAGIC;   /* +60: ul_guard_band_e */
}

size_t ccb_write_user_slots(uint8_t *map, uint32_t ctrl_offset,
                            const struct ccb_config *cfgs, size_t n,
                            uint32_t user)
{
    uint8_t *desc = map + (size_t)ctrl_offset * CCB_SLOT_BYTES;
    size_t written = 0;
    size_t i;

    for (i = 0; i < n; i++) {
        if (cfgs[i].user_id != user)
            continue;
        ccb_fill_slot(desc + written * CCB_SLOT_BYTES, &cfgs[i]);
        written++;
    }
    return written;
}

static int ccb_read_table(int fd, struct ccb_config *cfgs, unsigned int *n_out)
{
    unsigned int n = 0;
    unsigned int i;

    if (ioctl(fd, CCI_IOC_GET_CCB_CONFIG_LENGTH, &n) != 0) {
        printf("mdboot.warn=ccb GET_CCB_CONFIG_LENGTH: %s\n", strerror(errno));
        return -1;
    }
    if (n == 0 || n > CCB_MAX_CONFIGS) {
        printf("mdboot.warn=ccb config length %u out of range\n", n);
        return -1;
    }
    for (i = 0; i < n; i++) {
        /* the kernel takes user_id as the array index and overwrites it */
        cfgs[i].user_id = i;
        if (ioctl(fd, CCI_IOC_GET_CCB_CONFIG, &cfgs[i]) != 0) {
            printf("mdboot.warn=ccb GET_CCB_CONFIG %u: %s\n", i, strerror(errno));
            return -1;
        }
    }
    *n_out = n;
    return 0;
}

int ccb_register_users(void)
{
    struct ccb_config cfgs[CCB_MAX_CONFIGS];
    unsigned int n = 0;
    uint32_t user;
    int fd;

    fd = open(CCB_CTRL_DEV, O_RDWR);
    if (fd < 0) {
        printf("mdboot.warn=ccb open %s: %s\n", CCB_CTRL_DEV, strerror(errno));
        return 0; /* the vendor logs and continues; so do we */
    }
    if (ccb_read_table(fd, cfgs, &n) != 0) {
        close(fd);
        return 0;
    }
    printf("mdboot.ccb.configs=%u\n", n);

    for (user = 0; user < CCB_USERS; user++) {
        struct ccb_ctrl_info ci;
        uint8_t *map;
        size_t slots;

        size_t need_slots = 0;
        size_t max_slots;
        size_t i;

        memset(&ci, 0, sizeof ci);
        ci.user_id = user;
        if (ioctl(fd, CCI_IOC_CCB_CTRL_INFO, &ci) != 0) {
            printf("mdboot.warn=ccb CTRL_INFO user%u: %s\n", user, strerror(errno));
            continue;
        }
        for (i = 0; i < n; i++) {
            if (cfgs[i].user_id == user)
                need_slots++;
        }
        if (need_slots == 0) {
            printf("mdboot.warn=ccb user%u has no slots\n", user);
            continue;
        }
        max_slots = ci.ctrl_length / CCB_SLOT_BYTES;
        if (ci.ctrl_length == 0 || ci.ctrl_offset > max_slots ||
            need_slots > max_slots - ci.ctrl_offset) {
            printf("mdboot.warn=ccb user%u bounds exceeded (offset=%u need=%zu len=%u)\n",
                   user, ci.ctrl_offset, need_slots, ci.ctrl_length);
            continue;
        }
        map = mmap(NULL, ci.ctrl_length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            printf("mdboot.warn=ccb mmap user%u len=%u: %s\n", user, ci.ctrl_length,
                   strerror(errno));
            continue;
        }
        slots = ccb_write_user_slots(map, ci.ctrl_offset, cfgs, n, user);
        munmap(map, ci.ctrl_length);
        printf("mdboot.ccb.user%u=slots:%zu offset:%u\n", user, slots, ci.ctrl_offset);
    }
    close(fd);
    return 0;
}
