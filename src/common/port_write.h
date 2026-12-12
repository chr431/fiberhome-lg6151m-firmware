/* A CCCI port write that cannot stall the daemon. Original code, MIT.
 *
 * The CCCI port is a ring: when it is full, write(2) blocks. Measured on
 * this board, a frame the modem would not drain blocked the daemon in
 * write() for about 58 seconds - and a service that is not reading is a
 * service that has stopped answering, which is the one thing the modem
 * cannot survive (docs/investigations/ccci-rpcd-fsd.md). Every write on a
 * reply path is therefore bounded: it goes out or it is given up on. Both
 * responders answer on such a port, so this lives in common/ rather than
 * beside either of them.
 */
#ifndef LG_PORT_WRITE_H
#define LG_PORT_WRITE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Write up to len bytes to fd, giving up timeout_ms after the port stops
 * accepting. Returns the bytes that went out - 0 when the port was already
 * full. Never blocks longer than timeout_ms (plus one poll slice), and leaves
 * the descriptor's O_NONBLOCK flag as it found it. */
size_t port_write_bounded(int fd, const uint8_t *buf, size_t len,
                          int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* LG_PORT_WRITE_H */
