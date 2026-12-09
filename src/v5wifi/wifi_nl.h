/* wifi_nl - nl80211 over generic netlink for V5 (no libnl, no libmnl).
 *
 * This module exists for exactly what the vendor 'iw' was used for on this
 * board: create an AP netdev on a phy with a chosen address, and delete a
 * netdev. It speaks NETLINK_GENERIC directly so the result is a static musl
 * binary with no dependency to carry.
 *
 * The encoders are pure functions so a host test can check the wire format
 * without a kernel: see tests/unit/c/test_v5wifid.c.
 *
 * Original code, MIT.
 */
#ifndef V5_WIFI_NL_H
#define V5_WIFI_NL_H

#include <stddef.h>
#include <stdint.h>

/* Requests are tiny (a name, an index, a MAC). Replies are not: the kernel's
 * CTRL_CMD_GETFAMILY answer for nl80211 carries the family's whole op list and
 * measured 2,556 bytes on the device (2026-11-16), so the reply buffer is the
 * big one. */
#define WIFI_NL_BUFSZ 1024
#define WIFI_NL_REPLY_MAX 8192
#define WIFI_NL_ERRLEN 256

/* nl80211 interface types we can ask for (linux/nl80211.h: enum nl80211_iftype). */
#define WIFI_IFTYPE_AP 3

/* A NETLINK_GENERIC socket plus the sequence counter it stamps on requests. */
struct wifi_nl {
    int fd;
    uint32_t seq;
};

int wifi_nl_open(struct wifi_nl *nl, char *err, size_t errsz);
void wifi_nl_close(struct wifi_nl *nl);

/* Encode one request. Each returns the message length, or 0 when |cap| is too
 * small (every message here is below 128 bytes, so 0 means a caller bug). */
size_t wifi_nl_build_get_family(unsigned char *buf, size_t cap, uint32_t seq,
                                const char *family_name);
size_t wifi_nl_build_new_interface(unsigned char *buf, size_t cap, uint16_t family_id,
                                   uint32_t seq, uint32_t wiphy, const char *ifname,
                                   uint32_t iftype, const uint8_t *mac);
size_t wifi_nl_build_del_interface(unsigned char *buf, size_t cap, uint16_t family_id,
                                   uint32_t seq, uint32_t ifindex);
size_t wifi_nl_build_get_interface(unsigned char *buf, size_t cap, uint16_t family_id,
                                   uint32_t seq, uint32_t ifindex);

/* Parse the family id out of a CTRL_CMD_GETFAMILY reply. -1 when absent. */
int wifi_nl_parse_family_id(const unsigned char *buf, size_t len);

/* Parse an ack. 0 when the kernel accepted, -errno when it refused,
 * -EPROTO when the buffer holds no NLMSG_ERROR at all. */
int wifi_nl_parse_ack(const unsigned char *buf, size_t len);

/* Parse one GET_INTERFACE reply (the kernel answers with NEW_INTERFACE): the
 * interface index, its type and the SSID it is beaconing. 0 when an interface
 * message was found (an absent SSID is `*ssid_len == 0`, which is what an AP
 * that has not been configured yet reports), -errno when the kernel refused,
 * -EPROTO when the buffer holds neither. */
int wifi_nl_parse_interface(const unsigned char *buf, size_t len, uint32_t *ifindex,
                            uint32_t *iftype, char *ssid, size_t ssid_cap,
                            size_t *ssid_len);

/* Send |req|, read the reply. Returns 0 or -errno; |err| carries the text. */
int wifi_nl_talk(struct wifi_nl *nl, const unsigned char *req, size_t len,
                 unsigned char *reply, size_t reply_cap, size_t *reply_len,
                 char *err, size_t errsz);

/* Resolve a generic-netlink family name to its id. 0 or -errno. */
int wifi_nl_family_id(struct wifi_nl *nl, const char *name, uint16_t *out,
                      char *err, size_t errsz);

/* "phy0" -> 0, "7" -> 7, anything else -> -1. */
int wifi_nl_parse_phy(const char *text);

/* Six colon-separated hex pairs (17 characters) -> 6 bytes.
 * 0 on success, -1 on a malformed string. */
int wifi_nl_parse_mac(const char *text, uint8_t out[6]);

/* Lowercase hex with single spaces; always NUL-terminated. */
void wifi_nl_hex(const unsigned char *buf, size_t len, char *out, size_t outsz);

#endif
