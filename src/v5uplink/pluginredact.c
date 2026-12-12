/* pluginredact - see pluginredact.h. Original code, MIT. */
#define _GNU_SOURCE
#include "pluginredact.h"

#include "lg_codec.h"

#include <string.h>

/* ---- the patterns --------------------------------------------------------- */

static int add_pattern(struct redact_set *rs, size_t *used, const char *text, size_t len)
{
    size_t i;

    if (len < 4 || *used + len + 1 > sizeof(rs->pool) || rs->n >= REDACT_PATTERNS_MAX) {
        return -1;
    }
    for (i = 0; i < (size_t)rs->n; i++) {
        if (rs->len[i] == len && memcmp(rs->pool + rs->off[i], text, len) == 0) {
            return 0;               /* a form that is the same as one already here */
        }
    }
    rs->off[rs->n] = *used;
    rs->len[rs->n] = len;
    memcpy(rs->pool + *used, text, len);
    rs->pool[*used + len] = '\0';
    *used += len + 1;
    rs->n++;
    return 0;
}

/* A form of a secret as the codec wrote it, `written` bytes long: -1 when the
 * codec refused to write it. */
static int add_form(struct redact_set *rs, size_t *used, const char *buf, int written)
{
    return (written < 0) ? -1 : add_pattern(rs, used, buf, (size_t)written);
}

int redact_make(struct redact_set *rs, const char *const *secrets, const int *lens, int count)
{
    char buf[PLUGIN_TEXT_MAX * 3 + 1];
    size_t used = 0;
    size_t len;
    int failed = 0;         /* a form that did not fit */

    memset(rs, 0, sizeof(*rs));
    if (count > PLUGIN_FIELDS_MAX) {
        return -1;
    }
    for (int i = 0; i < count; i++) {
        const unsigned char *s = (const unsigned char *)secrets[i];

        len = (size_t)lens[i];
        if (lens[i] < 4 || lens[i] > PLUGIN_TEXT_MAX || s == NULL) {
            rs->n = 0;
            return -1;
        }
        /* Every form, or none of the secret: a set missing one form would
         * let that one through. */
        if (add_pattern(rs, &used, (const char *)s, len) != 0 ||
            add_form(rs, &used, buf, lg_pct_encode(buf, sizeof(buf), s, len, 1)) != 0 ||
            add_form(rs, &used, buf, lg_pct_encode(buf, sizeof(buf), s, len, 0)) != 0) {
            failed = 1;
        }
        for (unsigned flags = 0; !failed && flags < 4u; flags++) {
            if ((flags & 1u) == 0 && len % 3 == 0) {
                continue;           /* without padding is the same as with it */
            }
            if (add_form(rs, &used, buf, lg_b64_encode(buf, sizeof(buf), s, len, flags)) != 0) {
                failed = 1;
            }
        }
        if (!failed &&
            (add_form(rs, &used, buf, lg_hex_encode(buf, sizeof(buf), s, len, 0)) != 0 ||
             add_form(rs, &used, buf, lg_hex_encode(buf, sizeof(buf), s, len, 1)) != 0)) {
            failed = 1;
        }
        if (failed) {
            rs->n = 0;
            return -1;
        }
    }
    /* No secret is no pattern: a plugin with no password has nothing to hide. */
    /* The longest first, so that a form is never cut up by a shorter one. */
    for (int i = 1; i < rs->n; i++) {
        for (int j = i; j > 0 && rs->len[j - 1] < rs->len[j]; j--) {
            size_t t;

            t = rs->len[j - 1];
            rs->len[j - 1] = rs->len[j];
            rs->len[j] = t;
            t = rs->off[j - 1];
            rs->off[j - 1] = rs->off[j];
            rs->off[j] = t;
        }
    }
    return 0;
}

/* ---- the text ------------------------------------------------------------- */

static size_t replace_all(char *text, size_t len, const char *pat, size_t patlen)
{
    size_t i = 0, o = 0;

    while (i < len) {
        if (i + patlen <= len && memcmp(text + i, pat, patlen) == 0) {
            /* patlen is at least four: the asterisks never reach unread bytes. */
            memcpy(text + o, "****", 4);
            o += 4;
            i += patlen;
        } else {
            text[o++] = text[i++];
        }
    }
    return o;
}

size_t redact_text(const struct redact_set *rs, char *text, size_t len)
{
    for (int i = 0; i < rs->n; i++) {
        len = replace_all(text, len, rs->pool + rs->off[i], rs->len[i]);
    }
    return len;
}

