/* v5probe's pure pieces - build a DNS query, judge a DNS answer, judge an
 * SSH banner.
 *
 * The row these feed is a claim about a listener, not about traffic: "the
 * resolver answers" and "the SSH port speaks ssh". Both were missing on
 * 2026-11-23, when dnsmasq stopped answering at 02:37:38 and no row said so
 * (docs/investigations/wedge-2026-11-23.md, open item 3). The sockets live in
 * v5probe.c; everything that can be judged without a network is here, so the
 * host test can judge it.
 *
 * Original code, MIT.
 */
#ifndef V5_PROBE_CORE_H
#define V5_PROBE_CORE_H

#include <stddef.h>

/* The two facts the daemon publishes, every cycle (so the health plane's
 * staleness bound is a real liveness bound). Values are "1" or "0". */
#define V5_PROBE_DNS_FACT "svc.dns_answers"
#define V5_PROBE_SSH_FACT "svc.ssh_banner"

#define V5_PROBE_DNS_MAX 512
#define V5_PROBE_SSH_MAX 255

/* The access and gadget facts (2026-11-25). Same rule as above: published
 * every cycle, so staleness is a real liveness bound.
 *
 *   svc.wifi_ap    every BSS hostapd serves answers its control socket with
 *                  state=ENABLED. A process row cannot see a hostapd that is
 *                  alive and not beaconing, and on 2026-11-25 the box ran the
 *                  dual-BSS fallback while /data said WIFI_MLO=1 - the MLD
 *                  attempt had failed at boot and nothing reported it.
 *   wifi.clients   associated stations, summed over the BSSes (data, not a
 *                  claim: zero is normal on a quiet night).
 *   wifi.mlo       1 when the AP interface is the MLD (ap-mld0), 0 in the
 *                  dual-BSS mode - the mode is a fact, not a verdict.
 *   usb.gadget     1 when a gadget is bound to a UDC and every function it
 *                  declares has its netdev (the gadget is ready to serve).
 *   usb.link       1 when that UDC reports "configured" (a host enumerated
 *                  it). Data: no cable is the normal state of this box.
 */
#define V5_PROBE_AP_FACT "svc.wifi_ap"
#define V5_PROBE_AP_CLIENTS_FACT "wifi.clients"
#define V5_PROBE_MLO_FACT "wifi.mlo"
#define V5_PROBE_USB_GADGET_FACT "usb.gadget"
#define V5_PROBE_USB_LINK_FACT "usb.link"

/* Judge one hostapd control-interface STATUS reply (the text after the
 * command newline; hostapd ends it with an empty line). 0 when the BSS says
 * state=ENABLED, -1 with a one-word reason otherwise. |num_sta| receives
 * num_sta[0] when present, else 0. */
int v5_probe_hostapd_status(const char *buf, size_t len, int *num_sta,
                            const char **why);

/* The row's claim: at least one BSS exists and every one of them answered.
 * |enabled| counts the BSSes judged ENABLED; |sockets| how many were found. */
int v5_probe_ap_ok(int sockets, int enabled, const char **why);

/* The gadget's claim: something is bound, and every declared function has a
 * netdev. A gadget with no function is a configuration bug, not a resting
 * state, so |declared| must be > 0. */
int v5_probe_gadget_ok(int gadgets, int bound, int declared, int wired,
                       const char **why);

/* Build a recursion-desired A/IN query for |name| with |id|. Returns the
 * datagram length, or 0 when the name cannot be encoded (empty, a label over
 * 63 bytes, the name over 253, an empty label, or a character outside
 * [A-Za-z0-9_-]). One trailing dot is allowed and dropped. */
size_t v5_probe_dns_query(unsigned char *buf, size_t cap, const char *name,
                          unsigned short id);

/* Judge a datagram read from the resolver. 0 when it is a response to the
 * query above - QR=1, the same ID, opcode QUERY, a question echoed - and -1
 * with a one-word reason otherwise. Any rcode counts: NXDOMAIN is an answer,
 * and "answers" is the row's claim. */
int v5_probe_dns_answer(const unsigned char *buf, size_t len, unsigned short id,
                        const char **why);

/* 0 when one of the first lines starts with the SSH identification string
 * "SSH-2.0-"; -1 with a reason otherwise. RFC 4253 allows a server to send
 * other lines before its identification, so the scan is line by line; a
 * buffer without a newline is judged as it stands (partial is not a banner). */
int v5_probe_ssh_banner(const char *buf, size_t len, const char **why);

#endif
