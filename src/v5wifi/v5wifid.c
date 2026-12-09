/* v5wifid - the nl80211 subset the boot chain needs, without the vendor iw.
 *
 * S35lan creates the AP netdevs from the boot chain:
 *
 *     iw phy phy0 interface add ap-mld0 type __ap addr <base>
 *     iw phy phy0 interface add <ap>    type __ap
 *     iw dev <name> del
 *
 * This binary does exactly those three things over NETLINK_GENERIC, so the
 * image no longer has to carry a vendor userspace binary (and its GPL source
 * obligation, and its libnl-tiny) to bring WiFi up. The argument shapes are
 * deliberately identical to iw's, so the call sites in S35lan are a variable
 * swap and a reviewer can compare them line by line.
 *
 * Exit: 0 success, 1 usage, 2 transport error, 3 the kernel refused.
 *
 * Original code, MIT.
 */
#define _GNU_SOURCE
#include "wifi_nl.h"

#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>

#define V5WIFID_VERSION "1.0.0"

static const char *prog = "v5wifid";
static int dry_run = 0;
static int quiet = 0;
static int verbose = 0;

static void usage(FILE *out)
{
    fprintf(out,
        "usage:\n"
        "  %s phy <phy> interface add <ifname> [type ap|__ap] [addr <MAC>]\n"
        "  %s dev <ifname> del\n"
        "  %s dev <ifname> ssid\n"
        "  %s --version\n"
        "\n"
        "options:\n"
        "  -n, --dry-run   encode the request and print it as hex, send nothing\n"
        "  -q, --quiet     print nothing on success\n"
        "  -v, --verbose   print the resolved family and request size\n"
        "\n"
        "'dev <ifname> ssid' prints the SSID the interface is beaconing, which\n"
        "is the only proof a WiFi control reached the kernel.\n"
        "\n"
        "This is the subset of iw the boot chain uses. <phy> is 'phy0' or '0'.\n",
        prog, prog, prog, prog);
}

static int parse_type(const char *text, uint32_t *out, char *err, size_t errsz)
{
    /* iw spells the AP type "ap"; the V5 boot path uses iw's "__ap" form, which
     * is the same NL80211_IFTYPE_AP with iw's modifier prefix. */
    if (strcmp(text, "ap") == 0 || strcmp(text, "__ap") == 0) {
        *out = WIFI_IFTYPE_AP;
        return 0;
    }
    snprintf(err, errsz, "interface type %s: only ap/__ap is implemented", text);
    return -1;
}

static int do_add(const char *phy_text, const char *ifname, const char *type_text,
                  const char *mac_text)
{
    unsigned char req[WIFI_NL_BUFSZ];
    char err[WIFI_NL_ERRLEN] = "";
    char hex[WIFI_NL_BUFSZ * 3];
    uint8_t mac[6];
    uint32_t iftype = WIFI_IFTYPE_AP;
    int phy = wifi_nl_parse_phy(phy_text);
    size_t len;
    int rc;
    struct wifi_nl nl = { .fd = -1, .seq = 1 };

    if (phy < 0) {
        fprintf(stderr, "%s: phy %s: not a wiphy name or index\n", prog, phy_text);
        return 1;
    }
    if (type_text != NULL && parse_type(type_text, &iftype, err, sizeof(err)) < 0) {
        fprintf(stderr, "%s: %s\n", prog, err);
        return 1;
    }
    if (mac_text != NULL && wifi_nl_parse_mac(mac_text, mac) < 0) {
        fprintf(stderr, "%s: addr %s: not a MAC address\n", prog, mac_text);
        return 1;
    }
    if (dry_run) {
        /* Family 0 stands in for nl80211: the point of the dump is the command
         * and attribute layout, not the number the kernel hands out. */
        len = wifi_nl_build_new_interface(req, sizeof(req), 0, 1, (uint32_t)phy,
                                          ifname, iftype, mac_text ? mac : NULL);
        if (len == 0) {
            fprintf(stderr, "%s: encode: message too large\n", prog);
            return 2;
        }
        wifi_nl_hex(req, len, hex, sizeof(hex));
        printf("nl80211 NEW_INTERFACE wiphy=%d ifname=%s iftype=%u%s\n%s\n",
               phy, ifname, iftype, mac_text ? " mac=<set>" : "", hex);
        return 0;
    }
    rc = wifi_nl_open(&nl, err, sizeof(err));
    if (rc < 0) {
        fprintf(stderr, "%s: %s\n", prog, err);
        return 2;
    }
    {
        uint16_t family = 0;

        rc = wifi_nl_family_id(&nl, "nl80211", &family, err, sizeof(err));
        if (rc < 0) {
            fprintf(stderr, "%s: %s\n", prog, err);
            wifi_nl_close(&nl);
            return 2;
        }
        len = wifi_nl_build_new_interface(req, sizeof(req), family, nl.seq++,
                                          (uint32_t)phy, ifname, iftype,
                                          mac_text ? mac : NULL);
        if (len == 0) {
            fprintf(stderr, "%s: encode: message too large\n", prog);
            wifi_nl_close(&nl);
            return 2;
        }
        if (verbose) {
            fprintf(stderr, "%s: nl80211 family %u, request %zu bytes\n", prog, family, len);
        }
        rc = wifi_nl_talk(&nl, req, len, NULL, 0, NULL, err, sizeof(err));
    }
    wifi_nl_close(&nl);
    if (rc < 0) {
        fprintf(stderr, "%s: add %s: %s\n", prog, ifname, err);
        return 3;
    }
    if (!quiet) {
        printf("%s: added %s (wiphy %d, type AP)\n", prog, ifname, phy);
    }
    return 0;
}

