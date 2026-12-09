/* wifi_nl - nl80211 over generic netlink. Original code, MIT. */
#define _GNU_SOURCE
#include "wifi_nl.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <linux/genetlink.h>
#include <linux/netlink.h>

/* nl80211 uapi constants this tool needs. They are stable ABI; naming them
 * here keeps the build independent of whether the cross toolchain ships the
 * kernel's nl80211.h. Values are from linux/nl80211.h. */
#define V5_NL80211_CMD_GET_INTERFACE 5
#define V5_NL80211_CMD_NEW_INTERFACE 7
/* 8, not 9: 9 is NL80211_CMD_GET_KEY. Measured 2026-11-16 - an off-by-one here
 * sends GET_KEY with an ifindex, the kernel answers ENETDOWN and nothing is
 * deleted, which looks like a driver refusal until you check the enum. */
#define V5_NL80211_CMD_DEL_INTERFACE 8

#define V5_NL80211_ATTR_WIPHY 1
#define V5_NL80211_ATTR_IFINDEX 3
#define V5_NL80211_ATTR_IFNAME 4
#define V5_NL80211_ATTR_IFTYPE 5
#define V5_NL80211_ATTR_MAC 6
/* 52 is NL80211_ATTR_SSID: the SSID a running AP beacons. It is the one fact
 * that proves a WiFi control took effect - the runtime config the box wrote is
 * an intention, this is the kernel's answer. */
#define V5_NL80211_ATTR_SSID 52

/* Userspace has no NLA_* accessors. Some toolchains ship NLA_ALIGN/NLA_HDRLEN
 * in <linux/netlink.h> and some do not, so define only what is missing. */
#ifndef NLA_ALIGNTO
#define NLA_ALIGNTO 4
#endif
#ifndef NLA_ALIGN
#define NLA_ALIGN(len) (((len) + NLA_ALIGNTO - 1) & ~(NLA_ALIGNTO - 1))
#endif
#ifndef NLA_HDRLEN
#define NLA_HDRLEN ((int)NLA_ALIGN(sizeof(struct nlattr)))
#endif
#ifndef NLA_DATA
#define NLA_DATA(nla) ((void *)((char *)(nla) + NLA_HDRLEN))
#endif
#ifndef NLA_OK
#define NLA_OK(nla, len) ((len) >= (int)sizeof(struct nlattr) && \
                          (nla)->nla_len >= sizeof(struct nlattr) && \
                          (nla)->nla_len <= (len))
#endif
#ifndef NLA_NEXT
#define NLA_NEXT(nla, len) ((len) -= (int)NLA_ALIGN((nla)->nla_len), \
                            (struct nlattr *)((char *)(nla) + NLA_ALIGN((nla)->nla_len)))
#endif

struct msg {
    unsigned char buf[WIFI_NL_BUFSZ];
    size_t len;
};

static int err_set(char *err, size_t errsz, const char *what, int e)
{
    if (err != NULL && errsz > 0) {
        snprintf(err, errsz, "%s: %s", what, strerror(e));
    }
    return -e;
}

/* ---- encoding --------------------------------------------------------- */

static int msg_init(struct msg *m, size_t cap, uint16_t family_id, uint16_t flags,
                    uint32_t seq, uint8_t cmd, uint8_t version)
{
    struct nlmsghdr *nlh;
    struct genlmsghdr *gh;

    if (cap > sizeof(m->buf)) {
        cap = sizeof(m->buf);
    }
    if (cap < NLMSG_HDRLEN + GENL_HDRLEN) {
        return 0;
    }
    memset(m, 0, sizeof(*m));
    nlh = (struct nlmsghdr *)m->buf;
    nlh->nlmsg_len = NLMSG_HDRLEN + GENL_HDRLEN;
    nlh->nlmsg_type = family_id;
    nlh->nlmsg_flags = flags;
    nlh->nlmsg_seq = seq;
    nlh->nlmsg_pid = 0;
    gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
    gh->cmd = cmd;
    gh->version = version;
    gh->reserved = 0;
    m->len = NLMSG_ALIGN(nlh->nlmsg_len);
    return 1;
}

