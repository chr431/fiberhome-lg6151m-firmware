/* dhcpgen - declarative dnsmasq configuration for V5.
 *
 * Pure logic: validates the model and renders dnsmasq.conf. v5dhcp (the CLI)
 * owns writing the file and calling dnsmasq --test / SIGHUP.
 * Original code, MIT.
 */
#ifndef DHCPGEN_H
#define DHCPGEN_H

#include <net/if.h>
#include <stddef.h>

#define DHCP_MAX_POOLS 4
#define DHCP_MAX_LEASES 64
#define DHCP_MAX_UPSTREAM 4
#define DHCP_MAX_DNS 4
#define DHCP_MAX_IFS 4
#define DHCP_ERRLEN 512
#define DHCP_RENDER_MAX 16384

struct dhcp_pool {
    char name[32];
    char interface[IF_NAMESIZE];
    int family;                 /* AF_INET or AF_INET6 */
    char mode[16];              /* v6 only: "slaac" (RA + RDNSS) | "ra-stateless" (O-flag,
                                 * answers DHCPv6 information-requests) | "stateful" (M-flag) */
    int ra;                     /* v6: ask dnsmasq for router advertisements */
    int ra_lifetime;            /* v6: RA lifetime in seconds */
    char network[64];
    int prefix;
    char range_start[64];
    char range_end[64];
    char netmask[64];
    char lease_time[16];
    char gateway[64];
    char dns[DHCP_MAX_DNS][64];
    size_t ndns;
    char domain[64];
};

struct dhcp_lease {
    char mac[32];
    char ip[64];
    char hostname[64];
    char pool[32];
};

struct dhcp_upstream {
    char address[64];
    char domain[64];
};

struct dhcp_model {
    char schema[24];
    char domain[64];
    char interfaces[DHCP_MAX_IFS][IF_NAMESIZE];
    size_t ninterfaces;
    char bind_mode[16];
    struct dhcp_pool pools[DHCP_MAX_POOLS];
    size_t npools;
    struct dhcp_lease leases[DHCP_MAX_LEASES];
    size_t nleases;
    struct dhcp_upstream upstream[DHCP_MAX_UPSTREAM];
    size_t nupstream;
    int all_servers;
    int authoritative;
    int log_dhcp;
    int cache_size;
    int local_ttl;
    int domain_needed;
    int bogus_priv;
    int no_resolv;
    char lease_file[128];
    char pid_file[128];
    char conf_dir[128];
    char dnsmasq_path[128];
    char err[DHCP_ERRLEN];
};

void dhcp_init(struct dhcp_model *m);
int dhcp_parse(struct dhcp_model *m, const char *text, size_t len, const char *origin);
int dhcp_parse_file(struct dhcp_model *m, const char *path);
int dhcp_render(const struct dhcp_model *m, char *out, size_t outsz);
int dhcp_model_json(const struct dhcp_model *m, char *out, size_t outsz);

#endif /* DHCPGEN_H */
