/* sshkeys - see sshkeys.h. Original code, MIT. */
#include "sshkeys.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define SSH_LINE_MAX 1024

static int type_ok(const char *s, size_t n)
{
    static const char *const types[] = {
        "ssh-ed25519",
        "ssh-rsa",
        "ecdsa-sha2-nistp256",
        "ecdsa-sha2-nistp384",
        "ecdsa-sha2-nistp521",
        "sk-ssh-ed25519@openssh.com",
        "sk-ecdsa-sha2-nistp256@openssh.com",
    };

    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (strlen(types[i]) == n && strncmp(types[i], s, n) == 0) {
            return 1;
        }
    }
    return 0;
}

int v5ssh_key_line_ok(const char *line, size_t len, char *err, size_t errsz)
{
    size_t start = 0, end = len, tlen = 0, blen = 0, i;
    int pad = 0, seen_pad = 0;

    if (err != NULL && errsz > 0) {
        err[0] = 0;
    }
    if (line == NULL) {
        if (err != NULL && errsz > 0) snprintf(err, errsz, "empty line");
        return 0;
    }
    while (start < end && (line[start] == ' ' || line[start] == '\t')) start++;
    while (end > start && (line[end - 1] == ' ' || line[end - 1] == '\t')) end--;
    if (start == end) {
        if (err != NULL && errsz > 0) snprintf(err, errsz, "empty line");
        return 0;
    }
    if (end - start > SSH_LINE_MAX) {
        if (err != NULL && errsz > 0) snprintf(err, errsz, "line is longer than %d bytes", SSH_LINE_MAX);
        return 0;
    }
    for (i = start; i < end; i++) {
        unsigned char ch = (unsigned char)line[i];
        if (ch < 0x20 || ch == 0x7f) {
            if (err != NULL && errsz > 0) snprintf(err, errsz, "control character in the line");
            return 0;
        }
    }
    while (start + tlen < end && line[start + tlen] != ' ') tlen++;
    if (tlen == 0 || !type_ok(line + start, tlen)) {
        if (err != NULL && errsz > 0) snprintf(err, errsz, "the first word is not a supported key type");
        return 0;
    }
    start += tlen;
    while (start < end && line[start] == ' ') start++;
    if (start >= end) {
        if (err != NULL && errsz > 0) snprintf(err, errsz, "the key blob is missing");
        return 0;
    }
    while (start + blen < end && line[start + blen] != ' ') blen++;
    if (blen < 40 || blen % 4 != 0) {
        if (err != NULL && errsz > 0) snprintf(err, errsz, "the key blob has an impossible length");
        return 0;
    }
    for (i = 0; i < blen; i++) {
        unsigned char ch = (unsigned char)line[start + i];
        if (ch == '=') {
            pad++;
            seen_pad = 1;
            if (i < blen - 2) {
                if (err != NULL && errsz > 0) snprintf(err, errsz, "padding before the end of the key blob");
                return 0;
            }
        } else if (!(isalnum(ch) || ch == '+' || ch == '/')) {
            if (err != NULL && errsz > 0) snprintf(err, errsz, "the key blob is not base64");
            return 0;
        } else if (seen_pad) {
            if (err != NULL && errsz > 0) snprintf(err, errsz, "data after the key blob padding");
            return 0;
        }
    }
    if (pad > 2) {
        if (err != NULL && errsz > 0) snprintf(err, errsz, "too much key blob padding");
        return 0;
    }
    return 1;
}
