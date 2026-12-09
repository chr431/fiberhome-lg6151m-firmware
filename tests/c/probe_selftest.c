/* probe_selftest - host unit tests for v5probe's pure pieces. Original code,
 * MIT.
 *
 * No root and no daemon: the encoder, the DNS answer validator and the SSH
 * banner judge are pure, plus one real UDP exchange over loopback so the
 * query bytes are proved against a socket rather than only against a table.
 */
#define _GNU_SOURCE
#include "probe_core.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;
static int checks;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

static void check_str(const char *got, const char *want, const char *what, int line)
{
    checks++;
    if (got == NULL || strcmp(got, want) != 0) {
        printf("FAIL line %d: %s: got '%s' want '%s'\n", line, what,
               got != NULL ? got : "(null)", want);
        failures++;
    }
}

#define CHECK_STR(got, want) check_str((got), (want), #got, __LINE__)

static void test_encoder(void)
{
    unsigned char q[V5_PROBE_DNS_MAX];
    size_t n;

    n = v5_probe_dns_query(q, sizeof(q), "v5-lg6151m", 0x1234);
    CHECK(n == 12 + 1 + 10 + 1 + 4); /* one 10-byte label, root, type/class */
    CHECK(q[0] == 0x12 && q[1] == 0x34);
    CHECK(q[2] == 0x01); /* RD */
    CHECK(q[4] == 0 && q[5] == 1);
    CHECK(q[12] == 10 && memcmp(q + 13, "v5-lg6151m", 10) == 0);
    CHECK(q[23] == 0); /* the root label */
    CHECK(q[24] == 0 && q[25] == 1); /* A */
    CHECK(q[26] == 0 && q[27] == 1); /* IN */

    /* A trailing dot is the same name. */
    {
        unsigned char r[V5_PROBE_DNS_MAX];
        size_t m = v5_probe_dns_query(r, sizeof(r), "lan.", 0x1234);
        CHECK(m == 12 + 1 + 3 + 1 + 4);
        CHECK(memcmp(q + 12, r + 12, 1) != 0); /* labels differ: sanity */
    }
    /* Two labels. */
    {
        size_t m = v5_probe_dns_query(q, sizeof(q), "v5-lg6151m.lan", 1);
        CHECK(m == 12 + 1 + 10 + 1 + 3 + 1 + 4);
    }
    /* Refusals: empty, empty label, over-long label, over-long name, a space,
     * a smaller buffer than one minimal query needs. */
    CHECK(v5_probe_dns_query(q, sizeof(q), "", 1) == 0);
    CHECK(v5_probe_dns_query(q, sizeof(q), "a..b", 1) == 0);
    CHECK(v5_probe_dns_query(q, sizeof(q), ".", 1) == 0);
    {
        char label[65];
        memset(label, 'a', sizeof(label));
        label[64] = '\0';
        CHECK(v5_probe_dns_query(q, sizeof(q), label, 1) == 0);
    }
    {
        char name[260];
        memset(name, 'a', sizeof(name));
        name[259] = '\0';
        CHECK(v5_probe_dns_query(q, sizeof(q), name, 1) == 0);
    }
    CHECK(v5_probe_dns_query(q, sizeof(q), "a b", 1) == 0);
    CHECK(v5_probe_dns_query(q, 18, "a", 1) == 0);
    CHECK(v5_probe_dns_query(q, sizeof(q), "a", 1) > 0);
}

