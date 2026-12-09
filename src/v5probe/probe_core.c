/* v5probe's pure pieces. Original code, MIT. See probe_core.h for the why. */
#include "probe_core.h"

#include <stdlib.h>
#include <string.h>

/* One label character: DNS allows more, but this probe asks for a name this
 * image configured, and refusing anything else keeps the encoder trivial. */
static int label_char(unsigned char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
}

size_t v5_probe_dns_query(unsigned char *buf, size_t cap, const char *name,
                          unsigned short id)
{
    size_t n;
    size_t pos = 12;
    size_t lpos;
    size_t llen;

    if (buf == NULL || name == NULL || cap < 12 + 1 + 1 + 1 + 4) {
        return 0;
    }
    n = strlen(name);
    if (n > 0 && name[n - 1] == '.') {
        n--;
    }
    if (n == 0 || n > 253) {
        return 0;
    }
    memset(buf, 0, 12);
    buf[0] = (unsigned char)(id >> 8);
    buf[1] = (unsigned char)(id & 0xff);
    buf[2] = 0x01; /* RD */
    buf[5] = 1;    /* QDCOUNT = 1 */
    lpos = pos++;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)name[i];
        if (ch == '.') {
            llen = pos - lpos - 1;
            if (llen == 0 || llen > 63) {
                return 0;
            }
            buf[lpos] = (unsigned char)llen;
            lpos = pos++;
        } else {
            if (!label_char(ch) || pos + 5 >= cap) {
                return 0;
            }
            buf[pos++] = ch;
        }
    }
    llen = pos - lpos - 1;
    if (llen == 0 || llen > 63) {
        return 0;
    }
    buf[lpos] = (unsigned char)llen;
    if (pos + 5 > cap) {
        return 0;
    }
    buf[pos++] = 0; /* the root label */
    buf[pos++] = 0;
    buf[pos++] = 1; /* QTYPE A */
    buf[pos++] = 0;
    buf[pos++] = 1; /* QCLASS IN */
    return pos;
}

int v5_probe_dns_answer(const unsigned char *buf, size_t len, unsigned short id,
                        const char **why)
{
    unsigned short got;

    if (why != NULL) {
        *why = "none";
    }
    if (buf == NULL || len < 12) {
        if (why != NULL) {
            *why = "short";
        }
        return -1;
    }
    got = (unsigned short)(((unsigned)buf[0] << 8) | buf[1]);
    if (got != id) {
        if (why != NULL) {
            *why = "id";
        }
        return -1;
    }
    if ((buf[2] & 0x80) == 0) {
        if (why != NULL) {
            *why = "not-a-response";
        }
        return -1;
    }
    if ((buf[2] & 0x78) != 0) {
        if (why != NULL) {
            *why = "opcode";
        }
        return -1;
    }
    if ((((unsigned)buf[4] << 8) | buf[5]) == 0) {
        if (why != NULL) {
            *why = "no-question";
        }
        return -1;
    }
    return 0;
}

int v5_probe_ssh_banner(const char *buf, size_t len, const char **why)
{
    size_t i = 0;

    if (why != NULL) {
        *why = "none";
    }
    if (buf == NULL || len == 0) {
        if (why != NULL) {
            *why = "empty";
        }
        return -1;
    }
    while (i < len) {
        if (len - i >= 8 && memcmp(buf + i, "SSH-2.0-", 8) == 0) {
            return 0;
        }
        {
            const char *nl = memchr(buf + i, '\n', len - i);
            if (nl == NULL) {
                break;
            }
            i = (size_t)(nl - buf) + 1;
        }
    }
    if (why != NULL) {
        *why = "not-ssh";
    }
    return -1;
}

/* ---- the access and gadget facts (2026-11-25) ------------------------- */

/* Read one "key=value" line of a hostapd STATUS reply. Returns the value
 * start or NULL; |vlen| is set to the value length (trailing CR and spaces
 * trimmed). */
static const char *status_value(const char *buf, size_t len, const char *key,
                                size_t *vlen)
{
    size_t klen = strlen(key);
    size_t i = 0;

    while (i < len) {
        size_t end = i;
        size_t vn;
        const char *v;

        while (end < len && buf[end] != '\n') {
            end++;
        }
        if ((size_t)(end - i) > klen && memcmp(buf + i, key, klen) == 0 &&
            buf[i + klen] == '=') {
            v = buf + i + klen + 1;
            vn = (size_t)(buf + end - v);
            while (vn > 0 && (v[vn - 1] == '\r' || v[vn - 1] == ' ')) {
                vn--;
            }
            *vlen = vn;
            return v;
        }
        i = end + 1;
    }
    return NULL;
}

int v5_probe_hostapd_status(const char *buf, size_t len, int *num_sta,
                            const char **why)
{
    const char *v;
    size_t vn = 0;
    int n = 0;

    if (num_sta != NULL) {
        *num_sta = 0;
    }
    if (why != NULL) {
        *why = "none";
    }
    if (buf == NULL || len == 0) {
        if (why != NULL) {
            *why = "empty";
        }
        return -1;
    }
    v = status_value(buf, len, "state", &vn);
    if (v == NULL) {
        if (why != NULL) {
            *why = "no-state";
        }
        return -1;
    }
    if (!(vn == 7 && memcmp(v, "ENABLED", 7) == 0)) {
        if (why != NULL) {
            *why = "not-enabled";
        }
        return -1;
    }
    v = status_value(buf, len, "num_sta[0]", &vn);
    if (v != NULL && vn > 0 && vn < 8) {
        char tmp[8];

        memcpy(tmp, v, vn);
        tmp[vn] = '\0';
        n = atoi(tmp);
        if (n < 0) {
            n = 0;
        }
    }
    if (num_sta != NULL) {
        *num_sta = n;
    }
    return 0;
}

int v5_probe_ap_ok(int sockets, int enabled, const char **why)
{
    if (why != NULL) {
        *why = "none";
    }
    if (sockets <= 0) {
        if (why != NULL) {
            *why = "no-bss";
        }
        return 0;
    }
    if (enabled != sockets) {
        if (why != NULL) {
            *why = enabled == 0 ? "no-bss-answers" : "a-bss-silent";
        }
        return 0;
    }
    return 1;
}

int v5_probe_gadget_ok(int gadgets, int bound, int declared, int wired,
                       const char **why)
{
    if (why != NULL) {
        *why = "none";
    }
    if (gadgets <= 0) {
        if (why != NULL) {
            *why = "no-gadget";
        }
        return 0;
    }
    if (bound <= 0) {
        if (why != NULL) {
            *why = "no-udc";
        }
        return 0;
    }
    if (declared <= 0) {
        if (why != NULL) {
            *why = "no-function";
        }
        return 0;
    }
    if (wired != declared) {
        if (why != NULL) {
            *why = "a-function-has-no-netdev";
        }
        return 0;
    }
    return 1;
}
