/* netagent_run - the AP side of MD1's own interfaces (ADR-0047).
 *
 * MD1 brings up the PDNs its own stacks need (IMS, emergency, ...) as
 * transaction interfaces: for each it raises IND 0x4302 and waits for the AP
 * to answer on 0x0313 that the Linux side of the ccmni is configured. It also
 * asks the AP to keep TCP/UDP ports reserved (CMD 0x8303 -> 0x8304), so no
 * host socket takes the port its SIP stack is about to use.
 *
 * Boundary (ADR-0007, ADR-0020): only the ccmni<N> MD1 names is written, and
 * only with its own addresses, source rules and routes in table
 * NETAGENT_TABLE_IMS. wwan0, the main table and V5's own bearer (the pair in
 * /run/v5/wan.map) stay v5netd's and lg6151m-modem-up.sh's.
 *
 * The wire facts are libnetagent.so's (netagent.h names them). V5M_TRACE=1
 * prints every frame's payload in hex, and subscribes this port to the AT
 * URC indication so the modem's unsolicited lines are visible beside them.
 */
#ifndef LG_NETAGENT_RUN_H
#define LG_NETAGENT_RUN_H

/* Run the responder on the netagent MIPC port until SIGTERM or SIGINT.
 * log_sock is the V5 log socket (may be NULL). Returns an exit code. */
int netagent_run(const char *log_sock);

#endif /* LG_NETAGENT_RUN_H */
