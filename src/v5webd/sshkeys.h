/* sshkeys - the one validator for one line in dropbear authorized_keys.
 *
 * Original code, MIT.
 *
 * The GUI accepts a public key from an operator. It must not accept an
 * authorized_keys option (`command=`, `from=`, `no-pty,...`): those are where
 * a pasted line stops being a key and becomes a policy this daemon has no
 * business writing. Only the supported key types, a base64 blob and an
 * optional printable comment pass.
 */
#ifndef V5SSHKEYS_H
#define V5SSHKEYS_H

#include <stddef.h>

/* 1 when line[0..len) is one public-key line this box may authorize. */
int v5ssh_key_line_ok(const char *line, size_t len, char *err, size_t errsz);

#endif /* V5SSHKEYS_H */