static int do_del(const char *ifname)
{
    unsigned char req[WIFI_NL_BUFSZ];
    char err[WIFI_NL_ERRLEN] = "";
    char hex[WIFI_NL_BUFSZ * 3];
    unsigned int ifindex = if_nametoindex(ifname);
    size_t len;
    int rc;
    struct wifi_nl nl = { .fd = -1, .seq = 1 };

    if (ifindex == 0) {
        fprintf(stderr, "%s: del %s: %s\n", prog, ifname, strerror(ENODEV));
        return 3;
    }
    if (dry_run) {
        len = wifi_nl_build_del_interface(req, sizeof(req), 0, 1, ifindex);
        if (len == 0) {
            fprintf(stderr, "%s: encode: message too large\n", prog);
            return 2;
        }
        wifi_nl_hex(req, len, hex, sizeof(hex));
        printf("nl80211 DEL_INTERFACE ifindex=%u\n%s\n", ifindex, hex);
        return 0;
    }
    rc = wifi_nl_open(&nl, err, sizeof(err));
    if (rc < 0) {
        fprintf(stderr, "%s: %s\n", prog, err);
        return 2;
    }
    {
        uint16_t family = 0;

        rc = wifi_nl_family_id(&nl, "nl80211", &family, err, sizeof(err));
        if (rc < 0) {
            fprintf(stderr, "%s: %s\n", prog, err);
            wifi_nl_close(&nl);
            return 2;
        }
        len = wifi_nl_build_del_interface(req, sizeof(req), family, nl.seq++, ifindex);
        if (len == 0) {
            fprintf(stderr, "%s: encode: message too large\n", prog);
            wifi_nl_close(&nl);
            return 2;
        }
        if (verbose) {
            fprintf(stderr, "%s: nl80211 family %u, request %zu bytes\n", prog, family, len);
        }
        rc = wifi_nl_talk(&nl, req, len, NULL, 0, NULL, err, sizeof(err));
    }
    wifi_nl_close(&nl);
    if (rc < 0) {
        fprintf(stderr, "%s: del %s: %s\n", prog, ifname, err);
        return 3;
    }
    if (!quiet) {
        printf("%s: deleted %s\n", prog, ifname);
    }
    return 0;
}

/* dev <ifname> ssid - what the kernel says this AP is beaconing.
 *
 * The runtime hostapd config the box wrote is an intention; this is the answer
 * the kernel would give a station. A GUI control's verification is this read,
 * not the file it wrote (ADR-0030). */