static int msg_attr(struct msg *m, uint16_t type, const void *data, size_t len)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *)m->buf;
    struct nlattr *nla;
    size_t alen = (size_t)NLA_HDRLEN + len;
    size_t off = m->len;

    if (off + NLA_ALIGN(alen) > sizeof(m->buf)) {
        return 0;
    }
    nla = (struct nlattr *)(m->buf + off);
    nla->nla_type = type;
    nla->nla_len = (uint16_t)alen;
    if (len > 0 && data != NULL) {
        memcpy((unsigned char *)nla + NLA_HDRLEN, data, len);
    }
    memset((unsigned char *)nla + alen, 0, (size_t)NLA_ALIGN(alen) - alen);
    m->len = off + (size_t)NLA_ALIGN(alen);
    nlh->nlmsg_len = (uint32_t)m->len;
    return 1;
}

size_t wifi_nl_build_get_family(unsigned char *buf, size_t cap, uint32_t seq,
                                const char *family_name)
{
    struct msg m;

    if (!msg_init(&m, cap, GENL_ID_CTRL, NLM_F_REQUEST, seq,
                  CTRL_CMD_GETFAMILY, 1)) {
        return 0;
    }
    if (!msg_attr(&m, CTRL_ATTR_FAMILY_NAME, family_name, strlen(family_name) + 1)) {
        return 0;
    }
    memcpy(buf, m.buf, m.len);
    return m.len;
}

size_t wifi_nl_build_new_interface(unsigned char *buf, size_t cap, uint16_t family_id,
                                   uint32_t seq, uint32_t wiphy, const char *ifname,
                                   uint32_t iftype, const uint8_t *mac)
{
    struct msg m;

    if (!msg_init(&m, cap, family_id, (uint16_t)(NLM_F_REQUEST | NLM_F_ACK), seq,
                  V5_NL80211_CMD_NEW_INTERFACE, 1)) {
        return 0;
    }
    if (!msg_attr(&m, V5_NL80211_ATTR_WIPHY, &wiphy, sizeof(wiphy))) {
        return 0;
    }
    if (!msg_attr(&m, V5_NL80211_ATTR_IFNAME, ifname, strlen(ifname) + 1)) {
        return 0;
    }
    if (!msg_attr(&m, V5_NL80211_ATTR_IFTYPE, &iftype, sizeof(iftype))) {
        return 0;
    }
    if (mac != NULL && !msg_attr(&m, V5_NL80211_ATTR_MAC, mac, 6)) {
        return 0;
    }
    memcpy(buf, m.buf, m.len);
    return m.len;
}

size_t wifi_nl_build_del_interface(unsigned char *buf, size_t cap, uint16_t family_id,
                                   uint32_t seq, uint32_t ifindex)
{
    struct msg m;

    if (!msg_init(&m, cap, family_id, (uint16_t)(NLM_F_REQUEST | NLM_F_ACK), seq,
                  V5_NL80211_CMD_DEL_INTERFACE, 1)) {
        return 0;
    }
    if (!msg_attr(&m, V5_NL80211_ATTR_IFINDEX, &ifindex, sizeof(ifindex))) {
        return 0;
    }
    memcpy(buf, m.buf, m.len);
    return m.len;
}

size_t wifi_nl_build_get_interface(unsigned char *buf, size_t cap, uint16_t family_id,
                                   uint32_t seq, uint32_t ifindex)
{
    struct msg m;

    /* No NLM_F_ACK: the answer is the data, not an acknowledgement. */
    if (!msg_init(&m, cap, family_id, (uint16_t)NLM_F_REQUEST, seq,
                  V5_NL80211_CMD_GET_INTERFACE, 1)) {
        return 0;
    }
    if (!msg_attr(&m, V5_NL80211_ATTR_IFINDEX, &ifindex, sizeof(ifindex))) {
        return 0;
    }
    memcpy(buf, m.buf, m.len);
    return m.len;
}

