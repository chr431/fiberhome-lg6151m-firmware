/* V5-owned NVRAM/CCCI readiness decision and explicit marker emitter.
 *
 * Original code, MIT. Independent implementation; no vendor code or headers.
 */
#define _POSIX_C_SOURCE 200809L

#include "nvram_ready.h"

#include <fcntl.h>
#include <unistd.h>

static int observed(uint8_t value)
{
    return value != 0u;
}

struct nvram_ready_decision nvram_ready_decide(
    const struct nvram_ready_evidence *evidence)
{
    struct nvram_ready_decision out;

    out.allowed = 0;
    out.reason = NVRAM_READY_DENY_NULL_EVIDENCE;
    if (evidence == NULL) {
        return out;
    }
    if (!observed(evidence->nvram_data_view_present)) {
        out.reason = NVRAM_READY_DENY_NVRAM_VIEW;
        return out;
    }
    if (!observed(evidence->protect_data_view_present)) {
        out.reason = NVRAM_READY_DENY_PROTECT_VIEW;
        return out;
    }
    if (!observed(evidence->ccci_device_present)) {
        out.reason = NVRAM_READY_DENY_CCCI_DEVICE;
        return out;
    }
    if (!observed(evidence->image_existence_evidence)) {
        out.reason = NVRAM_READY_DENY_IMAGE_EVIDENCE;
        return out;
    }
    if (!observed(evidence->ccci_rpcd_com_ready)) {
        out.reason = NVRAM_READY_DENY_RPCD;
        return out;
    }
    if (!observed(evidence->md1_state_available) || evidence->md1_state < 0) {
        out.reason = NVRAM_READY_DENY_MD1_UNAVAILABLE;
        return out;
    }
    /* State 5 was observed as an exception. State 4 must not be assumed. */
    if (evidence->md1_state == 5) {
        out.reason = NVRAM_READY_DENY_MD1_EXCEPTION;
        return out;
    }
    out.allowed = 1;
    out.reason = NVRAM_READY_ALLOWED;
    return out;
}

const char *nvram_ready_reason_name(enum nvram_ready_reason reason)
{
    switch (reason) {
    case NVRAM_READY_ALLOWED:
        return "allowed";
    case NVRAM_READY_DENY_NULL_EVIDENCE:
        return "null_evidence";
    case NVRAM_READY_DENY_NVRAM_VIEW:
        return "nvram_view_absent";
    case NVRAM_READY_DENY_PROTECT_VIEW:
        return "protect_view_absent";
    case NVRAM_READY_DENY_CCCI_DEVICE:
        return "ccci_device_absent";
    case NVRAM_READY_DENY_IMAGE_EVIDENCE:
        return "image_evidence_absent";
    case NVRAM_READY_DENY_RPCD:
        return "ccci_rpcd_com_not_ready";
    case NVRAM_READY_DENY_MD1_UNAVAILABLE:
        return "md1_state_unavailable";
    case NVRAM_READY_DENY_MD1_EXCEPTION:
        return "md1_exception";
    default:
        return "unknown";
    }
}

int nvram_ready_emit_marker(const char *path,
                            const struct nvram_ready_evidence *evidence,
                            int allow_write)
{
    struct nvram_ready_decision decision;
    const uint8_t marker = (uint8_t)NVRAM_READY_MARKER_BYTE;
    ssize_t written;
    int fd;

    if (!allow_write || path == NULL || path[0] == '\0') {
        return -1;
    }
    decision = nvram_ready_decide(evidence);
    if (!decision.allowed) {
        return -1;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return -1;
    }
    written = write(fd, &marker, NVRAM_READY_MARKER_LEN);
    if (close(fd) != 0 || written != (ssize_t)NVRAM_READY_MARKER_LEN) {
        return -1;
    }
    return 0;
}
