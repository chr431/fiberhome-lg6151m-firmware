/* V5-owned CCCI modem-bootstrap decisions.
 *
 * Original code, MIT. Independent implementation: every constant here was
 * recovered from V5's own kernel source (drivers/misc/mediatek/eccci/inc/
 * ccci_core.h, ccci_modem.h) and from behaviour measured on the device on
 * 2026-11-12 (docs/investigations/ccci-mdinit-behaviour.md). No vendor header,
 * source or binary is linked, included or required.
 *
 * The pure functions take bytes in and give values out, so the host test suite
 * covers them without a modem: the boot-data word layout, the
 * /sys/kernel/ccci/boot line and the NVRAM marker contract.
 */
#ifndef LG_MDBOOT_MDBOOT_H
#define LG_MDBOOT_MDBOOT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* CCCI_IOC_SET_BOOT_DATA takes unsigned int[16]; see ccci_core.h:217-218. */
#define MDBOOT_BOOT_DATA_WORDS 16u

/* Word indices the kernel reads; ccci_modem.h:93-96, ccci_modem.c:1021-1026. */
#define MDBOOT_W_MDLOG_MODE 0u
#define MDBOOT_W_SBP_CODE   1u
#define MDBOOT_W_DUMP_FLAG  2u
#define MDBOOT_W_BOOT_MODE  3u

/* MD_DBG_DUMP_INVALID: "no dump request". ccci_modem.c:1024. */
#define MDBOOT_DBG_DUMP_INVALID 0xFFFFFFFFu

/* State the MD must reach before the data path exists; ccci_fsm state 4 is
 * "ready". The vendor daemon and /sys/kernel/ccci/boot agree on the number. */
#define MDBOOT_STATE_READY 4

struct mdboot_boot_data {
    uint32_t mdlog_mode;
    uint32_t sbp_code;
    uint32_t dbg_dump;
    uint32_t boot_mode;
};

/* The values the vendor daemon produced on this board, measured from its own
 * kernel log on 2026-11-12:
 *   "set md boot data:mdl=0 sbp=0 dbg_dump=-1 bootMode=0"
 * They are defaults, not claims: the caller may override any field. */
void mdboot_boot_data_defaults(struct mdboot_boot_data *out);

/* Pack into the 16-word array the ioctl copies. Words 4..15 are zero. */
void mdboot_pack_boot_data(const struct mdboot_boot_data *in,
                           uint32_t out[MDBOOT_BOOT_DATA_WORDS]);

/* Parse one /sys/kernel/ccci/boot line, e.g.
 *   "md1:4 | md2:n/a | md3:n/a | md4:n/a | md5:n/a"
 * md_index is 1-based. Returns the state, or -1 when that modem is absent,
 * "n/a", unparsable or out of range. A trailing newline is not required. */
int mdboot_parse_md_state(const char *line, unsigned md_index);

/* The NVRAM readiness marker contract: exactly the one byte '1' means ready,
 * '0' means refused. Anything else (empty, short, other bytes) is unknown. */
int mdboot_parse_nvram_marker(const unsigned char *buf, size_t len);

/* "0".."5" for the FSM states this board can report, "unknown" otherwise. */
const char *mdboot_state_name(int state);

#ifdef __cplusplus
}
#endif

#endif /* LG_MDBOOT_MDBOOT_H */