static void test_dns_answer(void)
{
    unsigned char q[V5_PROBE_DNS_MAX];
    unsigned char r[V5_PROBE_DNS_MAX];
    size_t n = v5_probe_dns_query(q, sizeof(q), "v5-lg6151m", 0x1234);
    const char *why = NULL;

    CHECK(n > 12);
    memcpy(r, q, n);
    r[2] |= 0x80; /* QR: a response */
    CHECK(v5_probe_dns_answer(r, n, 0x1234, &why) == 0);

    /* NXDOMAIN is an answer: rcode 3 still proves the resolver answered. */
    r[3] = 0x03;
    CHECK(v5_probe_dns_answer(r, n, 0x1234, &why) == 0);
    r[3] = 0;

    /* A response to another query is not ours. */
    CHECK(v5_probe_dns_answer(r, n, 0x4321, &why) != 0);
    CHECK_STR(why, "id");
    /* A query is not an answer. */
    r[2] &= (unsigned char)~0x80;
    CHECK(v5_probe_dns_answer(r, n, 0x1234, &why) != 0);
    CHECK_STR(why, "not-a-response");
    r[2] |= 0x80;
    /* A non-QUERY opcode is not this probe's answer. */
    r[2] |= 0x08;
    CHECK(v5_probe_dns_answer(r, n, 0x1234, &why) != 0);
    CHECK_STR(why, "opcode");
    r[2] &= (unsigned char)~0x08;
    /* No question echoed. */
    r[4] = 0;
    r[5] = 0;
    CHECK(v5_probe_dns_answer(r, n, 0x1234, &why) != 0);
    CHECK_STR(why, "no-question");
    /* Short. */
    CHECK(v5_probe_dns_answer(r, 8, 0x1234, &why) != 0);
    CHECK_STR(why, "short");
}

static void test_ssh_banner(void)
{
    const char *why = NULL;
    static const char dropbear[] = "SSH-2.0-dropbear_2022.83\r\n";
    static const char openssh[] = "SSH-2.0-OpenSSH_9.6\n";
    static const char notice[] = "notice\r\nSSH-2.0-x\r\n";
    static const char http[] = "HTTP/1.1 400 Bad Request\r\n";
    static const char old[] = "SSH-1.99-x\r\n";

    CHECK(v5_probe_ssh_banner(dropbear, strlen(dropbear), &why) == 0);
    CHECK(v5_probe_ssh_banner(openssh, strlen(openssh), &why) == 0);
    /* RFC 4253: the server may send other lines first. */
    CHECK(v5_probe_ssh_banner(notice, strlen(notice), &why) == 0);
    /* A different protocol on port 22. */
    CHECK(v5_probe_ssh_banner(http, strlen(http), &why) != 0);
    CHECK_STR(why, "not-ssh");
    /* 1.99 is not this probe's claim. */
    CHECK(v5_probe_ssh_banner(old, strlen(old), &why) != 0);
    /* Partial is not a banner. */
    CHECK(v5_probe_ssh_banner("SSH-2.0", 7, &why) != 0);
    CHECK(v5_probe_ssh_banner(NULL, 0, &why) != 0);
    CHECK_STR(why, "empty");
}

/* A real datagram exchange: the encoder's bytes go to a socket, a
 * resolver-shaped peer answers them, and the validator accepts the reply.
 * This is the one part of the probe a table cannot prove. */
static void test_loopback_exchange(void)
{
    unsigned char q[V5_PROBE_DNS_MAX];
    unsigned char rsp[V5_PROBE_DNS_MAX];
    unsigned char ans[V5_PROBE_DNS_MAX];
    struct sockaddr_in srv_addr;
    struct sockaddr_in cli_addr;
    socklen_t addrlen;
    unsigned short id = 0xbeef;
    size_t qlen = v5_probe_dns_query(q, sizeof(q), "v5-lg6151m", id);
    const char *why = NULL;
    int srv;
    int cli;

    CHECK(qlen > 12);
    srv = socket(AF_INET, SOCK_DGRAM, 0);
    cli = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(srv >= 0 && cli >= 0);
    memset(&srv_addr, 0, sizeof(srv_addr));
    srv_addr.sin_family = AF_INET;
    srv_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    srv_addr.sin_port = 0;
    CHECK(bind(srv, (struct sockaddr *)&srv_addr, sizeof(srv_addr)) == 0);
    addrlen = sizeof(srv_addr);
    CHECK(getsockname(srv, (struct sockaddr *)&srv_addr, &addrlen) == 0);
    memset(&cli_addr, 0, sizeof(cli_addr));
    cli_addr.sin_family = AF_INET;
    cli_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    cli_addr.sin_port = 0;
    CHECK(bind(cli, (struct sockaddr *)&cli_addr, sizeof(cli_addr)) == 0);
    addrlen = sizeof(cli_addr);
    CHECK(getsockname(cli, (struct sockaddr *)&cli_addr, &addrlen) == 0);

    CHECK(sendto(cli, q, qlen, 0, (struct sockaddr *)&srv_addr, sizeof(srv_addr)) ==
          (ssize_t)qlen);
    addrlen = sizeof(cli_addr);
    {
        ssize_t got = recvfrom(srv, rsp, sizeof(rsp), 0, (struct sockaddr *)&cli_addr, &addrlen);
        CHECK(got == (ssize_t)qlen);
        CHECK(memcmp(rsp, q, qlen) == 0);
        rsp[2] |= 0x80; /* answer it */
        CHECK(sendto(srv, rsp, (size_t)got, 0, (struct sockaddr *)&cli_addr, addrlen) == got);
    }
    {
        ssize_t got = recvfrom(cli, ans, sizeof(ans), 0, NULL, NULL);
        CHECK(got > 0);
        CHECK(v5_probe_dns_answer(ans, (size_t)got, id, &why) == 0);
    }
    close(cli);
    close(srv);
}


