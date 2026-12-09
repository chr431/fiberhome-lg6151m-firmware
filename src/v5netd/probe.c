/* probe - the arbiter's first-hop observation (ADR-0021).
 *
 * Why this exists: ADR-0020 made the default path a policy and called the
 * uplink plan the wire's liveness. The plan covers the authenticator, not the
 * wire - a port that is carriered but no longer forwarding keeps its address
 * and its default, so traffic follows it into a black hole until the next
 * supervisor round (300 s by default). Row 28 accepts a switch inside 15 s,
 * which needs an observation of the next hop, and a state machine that will
 * not treat one lost echo as an outage.
 *
 * The numbers are the model's (configs/net/net.json, "arbiter"), so an
 * operator can trade detection time against probe traffic without a build.
 * Original code, MIT.
 */
#include "probe.h"

#include <string.h>

void probe_cfg_defaults(struct probe_cfg *c)
{
    if (c == NULL) {
        return;
    }
    memset(c, 0, sizeof(*c));
    /* Off unless the model turns it on: an absent "arbiter" block keeps the
     * pre-ADR-0021 behaviour exactly, which is what a lab model wants. */
    c->enabled = 0;
    c->interval_ms = 2000;
    c->timeout_ms = 800;
    c->fail_threshold = 3;
    c->rise_threshold = 3;
}

int probe_fold(struct probe_state *s, int ok, const struct probe_cfg *c,
               unsigned long long now)
{
    enum probe_verdict was;

    if (s == NULL || c == NULL) {
        return 0;
    }
    was = s->verdict;
    if (ok) {
        s->answered++;
        s->ok_streak++;
        s->fail_streak = 0;
        s->last_answer_ms = now;
    } else {
        s->fail_streak++;
        s->ok_streak = 0;
        s->last_fail_ms = now;
    }
    /* Demote before promote: a streak cannot be both, so the order only
     * decides which sentence a reader of the code sees first. Both are
     * bounded by the thresholds, so a flapping wire costs one transition per
     * threshold crossings, not one per probe. */
    if (s->verdict != PROBE_DOWN && s->fail_streak >= c->fail_threshold) {
        s->verdict = PROBE_DOWN;
    } else if (s->verdict != PROBE_UP && s->ok_streak >= c->rise_threshold) {
        s->verdict = PROBE_UP;
    }
    return s->verdict != was;
}

const char *probe_verdict_name(enum probe_verdict v)
{
    switch (v) {
    case PROBE_UP:
        return "up";
    case PROBE_DOWN:
        return "down";
    default:
        return "unknown";
    }
}

static unsigned short inet_sum(const unsigned char *buf, size_t len)
{
    unsigned sum = 0;
    size_t i;

    for (i = 0; i + 1 < len; i += 2) {
        sum += (unsigned)((buf[i] << 8) | buf[i + 1]);
    }
    if (i < len) {
        sum += (unsigned)(buf[i] << 8);
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return (unsigned short)(~sum & 0xffffu);
}

size_t probe_build_echo(unsigned char *buf, size_t bufsz, unsigned short id,
                        unsigned short seq)
{
    size_t len = 40; /* 8 byte header + 32 byte payload */

    if (buf == NULL || bufsz < len) {
        return 0;
    }
    memset(buf, 0, len);
    buf[0] = 8; /* echo request */
    buf[1] = 0;
    buf[4] = (unsigned char)(id >> 8);
    buf[5] = (unsigned char)(id & 0xff);
    buf[6] = (unsigned char)(seq >> 8);
    buf[7] = (unsigned char)(seq & 0xff);
    /* An all-zero payload is what BusyBox ping sends and every responder on
     * this network answers; a distinctive pattern would buy nothing and would
     * have to be echoed back by whatever answers at the far end. */
    {
        unsigned short sum = inet_sum(buf, len);
        buf[2] = (unsigned char)(sum >> 8);
        buf[3] = (unsigned char)(sum & 0xff);
    }
    return len;
}

int probe_parse_reply(const unsigned char *buf, size_t len, unsigned short id,
                      unsigned short seq)
{
    size_t ihl;
    const unsigned char *icmp;

    if (buf == NULL || len < 20) {
        return 0;
    }
    ihl = (size_t)(buf[0] & 0x0f) * 4;
    if (ihl < 20 || ihl + 8 > len) {
        return 0;
    }
    if (buf[9] != 1) { /* IPPROTO_ICMP */
        return 0;
    }
    icmp = buf + ihl;
    if (icmp[0] != 0 || icmp[1] != 0) { /* echo reply, code 0 */
        return 0;
    }
    if ((((unsigned)icmp[4] << 8) | icmp[5]) != id) {
        return 0;
    }
    return ((((unsigned)icmp[6] << 8) | icmp[7]) == seq) ? 1 : 0;
}
