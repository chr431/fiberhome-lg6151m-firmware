/* Host unit test for the authorized_keys line validator. Original code, MIT. */
#include "sshkeys.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond, name)                                                        \
    do {                                                                         \
        checks++;                                                                \
        if (cond) {                                                              \
            printf("ok   %s\n", name);                                           \
        } else {                                                                 \
            printf("FAIL %s (line %d)\n", name, __LINE__);                      \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static int ok(const char *line)
{
    char err[160];
    return v5ssh_key_line_ok(line, strlen(line), err, sizeof(err));
}

#define ED "AAAAC3NzaC1lZDI1NTE5AAAAIBX0VB2m2snmjOCc7A7A9gOfLj7LXOZDLD+2PVMxxcrz"

int main(void)
{
    char rs[160], longline[1200];
    size_t n = 0;

    CHECK(ok("ssh-ed25519 " ED " user@host"), "ed25519 with a comment");
    CHECK(ok("ssh-ed25519 " ED), "ed25519 without a comment");
    CHECK(ok("  ssh-ed25519 " ED "  "), "leading and trailing spaces are trimmed");
    snprintf(rs, sizeof(rs), "ssh-rsa %s", "AAAA");
    for (int i = 0; i < 31; i++) strcat(rs, "AAAA");
    CHECK(ok(rs), "rsa blob (base64 length)");
    snprintf(rs, sizeof(rs), "ecdsa-sha2-nistp256 %s", "AAAA");
    for (int i = 0; i < 15; i++) strcat(rs, "AAAA");
    CHECK(ok(rs), "ecdsa blob (base64 length)");
    snprintf(rs, sizeof(rs), "sk-ssh-ed25519@openssh.com %s", "AAAA");
    for (int i = 0; i < 15; i++) strcat(rs, "AAAA");
    CHECK(ok(rs), "security-key blob");

    CHECK(!ok(""), "empty line");
    CHECK(!ok("   "), "whitespace-only line");
    CHECK(!ok("# a comment is not a key"), "comment line");
    CHECK(!ok("command=\"x\" ssh-ed25519 " ED), "an option is not a key type");
    CHECK(!ok("ssh-ed25519"), "key blob missing");
    CHECK(!ok("ssh-ed25519 AAAA"), "key blob too short");
    CHECK(!ok("ssh-unknown " ED), "unknown key type");
    snprintf(rs, sizeof(rs), "ssh-ed25519 %s=AAA", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
    CHECK(!ok(rs), "padding inside the blob");
    CHECK(!ok("ssh-ed25519 " ED "\n"), "control character");
    CHECK(ok("ssh-ed25519 " ED " ="), "an = separated by a space is a comment, not padding");
    for (n = 0; n < 1100; n++) longline[n] = 'a';
    longline[n] = 0;
    CHECK(!ok(longline), "line longer than 1024");

    printf("\n%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
