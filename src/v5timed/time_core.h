/* time_core - the SNTP decision as pure functions.
 *
 * The board has no RTC (physical fact, board-facts section 5): until a time
 * service succeeds, every timestamp the system writes is wrong, and V4 once
 * misread a seven-minute offset as an uncommanded reboot. These functions
 * build and validate one NTP exchange; the daemon owns only sockets and the
 * clock. Everything hostile - a short packet, a wrong mode, a kiss-of-death,
 * a zero transmit stamp, a 1970 answer, an offset larger than a leap-second
 * table could ever explain twice - is rejected here, in the host tests.
 */
#ifndef TIME_CORE_H
#define TIME_CORE_H

#include <stddef.h>
#include <stdint.h>

#define V5_NTP_PACKET 48

/* Build an NTPv3 client request: LI=0, VN=3, Mode=3, zero transmit time so a
 * spoofed reflection cannot pass as a fresh answer. */
void v5_ntp_request(uint8_t pkt[V5_NTP_PACKET]);

/* One parsed server answer. All times are milliseconds on the caller's
 * monotonic-ish clock; t1 = request sent, t4 = answer received. */
struct v5_ntp_answer {
    long long offset_ms;   /* ((t2-t1) + (t3-t4)) / 2 */
    long long delay_ms;    /* (t4-t1) - (t3-t2) */
    int stratum;           /* 1..15 */
    int leap;              /* 0..3 as sent */
    uint64_t transmit_ms;  /* the server's transmit stamp, NTP epoch */
};

/* Validate and parse a reply. Returns 0 and fills ans, or -1 with a short
 * static reason in *why (safe to log): wrong length, wrong version, not a
 * server answer, kiss-of-death (stratum 0), stratum > 15, a zero or
 * non-sane transmit stamp, or a computed offset beyond max_offset_ms. */
int v5_ntp_parse(const uint8_t *rsp, size_t n, long long t1_ms, long long t4_ms,
                 long long max_offset_ms, struct v5_ntp_answer *ans, const char **why);

/* NTP epoch (1900) to Unix epoch (1970), in seconds. */
#define V5_NTP_UNIX_DELTA_SECONDS 2208988800LL

/* Decode an NTP 64-bit stamp to milliseconds since the Unix epoch. A zero
 * pair (0,0) decodes to 0 = "no time" and callers must not use it. */
long long v5_ntp_stamp_unix_ms(uint32_t seconds, uint32_t fraction);

/* Is this a real date? The squashfs epoch is 1970 and the vendor floor
 * booted 2021: anything before 2022-01-01 is a fake date nobody gave us. */
int v5_time_epoch_sane(long long unix_ms);

/* Step decision: before the first sync a step is always worth it (that is
 * the point - the clock is wrong); after it, only an offset beyond
 * step_ms buys a jump, so a flapping server cannot yank the clock. */
int v5_time_should_step(int have_sync, long long offset_ms, long long step_ms);

/* 1 when the offset is small enough to call the clock synced. */
int v5_time_synced(long long offset_ms, long long synced_within_ms);

#endif