static int do_ssid(const char *ifname)
{
    unsigned char req[WIFI_NL_BUFSZ];
    unsigned char reply[WIFI_NL_REPLY_MAX];
    char err[WIFI_NL_ERRLEN] = "";
    char hex[WIFI_NL_BUFSZ * 3];
    char ssid[64];
    size_t ssid_len = 0, reply_len = 0, len;
    unsigned int ifindex = if_nametoindex(ifname);
    struct wifi_nl nl = { .fd = -1, .seq = 1 };
    int rc;

    if (ifindex == 0) {
        fprintf(stderr, "%s: dev %s: %s\n", prog, ifname, strerror(ENODEV));
        return 3;
    }
    if (dry_run) {
        len = wifi_nl_build_get_interface(req, sizeof(req), 0, 1, ifindex);
        if (len == 0) {
            fprintf(stderr, "%s: encode: message too large\n", prog);
            return 2;
        }
        wifi_nl_hex(req, len, hex, sizeof(hex));
        printf("nl80211 GET_INTERFACE ifindex=%u\n%s\n", ifindex, hex);
        return 0;
    }
    rc = wifi_nl_open(&nl, err, sizeof(err));
    if (rc < 0) {
        fprintf(stderr, "%s: %s\n", prog, err);
        return 2;
    }
    {
        uint16_t family = 0;

        rc = wifi_nl_family_id(&nl, "nl80211", &family, err, sizeof(err));
        if (rc < 0) {
            fprintf(stderr, "%s: %s\n", prog, err);
            wifi_nl_close(&nl);
            return 2;
        }
        len = wifi_nl_build_get_interface(req, sizeof(req), family, nl.seq++, ifindex);
        if (len == 0) {
            fprintf(stderr, "%s: encode: message too large\n", prog);
            wifi_nl_close(&nl);
            return 2;
        }
        if (verbose) {
            fprintf(stderr, "%s: nl80211 family %u, request %zu bytes\n", prog, family, len);
        }
        rc = wifi_nl_talk(&nl, req, len, reply, sizeof(reply), &reply_len, err, sizeof(err));
    }
    wifi_nl_close(&nl);
    if (rc < 0) {
        fprintf(stderr, "%s: dev %s: %s\n", prog, ifname, err);
        return 3;
    }
    rc = wifi_nl_parse_interface(reply, reply_len, NULL, NULL, ssid, sizeof(ssid), &ssid_len);
    if (rc < 0) {
        fprintf(stderr, "%s: dev %s: %s\n", prog, ifname, strerror(rc < 0 ? -rc : EIO));
        return 3;
    }
    if (ssid_len == 0) {
        fprintf(stderr, "%s: dev %s: no SSID (not an AP, or not configured)\n", prog, ifname);
        return 3;
    }
    /* Bytes, not a C string: an SSID may contain anything but NUL. */
    fwrite(ssid, 1, ssid_len, stdout);
    fputc('\n', stdout);
    return 0;
}

int main(int argc, char **argv)
{
    int i = 1;
    const char *word;

    while (i < argc) {
        if (strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "--dry-run") == 0) {
            dry_run = 1;
            i++;
        } else if (strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--quiet") == 0) {
            quiet = 1;
            i++;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            verbose = 1;
            i++;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("%s %s\n", prog, V5WIFID_VERSION);
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(stdout);
            return 0;
        } else {
            break;
        }
    }
    if (i >= argc) {
        usage(stderr);
        return 1;
    }
    word = argv[i];

    if (strcmp(word, "phy") == 0) {
        /* phy <phy> interface add <ifname> [type <t>] [addr <mac>] */
        const char *phy_text, *ifname = NULL, *type_text = NULL, *mac_text = NULL;

        if (i + 4 >= argc || strcmp(argv[i + 2], "interface") != 0 ||
            strcmp(argv[i + 3], "add") != 0) {
            usage(stderr);
            return 1;
        }
        phy_text = argv[i + 1];
        ifname = argv[i + 4];
        for (int k = i + 5; k < argc; k++) {
            if (strcmp(argv[k], "type") == 0 && k + 1 < argc) {
                type_text = argv[++k];
            } else if (strcmp(argv[k], "addr") == 0 && k + 1 < argc) {
                mac_text = argv[++k];
            } else {
                fprintf(stderr, "%s: unexpected argument %s\n", prog, argv[k]);
                return 1;
            }
        }
        return do_add(phy_text, ifname, type_text, mac_text);
    }

    if (strcmp(word, "dev") == 0) {
        /* dev <ifname> del | dev <ifname> ssid */
        if (i + 2 < argc && strcmp(argv[i + 2], "ssid") == 0) {
            if (i + 3 != argc) {
                usage(stderr);
                return 1;
            }
            return do_ssid(argv[i + 1]);
        }
        if (i + 2 >= argc || strcmp(argv[i + 2], "del") != 0) {
            fprintf(stderr, "%s: use 'dev <ifname> del' or 'dev <ifname> ssid'\n", prog);
            return 1;
        }
        return do_del(argv[i + 1]);
    }

    fprintf(stderr, "%s: unknown command %s\n", prog, word);
    usage(stderr);
    return 1;
}
