#include "time_core.h"

#include <string.h>

void v5_ntp_request(uint8_t pkt[V5_NTP_PACKET])
{
    memset(pkt, 0, V5_NTP_PACKET);
    pkt[0] = 0x1b; /* LI=0, VN=3, Mode=3 (client) */
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

long long v5_ntp_stamp_unix_ms(uint32_t seconds, uint32_t fraction)
{
    long long secs = (long long)seconds - V5_NTP_UNIX_DELTA_SECONDS;

    if (seconds == 0 && fraction == 0) {
        return 0;
    }
    return secs * 1000 + (((long long)fraction * 1000) >> 32);
}

int v5_time_epoch_sane(long long unix_ms)
{
    /* 2022-01-01T00:00:00Z = 1640995200000 ms. */
    return unix_ms >= 1640995200000LL && unix_ms < 4102444800000LL; /* < 2100 */
}

int v5_time_should_step(int have_sync, long long offset_ms, long long step_ms)
{
    long long mag = offset_ms < 0 ? -offset_ms : offset_ms;

    if (!have_sync) {
        return 1; /* the clock is wrong; a sane answer is the fix */
    }
    return mag > step_ms;
}

int v5_time_synced(long long offset_ms, long long synced_within_ms)
{
    long long mag = offset_ms < 0 ? -offset_ms : offset_ms;

    return mag <= synced_within_ms;
}

int v5_ntp_parse(const uint8_t *rsp, size_t n, long long t1_ms, long long t4_ms,
                 long long max_offset_ms, struct v5_ntp_answer *ans, const char **why)
{
    long long t2, t3, offset, delay;
    int version, mode, stratum;

    if (rsp == NULL || n < V5_NTP_PACKET) {
        *why = "short packet";
        return -1;
    }
    version = (rsp[0] >> 3) & 0x7;
    mode = rsp[0] & 0x7;
    if (version < 1 || version > 4) {
        *why = "version";
        return -1;
    }
    if (mode != 4 && mode != 5) { /* server, or broadcast accepted as passive */
        *why = "not a server answer";
        return -1;
    }
    stratum = (int)rsp[1];
    if (stratum == 0) {
        *why = "kiss of death";
        return -1;
    }
    if (stratum > 15) {
        *why = "stratum";
        return -1;
    }
    t2 = v5_ntp_stamp_unix_ms(be32(rsp + 32), be32(rsp + 36)); /* receive */
    t3 = v5_ntp_stamp_unix_ms(be32(rsp + 40), be32(rsp + 44)); /* transmit */
    if (t2 == 0 || t3 == 0) {
        *why = "zero timestamp";
        return -1;
    }
    if (!v5_time_epoch_sane(t2) || !v5_time_epoch_sane(t3)) {
        *why = "insane timestamp";
        return -1;
    }
    offset = ((t2 - t1_ms) + (t3 - t4_ms)) / 2;
    delay = (t4_ms - t1_ms) - (t3 - t2);
    if (delay < 0) {
        *why = "negative delay";
        return -1;
    }
    {
        long long mag = offset < 0 ? -offset : offset;
        if (mag > max_offset_ms) {
            *why = "offset beyond bound";
            return -1;
        }
    }
    memset(ans, 0, sizeof(*ans));
    ans->offset_ms = offset;
    ans->delay_ms = delay;
    ans->stratum = stratum;
    ans->leap = (rsp[0] >> 6) & 0x3;
    ans->transmit_ms = (uint64_t)t3;
    return 0;
}