/* ---- a JSON text ---------------------------------------------------------- */

static int hex_value(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* The content of one string, between its quotes: its bytes. (size_t)-1 when
 * it is not one the tree's writer could have left. */
static size_t json_unescape(const char *in, size_t n, char *out)
{
    static const char named[] = "\"\\/bfnrt";
    static const char as_byte[] = "\"\\/\b\f\n\r\t";
    size_t i, o = 0;

    for (i = 0; i < n; i++) {
        char c = in[i];
        const char *k;
        unsigned cp;

        if (c != '\\') {
            out[o++] = c;
            continue;
        }
        if (++i >= n) {
            return (size_t)-1;
        }
        k = (in[i] != '\0') ? strchr(named, in[i]) : NULL;
        if (k != NULL) {
            out[o++] = as_byte[k - named];
            continue;
        }
        if (in[i] != 'u' || i + 4 >= n) {
            return (size_t)-1;
        }
        cp = 0;
        for (int d = 1; d <= 4; d++) {
            int h = hex_value((unsigned char)in[i + d]);

            if (h < 0) {
                return (size_t)-1;
            }
            cp = (cp << 4) | (unsigned)h;
        }
        i += 4;
        /* UTF-8, a code point at a time: a surrogate stays what it was, for
         * the tree's parser reads one as its own code point. */
        if (cp < 0x80) {
            out[o++] = (char)cp;
        } else if (cp < 0x800) {
            out[o++] = (char)(0xC0 | (cp >> 6));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[o++] = (char)(0xE0 | (cp >> 12));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[o++] = (char)(0xF0 | (cp >> 18));
            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    return o;
}

/* The bytes of a string's content, as the tree's writer escapes them. */
static size_t json_escape(const char *in, size_t n, char *out)
{
    static const char hex[] = "0123456789abcdef";
    size_t o = 0;

    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];

        switch (c) {
        case '"':  out[o++] = '\\'; out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
        case '\n': out[o++] = '\\'; out[o++] = 'n'; break;
        case '\r': out[o++] = '\\'; out[o++] = 'r'; break;
        case '\t': out[o++] = '\\'; out[o++] = 't'; break;
        case '\b': out[o++] = '\\'; out[o++] = 'b'; break;
        case '\f': out[o++] = '\\'; out[o++] = 'f'; break;
        default:
            if (c < 0x20) {
                out[o++] = '\\';
                out[o++] = 'u';
                out[o++] = '0';
                out[o++] = '0';
                out[o++] = hex[c >> 4];
                out[o++] = hex[c & 15];
            } else {
                out[o++] = (char)c;
            }
            break;
        }
    }
    return o;
}

size_t redact_json(const struct redact_set *rs, char *text, size_t len)
{
    static char content[REDACT_STRING_MAX + 1];
    static char escaped[REDACT_STRING_MAX * 6 + 1];
    size_t i = 0, o = 0;

    while (i < len) {
        size_t j, k, n, m;

        if (text[i] != '"') {
            text[o++] = text[i++];
            continue;
        }
        /* One string, from its quote to its quote. */
        j = i + 1;
        while (j < len) {
            if (text[j] == '\\') {
                j += 2;
            } else if (text[j] == '"') {
                break;
            } else {
                j++;
            }
        }
        if (j >= len) {
            return (size_t)-1;      /* a string that never ends: no word of it is trusted */
        }
        j++;
        for (k = j; k < len && (text[k] == ' ' || text[k] == '\t' || text[k] == '\n' ||
                                text[k] == '\r'); k++) {
        }
        if (k < len && text[k] == ':') {
            for (k = i; k < j; k++) {
                text[o++] = text[k];    /* a key, as it came */
            }
            i = j;
            continue;
        }
        if (j - i - 2 > REDACT_STRING_MAX) {
            return (size_t)-1;
        }
        n = json_unescape(text + i + 1, j - i - 2, content);
        if (n == (size_t)-1) {
            return (size_t)-1;
        }
        n = redact_text(rs, content, n);
        m = json_escape(content, n, escaped);
        if (m > j - i - 2) {
            return (size_t)-1;      /* it grew: the text was not the writer's */
        }
        text[o++] = '"';
        memcpy(text + o, escaped, m);
        o += m;
        text[o++] = '"';
        i = j;
    }
    text[o] = '\0';
    return o;
}