/* ---- parsing ---------------------------------------------------------- */

int wifi_nl_parse_family_id(const unsigned char *buf, size_t len)
{
    int remaining = (int)len;
    struct nlmsghdr *nlh = (struct nlmsghdr *)(void *)buf;

    for (; NLMSG_OK(nlh, remaining); nlh = NLMSG_NEXT(nlh, remaining)) {
        struct genlmsghdr *gh;
        struct nlattr *nla;
        int alen;

        if (nlh->nlmsg_type != GENL_ID_CTRL) {
            continue;
        }
        gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
        if (gh->cmd != CTRL_CMD_NEWFAMILY) {
            continue;
        }
        alen = (int)nlh->nlmsg_len - (int)NLMSG_LENGTH(GENL_HDRLEN);
        nla = (struct nlattr *)((char *)gh + GENL_HDRLEN);
        for (; NLA_OK(nla, alen); nla = NLA_NEXT(nla, alen)) {
            if (nla->nla_type == CTRL_ATTR_FAMILY_ID) {
                return (int)*(const uint16_t *)NLA_DATA(nla);
            }
        }
    }
    return -1;
}

int wifi_nl_parse_interface(const unsigned char *buf, size_t len, uint32_t *ifindex,
                            uint32_t *iftype, char *ssid, size_t ssid_cap,
                            size_t *ssid_len)
{
    int remaining = (int)len;
    struct nlmsghdr *nlh = (struct nlmsghdr *)(void *)buf;

    for (; NLMSG_OK(nlh, remaining); nlh = NLMSG_NEXT(nlh, remaining)) {
        struct genlmsghdr *gh;
        struct nlattr *nla;
        int alen;

        if (nlh->nlmsg_type == NLMSG_ERROR) {
            /* A refusal names its errno; that is more useful than -EPROTO. */
            return wifi_nl_parse_ack(buf, len);
        }
        if (nlh->nlmsg_len < NLMSG_LENGTH(GENL_HDRLEN)) {
            continue;
        }
        gh = (struct genlmsghdr *)NLMSG_DATA(nlh);
        if (gh->cmd != V5_NL80211_CMD_NEW_INTERFACE) {
            continue;
        }
        alen = (int)nlh->nlmsg_len - (int)NLMSG_LENGTH(GENL_HDRLEN);
        nla = (struct nlattr *)((char *)gh + GENL_HDRLEN);
        for (; NLA_OK(nla, alen); nla = NLA_NEXT(nla, alen)) {
            if (nla->nla_type == V5_NL80211_ATTR_IFINDEX && ifindex != NULL &&
                nla->nla_len >= NLA_HDRLEN + (int)sizeof(uint32_t)) {
                *ifindex = *(const uint32_t *)NLA_DATA(nla);
            } else if (nla->nla_type == V5_NL80211_ATTR_IFTYPE && iftype != NULL &&
                       nla->nla_len >= NLA_HDRLEN + (int)sizeof(uint32_t)) {
                *iftype = *(const uint32_t *)NLA_DATA(nla);
            } else if (nla->nla_type == V5_NL80211_ATTR_SSID) {
                size_t n = (size_t)nla->nla_len - (size_t)NLA_HDRLEN;
                if (n > 32) {
                    n = 32; /* an SSID is at most 32 bytes by definition */
                }
                if (ssid != NULL && ssid_cap > 0) {
                    size_t take = n < ssid_cap - 1 ? n : ssid_cap - 1;
                    memcpy(ssid, NLA_DATA(nla), take);
                    ssid[take] = '\0';
                }
                if (ssid_len != NULL) {
                    *ssid_len = n;
                }
            }
        }
        return 0;
    }
    return -EPROTO;
}

