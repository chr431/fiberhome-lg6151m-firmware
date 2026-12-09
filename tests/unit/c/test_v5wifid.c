/* Host test for wifi_nl: the nl80211 wire format, with no kernel involved.
 *
 * The point of this file is the "static contract" part of a substitution: the
 * bytes v5wifid puts on the netlink socket are checked here, byte for byte,
 * against the nl80211 uapi layout, so a device boot is testing the driver and
 * the kernel rather than the encoder.
 */
#include "wifi_nl.h"

#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;

#define CHECK(cond, ...) do {                       \
        checks++;                                   \
        if (!(cond)) {                              \
            failures++;                             \
            printf("FAIL line %d: ", __LINE__);     \
            printf(__VA_ARGS__);                    \
            printf("\n");                           \
        }                                           \
    } while (0)

/* ---- helpers to read a message back ---------------------------------- */

static const struct nlmsghdr *as_nlh(const unsigned char *buf)
{
    return (const struct nlmsghdr *)(const void *)buf;
}

static const struct genlmsghdr *as_genl(const unsigned char *buf)
{
    return (const struct genlmsghdr *)(const void *)(buf + NLMSG_HDRLEN);
}

static const struct nlattr *first_attr(const unsigned char *buf)
{
    return (const struct nlattr *)(const void *)(buf + NLMSG_HDRLEN + GENL_HDRLEN);
}

static const struct nlattr *next_attr(const struct nlattr *a)
{
    return (const struct nlattr *)(const void *)((const char *)(const void *)a +
                                                 NLA_ALIGN(a->nla_len));
}

static unsigned u32_at(const struct nlattr *a)
{
    unsigned v;
    memcpy(&v, (const char *)(const void *)a + NLA_HDRLEN, sizeof(v));
    return v;
}

/* ---- synthetic replies ----------------------------------------------- */

static size_t build_family_reply(unsigned char *buf, size_t cap, uint16_t family)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *)(void *)buf;
    struct genlmsghdr *gh;
    struct nlattr *a;
    size_t len = NLMSG_HDRLEN + GENL_HDRLEN + NLA_HDRLEN + sizeof(family);

    if (cap < len) {
        return 0;
    }
    memset(buf, 0, len);
    nlh->nlmsg_len = (uint32_t)len;
    nlh->nlmsg_type = GENL_ID_CTRL;
    nlh->nlmsg_seq = 1;
    gh = (struct genlmsghdr *)(void *)NLMSG_DATA(nlh);
    gh->cmd = CTRL_CMD_NEWFAMILY;
    gh->version = 1;
    a = (struct nlattr *)(void *)((char *)gh + GENL_HDRLEN);
    a->nla_type = CTRL_ATTR_FAMILY_ID;
    a->nla_len = (uint16_t)(NLA_HDRLEN + sizeof(family));
    memcpy((char *)(void *)a + NLA_HDRLEN, &family, sizeof(family));
    return len;
}

static size_t build_ack(unsigned char *buf, size_t cap, int error)
{
    struct nlmsghdr *nlh = (struct nlmsghdr *)(void *)buf;
    struct nlmsgerr *err;
    size_t len = NLMSG_LENGTH(sizeof(struct nlmsgerr));

    if (cap < len) {
        return 0;
    }
    memset(buf, 0, len);
    nlh->nlmsg_len = (uint32_t)len;
    nlh->nlmsg_type = NLMSG_ERROR;
    nlh->nlmsg_seq = 2;
    err = (struct nlmsgerr *)(void *)NLMSG_DATA(nlh);
    err->error = error;
    return len;
}

/* ---- tests ------------------------------------------------------------ */

static void test_get_family(void)
{
    unsigned char buf[WIFI_NL_BUFSZ];
    const struct nlmsghdr *nlh;
    const struct genlmsghdr *gh;
    const struct nlattr *a;
    size_t len = wifi_nl_build_get_family(buf, sizeof(buf), 42, "nl80211");

    CHECK(len > 0, "get_family encoded nothing");
    if (len == 0) {
        return;
    }
    nlh = as_nlh(buf);
    gh = as_genl(buf);
    CHECK(nlh->nlmsg_type == GENL_ID_CTRL, "type %u", nlh->nlmsg_type);
    CHECK(nlh->nlmsg_flags == NLM_F_REQUEST, "flags 0x%x", nlh->nlmsg_flags);
    CHECK(nlh->nlmsg_seq == 42, "seq %u", nlh->nlmsg_seq);
    CHECK(nlh->nlmsg_len == len, "len %u vs %zu", nlh->nlmsg_len, len);
    CHECK(gh->cmd == CTRL_CMD_GETFAMILY, "cmd %u", gh->cmd);
    CHECK(gh->version == 1, "version %u", gh->version);
    a = first_attr(buf);
    CHECK(a->nla_type == CTRL_ATTR_FAMILY_NAME, "attr type %u", a->nla_type);
    CHECK(strcmp((const char *)(const void *)a + NLA_HDRLEN, "nl80211") == 0,
          "family name %s", (const char *)(const void *)a + NLA_HDRLEN);
}

