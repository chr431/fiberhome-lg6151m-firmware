/* v5web upstream adapters: files and unix sockets, with bounded waits.
 *
 * Every function here is I/O; the decision logic lives in web_core.c. A
 * collector that cannot reach its producer returns -1 and names why, so the
 * page renders unknown instead of a number nobody measured.
 */
#ifndef V5WEB_UPSTREAM_H
#define V5WEB_UPSTREAM_H

#include <stddef.h>

#include "lg_json.h"

#define V5WEB_JSON_MAX (128 * 1024)

struct v5web_up {
    const char *state_dir;
    const char *state_socket;
    const char *super_socket;
    const char *netd_socket;
    /* The statistics reader's query socket (ADR-0035 phase 2). */
    const char *stats_socket;
    const char *log_dir;
    const char *config_file;
    const char *config_default;
    const char *config_schema;
    const char *uplink_env;
    const char *uplink_dir;
    const char *uplink_state;
    const char *uplink_plan;
    /* The link document (ADR-0054) and the root its plugins' secret files
     * live under (ADR-0055): /data/v5/etc/uplink.json and /data/v5/secrets */
    const char *uplink_doc;
    const char *uplink_secrets;
    const char *lease_file;
    const char *portmap;
    const char *incident_file;
    const char *dhcp_model;
    const char *lag_file;
    /* The control plane's own paths (ADR-0030): the operator's documents, the
     * rendered artifact the boot chain reads, and one audit ledger. */
    const char *dhcp_user;      /* /data/v5/etc/dhcp.json (overlay over dhcp_model) */
    const char *wifi_user;      /* /data/v5/etc/wifi.json */
    const char *wifi_env;       /* /data/v5/etc/wifi.env (rendered, shell-safe) */
    const char *qos_user;       /* /data/v5/etc/qos.json (overlay over qos_model) */
    const char *qos_model;      /* /etc/v5/net/qos.json (the image's copy) */
    const char *qos_state;      /* /run/v5/qos.json (the daemon's per-device answer) */
    const char *control_audit;  /* /data/v5/logs/control.tsv */
    const char *wan_policy;     /* /data/v5/etc/wan.policy (the egress document) */
    const char *modem_user;     /* /data/v5/etc/modem.json (the cellular document) */
    const char *usb_conf;       /* /data/v5/etc/usb.conf (Type-C LAN switch) */
};

/* Read a JSON file, validate it, and re-serialize it compactly.
 * *age_ms is the file's age (0 when the clock says nothing sensible). */
int up_json_file(const char *path, struct lg_buf *out, long long *age_ms, char *err,
                 size_t errsz);

/* v5netd's reply is "OK <len>\n" followed by <len> bytes of JSON. */
int up_unix_json(const char *sock, const char *verb, struct lg_buf *out, char *err,
                 size_t errsz);
int up_unix_json_timeout(const char *sock, const char *verb, struct lg_buf *out, char *err,
                         size_t errsz, int reply_timeout_ms);
/* One line request, one line reply (supervisor). */
int up_unix_line(const char *sock, const char *line, char *out, size_t outsz, int timeout_ms);

/* Tail of a whitelisted log file: JSON array of lines, newest last. */
int up_log_tail(const char *dir, const char *file, int n, struct lg_buf *out, char *err,
                size_t errsz);
int up_incident_tail(const char *path, int n, struct lg_buf *out, char *err, size_t errsz);
int up_lease_tail(const char *path, int n, struct lg_buf *out, char *err, size_t errsz);

/* The uplink plugin's own status, composed from its files - never by running it. */
int up_uplink_status(const struct v5web_up *up, struct lg_buf *out);

/* v5cfg document, image defaults and the declared schema in one view. */
int up_config_view(const struct v5web_up *up, struct lg_buf *out);
int up_config_write(const struct v5web_up *up, const char *body, int reset,
                    struct lg_buf *out, int *status);

/* Append one lag row, rotating at 4 MiB and keeping two older files. */
int up_lag_append(const char *path, const char *line);

#endif /* V5WEB_UPSTREAM_H */