int wifi_nl_parse_ack(const unsigned char *buf, size_t len)
{
    int remaining = (int)len;
    struct nlmsghdr *nlh = (struct nlmsghdr *)(void *)buf;
    int result = -EPROTO;

    for (; NLMSG_OK(nlh, remaining); nlh = NLMSG_NEXT(nlh, remaining)) {
        if (nlh->nlmsg_type != NLMSG_ERROR) {
            continue;
        }
        if (nlh->nlmsg_len < NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
            return -EPROTO;
        }
        {
            const struct nlmsgerr *e = (const struct nlmsgerr *)NLMSG_DATA(nlh);
            result = (e->error == 0) ? 0 : e->error;
        }
        break;
    }
    return result;
}

void wifi_nl_hex(const unsigned char *buf, size_t len, char *out, size_t outsz)
{
    size_t i, used = 0;

    if (out == NULL || outsz == 0) {
        return;
    }
    out[0] = '\0';
    for (i = 0; i < len; i++) {
        int n = snprintf(out + used, outsz - used, (i == 0) ? "%02x" : " %02x", buf[i]);
        if (n < 0 || (size_t)n >= outsz - used) {
            break;
        }
        used += (size_t)n;
    }
}

int wifi_nl_parse_phy(const char *text)
{
    const char *p = text;
    long value = 0;

    if (text == NULL || *text == '\0') {
        return -1;
    }
    if (strncmp(text, "phy", 3) == 0) {
        p = text + 3;
        if (*p == '\0') {
            return -1;
        }
    }
    for (; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return -1;
        }
        value = value * 10 + (*p - '0');
        if (value > 4096) {
            return -1;
        }
    }
    return (int)value;
}