static void test_new_interface_a(void)
{
    unsigned char buf[WIFI_NL_BUFSZ];
    static const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const struct nlmsghdr *nlh;
    const struct genlmsghdr *gh;
    const struct nlattr *a;
    size_t len = wifi_nl_build_new_interface(buf, sizeof(buf), 0x13, 7, 0,
                                             "ap-mld0", WIFI_IFTYPE_AP, mac);

    CHECK(len > 0, "new_interface encoded nothing");
    if (len == 0) {
        return;
    }
    nlh = as_nlh(buf);
    gh = as_genl(buf);
    CHECK(nlh->nlmsg_type == 0x13, "family %u", nlh->nlmsg_type);
    CHECK(nlh->nlmsg_flags == (NLM_F_REQUEST | NLM_F_ACK), "flags 0x%x", nlh->nlmsg_flags);
    CHECK(nlh->nlmsg_seq == 7, "seq %u", nlh->nlmsg_seq);
    CHECK(gh->cmd == 7, "cmd %u (NL80211_CMD_NEW_INTERFACE is 7)", gh->cmd);
    CHECK(gh->version == 1, "version %u", gh->version);

    a = first_attr(buf);
    CHECK(a->nla_type == 1, "attr0 type %u (WIPHY)", a->nla_type);
    CHECK(u32_at(a) == 0, "wiphy %u", u32_at(a));
    a = next_attr(a);
    CHECK(a->nla_type == 4, "attr1 type %u (IFNAME)", a->nla_type);
    CHECK(strcmp((const char *)(const void *)a + NLA_HDRLEN, "ap-mld0") == 0,
          "ifname %s", (const char *)(const void *)a + NLA_HDRLEN);
    a = next_attr(a);
    CHECK(a->nla_type == 5, "attr2 type %u (IFTYPE)", a->nla_type);
    CHECK(u32_at(a) == WIFI_IFTYPE_AP, "iftype %u", u32_at(a));
    a = next_attr(a);
    CHECK(a->nla_type == 6, "attr3 type %u (MAC)", a->nla_type);
    CHECK(memcmp((const char *)(const void *)a + NLA_HDRLEN, mac, 6) == 0, "mac bytes");

    /* 16 hdr + 4 genl + WIPHY(4+4) + IFNAME(4+8) + IFTYPE(4+4) + MAC(4+6 aligned 12)
     * = 60. A byte moved anywhere in that layout is a broken request. */
    CHECK(len == 60, "message length %zu, expected 60", len);
}

static void test_new_interface_no_mac(void)
{
    unsigned char buf[WIFI_NL_BUFSZ];
    size_t len = wifi_nl_build_new_interface(buf, sizeof(buf), 0x13, 8, 0,
                                             "wlan1", WIFI_IFTYPE_AP, NULL);
    const struct nlattr *a;

    /* 16 + 4 + WIPHY(8) + IFNAME "wlan1"(4+6 -> 12) + IFTYPE(8) = 48, and no
     * MAC attribute at all when no address was asked for. */
    CHECK(len == 48, "length %zu without addr, expected 48", len);
    a = first_attr(buf);
    CHECK(a->nla_type == 1, "attr0 type %u", a->nla_type);
    a = next_attr(a);
    a = next_attr(a);
    CHECK(a->nla_type == 5, "attr2 type %u (IFTYPE must be last)", a->nla_type);
    CHECK((size_t)((const char *)(const void *)a - (const char *)(const void *)buf) +
          NLA_ALIGN(a->nla_len) == len, "the message must end after IFTYPE");
}

static void test_del_interface(void)
{
    unsigned char buf[WIFI_NL_BUFSZ];
    const struct nlmsghdr *nlh;
    const struct genlmsghdr *gh;
    const struct nlattr *a;
    size_t len = wifi_nl_build_del_interface(buf, sizeof(buf), 0x13, 9, 34);

    CHECK(len == 28, "length %zu, expected 28", len);
    nlh = as_nlh(buf);
    gh = as_genl(buf);
    /* 8, not 9: the enum is GET_INTERFACE 5, SET 6, NEW 7, DEL 8, GET_KEY 9.
     * The first version of this test asserted 9 and passed, and the tool then
     * asked the kernel for a key dump - only the device caught it. */
    CHECK(gh->cmd == 8, "cmd %u (NL80211_CMD_DEL_INTERFACE is 8)", gh->cmd);
    CHECK(nlh->nlmsg_seq == 9, "seq %u", nlh->nlmsg_seq);
    a = first_attr(buf);
    CHECK(a->nla_type == 3, "attr type %u (IFINDEX)", a->nla_type);
    CHECK(u32_at(a) == 34, "ifindex %u", u32_at(a));
}

