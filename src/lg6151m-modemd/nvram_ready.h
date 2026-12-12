/* V5-owned NVRAM/CCCI readiness decision and explicit marker emitter.
 *
 * Original code, MIT. Independent implementation; no vendor code or headers.
 *
 * This module represents the observed one-byte ASCII '1' marker contract. It
 * does not fabricate readiness. The pure decision function considers only
 * supplied evidence. A marker is written only by an explicit caller action
 * after all gates pass; no fixed device path is embedded in the library.
 */
#ifndef LG_MODEMD_NVRAM_READY_H
#define LG_MODEMD_NVRAM_READY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Observed consumer contract: one byte, ASCII '1'. */
#define NVRAM_READY_MARKER_BYTE 0x31u
#define NVRAM_READY_MARKER_LEN  1u

/* Evidence is supplied by a separately tested collector. Values are boolean
 * observations (0 = false/absent, nonzero = observed/present). md1_state is a
 * raw parsed state; -1 means unavailable. The shim never claims a state. */
struct nvram_ready_evidence {
    uint8_t nvram_data_view_present;
    uint8_t protect_data_view_present;
    uint8_t ccci_device_present;
    uint8_t image_existence_evidence;
    uint8_t ccci_rpcd_com_ready;
    uint8_t md1_state_available;
    int md1_state;
};

enum nvram_ready_reason {
    NVRAM_READY_ALLOWED = 0,
    NVRAM_READY_DENY_NULL_EVIDENCE,
    NVRAM_READY_DENY_NVRAM_VIEW,
    NVRAM_READY_DENY_PROTECT_VIEW,
    NVRAM_READY_DENY_CCCI_DEVICE,
    NVRAM_READY_DENY_IMAGE_EVIDENCE,
    NVRAM_READY_DENY_RPCD,
    NVRAM_READY_DENY_MD1_UNAVAILABLE,
    NVRAM_READY_DENY_MD1_EXCEPTION
};

struct nvram_ready_decision {
    int allowed;
    enum nvram_ready_reason reason;
};

/* Pure, fail-closed decision. Does no I/O and mutates no caller state. */
struct nvram_ready_decision nvram_ready_decide(
    const struct nvram_ready_evidence *evidence);

/* Stable short reason names for logs and tests. */
const char *nvram_ready_reason_name(enum nvram_ready_reason reason);

/* Explicit emitter. allow_write must be nonzero and the decision must pass.
 * Writes exactly one ASCII '1' byte to path using O_WRONLY|O_CREAT|O_TRUNC.
 * Returns 0 on success, -1 on a gate/argument/write failure. Tests supply a
 * temporary caller-selected path; the library has no fixed /tmp default. */
int nvram_ready_emit_marker(const char *path,
                            const struct nvram_ready_evidence *evidence,
                            int allow_write);

#ifdef __cplusplus
}
#endif

#endif /* LG_MODEMD_NVRAM_READY_H */