/* Accepts the canonical 17-character form only: six hex pairs, colons. */
int wifi_nl_parse_mac(const char *text, uint8_t out[6])
{
    int i;

    if (text == NULL || strlen(text) != 17) {
        return -1;
    }
    for (i = 0; i < 6; i++) {
        int hi, lo;
        char a = text[i * 3];
        char b = text[i * 3 + 1];
        char sep = text[i * 3 + 2];

        if (i < 5 && sep != ':') {
            return -1;
        }
        if (a >= '0' && a <= '9') { hi = a - '0'; }
        else if (a >= 'a' && a <= 'f') { hi = a - 'a' + 10; }
        else if (a >= 'A' && a <= 'F') { hi = a - 'A' + 10; }
        else { return -1; }
        if (b >= '0' && b <= '9') { lo = b - '0'; }
        else if (b >= 'a' && b <= 'f') { lo = b - 'a' + 10; }
        else if (b >= 'A' && b <= 'F') { lo = b - 'A' + 10; }
        else { return -1; }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

/* ---- socket ----------------------------------------------------------- */

int wifi_nl_open(struct wifi_nl *nl, char *err, size_t errsz)
{
    struct sockaddr_nl local;
    struct timeval tv;

    if (nl == NULL) {
        return -EINVAL;
    }
    nl->fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
    if (nl->fd < 0) {
        return err_set(err, errsz, "socket(NETLINK_GENERIC)", errno);
    }
    memset(&local, 0, sizeof(local));
    local.nl_family = AF_NETLINK;
    local.nl_pid = 0;          /* let the kernel assign a unique port id */
    local.nl_groups = 0;
    if (bind(nl->fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
        int e = errno;
        close(nl->fd);
        nl->fd = -1;
        return err_set(err, errsz, "bind(netlink)", e);
    }
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    (void)setsockopt(nl->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    nl->seq = 1;
    return 0;
}

void wifi_nl_close(struct wifi_nl *nl)
{
    if (nl != NULL && nl->fd >= 0) {
        close(nl->fd);
        nl->fd = -1;
    }
}

/* Discard anything the kernel already queued (a previous request's trailing
 * NLMSG_DONE, a multicast notification). Without this, one command's reply is
 * read as the next command's answer - measured on the device 2026-11-16. */
static void drain(struct wifi_nl *nl)
{
    unsigned char scratch[4096];

    for (;;) {
        ssize_t got = recv(nl->fd, scratch, sizeof(scratch), MSG_DONTWAIT);
        if (got <= 0) {
            return;
        }
    }
}

int wifi_nl_talk(struct wifi_nl *nl, const unsigned char *req, size_t len,
                 unsigned char *reply, size_t reply_cap, size_t *reply_len,
                 char *err, size_t errsz)
{
    struct sockaddr_nl dest;
    unsigned char buf[4096];
    ssize_t got;

    if (reply_len != NULL) {
        *reply_len = 0;
    }
    drain(nl);
    memset(&dest, 0, sizeof(dest));
    dest.nl_family = AF_NETLINK;
    if (sendto(nl->fd, req, len, 0, (struct sockaddr *)&dest, sizeof(dest)) < 0) {
        return err_set(err, errsz, "sendto(netlink)", errno);
    }
    got = recv(nl->fd, buf, sizeof(buf), 0);
    if (got < 0) {
        return err_set(err, errsz, "recv(netlink)", errno);
    }
    {
        int remaining = (int)got;
        struct nlmsghdr *nlh = (struct nlmsghdr *)(void *)buf;

        for (; NLMSG_OK(nlh, remaining); nlh = NLMSG_NEXT(nlh, remaining)) {
            if (nlh->nlmsg_type == NLMSG_ERROR) {
                int rc = wifi_nl_parse_ack((const unsigned char *)nlh, (size_t)remaining);
                if (rc < 0) {
                    return err_set(err, errsz, "kernel refused", -rc);
                }
                return 0;
            }
            if (reply != NULL && reply_cap > 0) {
                size_t n = nlh->nlmsg_len;
                if (n > reply_cap) {
                    /* Never hand a truncated message to a parser: its attribute
                     * walk would read past the copied bytes. */
                    if (err != NULL && errsz > 0) {
                        snprintf(err, errsz, "netlink: reply %zu bytes exceeds the %zu-byte buffer",
                                 n, reply_cap);
                    }
                    return -EMSGSIZE;
                }
                memcpy(reply, nlh, n);
                if (reply_len != NULL) {
                    *reply_len = n;
                }
            }
            return 0;
        }
    }
    if (err != NULL && errsz > 0) {
        snprintf(err, errsz, "netlink: no usable reply (%zd bytes)", got);
    }
    return -EPROTO;
}

int wifi_nl_family_id(struct wifi_nl *nl, const char *name, uint16_t *out,
                      char *err, size_t errsz)
{
    unsigned char req[WIFI_NL_BUFSZ];
    unsigned char reply[WIFI_NL_REPLY_MAX];
    size_t req_len, reply_len = 0;
    uint32_t seq = nl->seq++;
    int id, rc;

    req_len = wifi_nl_build_get_family(req, sizeof(req), seq, name);
    if (req_len == 0) {
        return err_set(err, errsz, "encode get_family", EMSGSIZE);
    }
    rc = wifi_nl_talk(nl, req, req_len, reply, sizeof(reply), &reply_len, err, errsz);
    if (rc < 0) {
        return rc;
    }
    id = wifi_nl_parse_family_id(reply, reply_len);
    if (id < 0) {
        if (err != NULL && errsz > 0) {
            /* The head of the reply is the only useful diagnosis when the parse
             * fails, and this only prints on failure. */
            char head[64];
            wifi_nl_hex(reply, reply_len < 16 ? reply_len : 16, head, sizeof(head));
            snprintf(err, errsz, "family %s: no family id in the reply (%zu bytes: %s)",
                     name, reply_len, head);
        }
        return -ENOENT;
    }
    *out = (uint16_t)id;
    return 0;
}