static void test_small_buffer(void)
{
    unsigned char tiny[8];
    unsigned char buf[WIFI_NL_BUFSZ];

    CHECK(wifi_nl_build_get_family(tiny, sizeof(tiny), 1, "nl80211") == 0,
          "a too-small buffer must return 0, not truncate");
    CHECK(wifi_nl_build_del_interface(tiny, sizeof(tiny), 1, 1, 1) == 0,
          "a too-small buffer must return 0");
    /* the real buffers always fit */
    CHECK(wifi_nl_build_get_family(buf, sizeof(buf), 1, "nl80211") > 0, "get_family");
}

static void test_parse_family_id(void)
{
    unsigned char reply[128];
    size_t len = build_family_reply(reply, sizeof(reply), 0x13);
    int id = wifi_nl_parse_family_id(reply, len);

    CHECK(id == 0x13, "family id %d, expected 19", id);
    CHECK(wifi_nl_parse_family_id(reply, 8) == -1, "a truncated reply must not parse");
    memset(reply, 0, sizeof(reply));
    CHECK(wifi_nl_parse_family_id(reply, sizeof(reply)) == -1, "all-zero reply must not parse");
}

static void test_parse_ack(void)
{
    unsigned char ack[64];
    size_t len = build_ack(ack, sizeof(ack), 0);

    CHECK(wifi_nl_parse_ack(ack, len) == 0, "a zero ack is success");
    len = build_ack(ack, sizeof(ack), -16);
    CHECK(wifi_nl_parse_ack(ack, len) == -16, "a refusal keeps its errno");
    memset(ack, 0, sizeof(ack));
    CHECK(wifi_nl_parse_ack(ack, 4) == -EPROTO, "an empty buffer is not an ack");
}

static void test_parse_phy(void)
{
    CHECK(wifi_nl_parse_phy("phy0") == 0, "phy0");
    CHECK(wifi_nl_parse_phy("phy5") == 5, "phy5");
    CHECK(wifi_nl_parse_phy("7") == 7, "bare index");
    CHECK(wifi_nl_parse_phy("phy") == -1, "phy alone");
    CHECK(wifi_nl_parse_phy("") == -1, "empty");
    CHECK(wifi_nl_parse_phy("wlan0") == -1, "wlan0 is not a phy");
    CHECK(wifi_nl_parse_phy("phy0x") == -1, "trailing junk");
    CHECK(wifi_nl_parse_phy("-1") == -1, "negative");
}

static void test_parse_mac(void)
{
    static const uint8_t want[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    uint8_t mac[6];
    char text[24];

    /* No MAC literal in this repository (leak_check gates them, tracked or
     * not), so the vectors are composed at runtime from a locally
     * administered byte array. */
    snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x",
             want[0], want[1], want[2], want[3], want[4], want[5]);
    CHECK(wifi_nl_parse_mac(text, mac) == 0, "lowercase mac");
    CHECK(memcmp(mac, want, 6) == 0, "lowercase mac bytes");

    snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X",
             want[0], want[1], want[2], want[3], want[4], want[5]);
    CHECK(wifi_nl_parse_mac(text, mac) == 0, "uppercase mac");
    CHECK(memcmp(mac, want, 6) == 0, "uppercase mac bytes");

    snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x",
             want[0], want[1], want[2], want[3], want[4]);
    CHECK(wifi_nl_parse_mac(text, mac) == -1, "five groups is not a MAC");

    snprintf(text, sizeof(text), "%02x-%02x-%02x-%02x-%02x-%02x",
             want[0], want[1], want[2], want[3], want[4], want[5]);
    CHECK(wifi_nl_parse_mac(text, mac) == -1, "dashes are refused");

    snprintf(text, sizeof(text), "zz:%02x:%02x:%02x:%02x:%02x",
             want[1], want[2], want[3], want[4], want[5]);
    CHECK(wifi_nl_parse_mac(text, mac) == -1, "non-hex is refused");
}

static void test_hex(void)
{
    static const unsigned char bytes[3] = { 0x0f, 0xa0, 0x01 };
    char out[16];

    wifi_nl_hex(bytes, 3, out, sizeof(out));
    CHECK(strcmp(out, "0f a0 01") == 0, "hex %s", out);
    wifi_nl_hex(bytes, 3, out, 4);          /* truncates, stays terminated */
    CHECK(strlen(out) <= 3, "truncated hex %s", out);
}

int main(void)
{
    test_get_family();
    test_new_interface_a();
    test_new_interface_no_mac();
    test_del_interface();
    test_small_buffer();
    test_parse_family_id();
    test_parse_ack();
    test_parse_phy();
    test_parse_mac();
    test_hex();

    printf("test_v5wifid: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
