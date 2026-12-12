/* lg6151m-mdboot monitor event contract - what the vendor cci_mdinit event loop does.
 *
 * The kernel pushes 16-byte `struct ccci_header` messages through
 * /dev/ccci_monitor (fsm_monitor_send_message, ccci_fsm_monitor.c:123):
 *   data[0] = CCCI_MAGIC_NUM (0xffffffff), data[1] = CCCI_MD_MSG (0xfaf5xxxx),
 *   word[2] = CCI_MONITOR_CH_ID (0xf0000000), reserved = resv.
 * The vendor dispatch (annot-ccci_mdinit.txt 00402bdc..00402f40) is decoded in
 * docs/investigations/ccci-mdinit-behaviour.md; this header mirrors the ids
 * from fsm/ccci_fsm_internal.h enum CCCI_MD_MSG. */
#ifndef LG_MDBOOT_MONITOR_H
#define LG_MDBOOT_MONITOR_H

#include <stdint.h>

struct ccci_msg {
    uint32_t data[2];
    uint32_t channel;
    uint32_t reserved;
};

/* data[1] values, enum CCCI_MD_MSG (kernel fsm/ccci_fsm_internal.h:88). */
#define CCCI_MD_MSG_FORCE_STOP_REQUEST   0xFAF50001u
#define CCCI_MD_MSG_FLIGHT_STOP_REQUEST   0xFAF50002u
#define CCCI_MD_MSG_FORCE_START_REQUEST   0xFAF50003u
#define CCCI_MD_MSG_FLIGHT_START_REQUEST  0xFAF50004u
#define CCI_MD_MSG_RESET_REQUEST         0xFAF50005u
#define CCCI_MD_MSG_EXCEPTION            0xFAF50006u
#define CCCI_MD_MSG_SEND_BATTERY_INFO     0xFAF50007u
#define CCCI_MD_MSG_STORE_NVRAM_MD_TYPE   0xFAF50008u
#define CCCI_MD_MSG_CFG_UPDATE            0xFAF50009u
#define CCCI_MD_MSG_RANDOM_PATTERN        0xFAF5000Au

enum monitor_action {
    MON_IGNORED = 0,      /* wrong magic/channel: logged, nothing else */
    MON_INVALID_MSG,      /* right header, id the vendor also rejects */
    MON_FORCE_STOP,       /* DO_STOP_MD, restart cci_fsd */
    MON_FLIGHT_STOP,      /* DO_STOP_MD (arg 1), restart cci_fsd */
    MON_FORCE_START,      /* re-run the start sequence */
    MON_FLIGHT_START,     /* re-run the start sequence */
    MON_RESET_REQUEST,    /* DO_STOP_MD, restart cci_fsd, re-run the start */
    MON_EXCEPTION,        /* set the exception flag */
    MON_BATTERY,          /* ioctl SEND_BATTERY_INFO */
    MON_STORE_MD_TYPE,    /* ioctl STORE_NVRAM_MD_TYPE, persist /data type */
    MON_RANDOM_PATTERN,   /* pattern from /dev/devmap, ioctl SIM_LOCK */
};

enum monitor_action monitor_decode(const struct ccci_msg *m);

/* The vendor pattern (annot 004018cc..00401a40): scramble each id with
 * rev16-per-halfword, swap byte1 of id1 with byte0 of id2 and byte2 of id1
 * with byte3 of id2 (little-endian indices), then xor. */
uint32_t monitor_simlock_pattern(uint32_t id1, uint32_t id2);

/* Two _IOR(0x64, 1, u32) reads on /dev/devmap. 0 on success. */
int monitor_pattern_ids(const char *devmap, uint32_t *id1, uint32_t *id2);

/* Persist the MD type to the vendor's /data/ccci_cfg/md_type if it differs.
 * 0 written, 1 unchanged, -1 error. */
int monitor_persist_md_type(const char *path, uint32_t md_type);

/* True when a process whose argv[0] basename is exactly "ccci_fsd" runs
 * (proc_root is injectable for tests). If absent and fsd_path is given and
 * executable, spawn it detached with the measured argv ("0 0 100"). Returns
 * 1 running-found, 0 spawned, -1 absent and not spawnable. */
int monitor_ensure_fsd(const char *proc_root, const char *fsd_path);

#endif