/* The access and gadget judges (2026-11-25): a hostapd STATUS reply and the
 * two claims built from counts. */
static void test_hostapd_status(void)
{
    const char *why = NULL;
    int sta = -1;
    const char *enabled = "state=ENABLED\nphy=phy0\nnum_sta[0]=2\nbss[0]=y\n\n";
    const char *disabled = "state=COUNTRY_UPDATE\nnum_sta[0]=0\n\n";
    const char *bss = "bss[0]=hidden\nstate=DISABLED\n\n";
    const char *nosta = "state=ENABLED\n\n";

    CHECK(v5_probe_hostapd_status(enabled, strlen(enabled), &sta, &why) == 0);
    CHECK(sta == 2);
    CHECK_STR(why, "none");
    CHECK(v5_probe_hostapd_status(disabled, strlen(disabled), &sta, &why) == -1);
    CHECK(sta == 0);
    CHECK_STR(why, "not-enabled");
    CHECK(v5_probe_hostapd_status(bss, strlen(bss), &sta, &why) == -1);
    CHECK_STR(why, "not-enabled");
    CHECK(v5_probe_hostapd_status(nosta, strlen(nosta), &sta, &why) == 0);
    CHECK(sta == 0);
    CHECK(v5_probe_hostapd_status("PONG\n", 5, &sta, &why) == -1);
    CHECK_STR(why, "no-state");
    CHECK(v5_probe_hostapd_status("", 0, &sta, &why) == -1);
    CHECK_STR(why, "empty");
    CHECK(v5_probe_hostapd_status(NULL, 0, NULL, NULL) == -1);
}

static void test_ap_and_gadget_claims(void)
{
    const char *why = NULL;

    CHECK(v5_probe_ap_ok(2, 2, &why) == 1);
    CHECK_STR(why, "none");
    CHECK(v5_probe_ap_ok(0, 0, &why) == 0);
    CHECK_STR(why, "no-bss");
    CHECK(v5_probe_ap_ok(2, 1, &why) == 0);
    CHECK_STR(why, "a-bss-silent");
    CHECK(v5_probe_ap_ok(1, 0, &why) == 0);
    CHECK_STR(why, "no-bss-answers");

    CHECK(v5_probe_gadget_ok(1, 1, 2, 2, &why) == 1);
    CHECK(v5_probe_gadget_ok(0, 0, 0, 0, &why) == 0);
    CHECK_STR(why, "no-gadget");
    CHECK(v5_probe_gadget_ok(1, 0, 2, 2, &why) == 0);
    CHECK_STR(why, "no-udc");
    CHECK(v5_probe_gadget_ok(1, 1, 0, 0, &why) == 0);
    CHECK_STR(why, "no-function");
    CHECK(v5_probe_gadget_ok(1, 1, 2, 1, &why) == 0);
    CHECK_STR(why, "a-function-has-no-netdev");
}
int main(void)
{
    test_encoder();
    test_dns_answer();
    test_ssh_banner();
    test_loopback_exchange();
    test_hostapd_status();
    test_ap_and_gadget_claims();
    printf("probe selftest: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
