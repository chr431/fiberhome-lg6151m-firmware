/* V5-owned CCCI modem-bootstrap decisions. Original code, MIT. */
#include "mdboot.h"

#include <string.h>

void mdboot_boot_data_defaults(struct mdboot_boot_data *out)
{
    if (!out)
        return;
    out->mdlog_mode = 0;
    out->sbp_code = 0;
    out->dbg_dump = MDBOOT_DBG_DUMP_INVALID;
    out->boot_mode = 0;
}

void mdboot_pack_boot_data(const struct mdboot_boot_data *in,
                           uint32_t out[MDBOOT_BOOT_DATA_WORDS])
{
    if (!out)
        return;
    memset(out, 0, sizeof(uint32_t) * MDBOOT_BOOT_DATA_WORDS);
    if (!in)
        return;
    out[MDBOOT_W_MDLOG_MODE] = in->mdlog_mode;
    out[MDBOOT_W_SBP_CODE] = in->sbp_code;
    out[MDBOOT_W_DUMP_FLAG] = in->dbg_dump;
    out[MDBOOT_W_BOOT_MODE] = in->boot_mode;
}

/* "md<N>:" followed by a decimal state, or by "n/a". */
int mdboot_parse_md_state(const char *line, unsigned md_index)
{
    size_t i;
    char want[8];
    int want_len;

    if (!line || md_index == 0 || md_index > 99u)
        return -1;
    want_len = 0;
    want[want_len++] = 'm';
    want[want_len++] = 'd';
    if (md_index >= 10u)
        want[want_len++] = (char)('0' + (int)(md_index / 10u));
    want[want_len++] = (char)('0' + (int)(md_index % 10u));
    want[want_len] = '\0';

    for (i = 0; line[i] != '\0'; i++) {
        /* Match a whole token: the character before must not be alnum. */
        if (i > 0 && ((line[i - 1] >= 'a' && line[i - 1] <= 'z') ||
                      (line[i - 1] >= '0' && line[i - 1] <= '9')))
            continue;
        if (strncmp(&line[i], want, (size_t)want_len) != 0)
            continue;
        if (line[i + (size_t)want_len] != ':')
            continue;
        {
            const char *v = &line[i + (size_t)want_len + 1];
            int state = 0;
            size_t digits = 0;
            while (*v == ' ')
                v++;
            while (*v >= '0' && *v <= '9') {
                state = state * 10 + (*v - '0');
                digits++;
                v++;
                if (digits > 3)
                    return -1;
            }
            if (digits == 0)
                return -1; /* "n/a" or empty */
            return state;
        }
    }
    return -1;
}

int mdboot_parse_nvram_marker(const unsigned char *buf, size_t len)
{
    if (!buf || len < 1)
        return -1;
    if (buf[0] == (unsigned char)'1')
        return 1;
    if (buf[0] == (unsigned char)'0')
        return 0;
    return -1;
}

const char *mdboot_state_name(int state)
{
    switch (state) {
    case 0: return "0";
    case 1: return "1";
    case 2: return "2";
    case 3: return "3";
    case 4: return "4";
    case 5: return "5";
    default: return "unknown";
    }
}
