/* lg_ipc - line-oriented Unix socket helpers shared by platform services.
 *
 * Original code, MIT. Every request is one '\n'-terminated line; every reply
 * is one '\n'-terminated line. Helpers bound all waits with a timeout.
 */
#ifndef LG_IPC_H
#define LG_IPC_H

#include <stddef.h>

int lg_unix_listen(const char *path, int backlog, char *err, size_t errsz);
int lg_unix_connect(const char *path, int timeout_ms, char *err, size_t errsz);
int lg_send_line(int fd, const char *line);
int lg_recv_line(int fd, char *out, size_t outsz, int timeout_ms);
/* One request/response on a fresh connection. Returns 0 with out filled. */
int lg_request(const char *path, const char *line, char *out, size_t outsz, int timeout_ms);
int lg_ping(const char *path, int timeout_ms);

/* Best-effort SET of one fact through a state socket. 0 == accepted. */
int lg_state_push(const char *sock, const char *key, const char *value, int timeout_ms);
/* SET one fact, waiting up to budget_ms for a socket that does not exist yet.
 *
 * connect() on a missing socket fails at once (ENOENT), so a one-shot publisher
 * that starts before the state service loses its fact for good - the 2026-11-19 drill
 * watched uplink.login read unknown for 420 s because the boot verdict was
 * pushed a second before the bus existed. This waits instead of retrying at the
 * caller's cadence. A refusal from a live socket returns at once: the value is
 * wrong, and waiting does not make it right. 0 == accepted. */
int lg_state_push_when_ready(const char *sock, const char *key, const char *value,
                             int timeout_ms, int budget_ms);
/* SET a batch of facts over one connection; values may contain spaces. */
int lg_state_push_many(const char *sock, const char *const *keys,
                       const char *const *values, size_t count, int timeout_ms);

/* Best-effort structured log line to the log sink ("{...}" envelope).
 *
 * The envelope is lg6151m.log.v1 (ts/ts_ms/level/src/pid/msg). A message longer
 * than LG_LOG_PAYLOAD_CAP is cut on a UTF-8 boundary and marked
 * "truncated":true. When the sink cannot take the line - missing socket,
 * busy, low disk, or a restart - the exact line is appended to a bounded
 * spool beside the socket (<dir>/logspool/<pid>-<src>.jsonl, 256 KiB) and
 * the log sink ingests it on its next start. That is how the boot window and a
 * sink restart stop being holes in the record. */
int lg_log_line(const char *sock, const char *src, const char *level, const char *msg,
                int timeout_ms);

/* One long-lived stream to the sink: "LG STREAM" puts the connection in
 * no-reply mode, so a supervisor can forward many child lines without one
 * connect per line. Returns a blocking fd, or -1. */
int lg_log_stream_open(const char *sock, int timeout_ms);
/* Append one lg6151m.log.v1 line to a stream. On failure the line goes to the
 * spool; the caller closes/reopens the stream. 0 == written. */
int lg_log_stream_write(int fd, const char *sock, const char *src, const char *level,
                        const char *msg);

#endif
