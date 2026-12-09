/* nftmodel - declarative firewall/NAT model and nftables ruleset renderer.
 *
 * Pure logic: builds the ruleset text and compares it with what the kernel
 * reports. v5nft (the CLI) owns the nft(8) invocation.
 * Original code, MIT.
 */
#ifndef NFTMODEL_H
#define NFTMODEL_H

#include <net/if.h>
#include <stddef.h>

#define NFT_MAX_ZONES 8
#define NFT_MAX_IFS 8
#define NFT_MAX_SERVICES 8
#define NFT_MAX_FORWARDS 16
#define NFT_MAX_EXTRA 16
#define NFT_MAX_CHAINS 8
#define NFT_MAX_RULES 96
#define NFT_ERRLEN 512
#define NFT_RENDER_MAX 32768

struct nft_zone {
    char name[32];
    char role[16];              /* "wan", "lan", "guest", "mgmt", "custom" */
    char ifs[NFT_MAX_IFS][IF_NAMESIZE];
    size_t nifs;
    char services[NFT_MAX_SERVICES][16];
    size_t nservices;
    char forward_to[NFT_MAX_ZONES][32];
    size_t nforward_to;
    char isolate[NFT_MAX_ZONES][32];
    size_t nisolate;
    int masquerade;
};

struct nft_forward {
    char name[32];
    char proto[8];
    int listen_port;
    char to[64];
    int to_port;
    char zone[32];
    int enabled;                /* an operator row can be parked, not deleted */
};

struct nft_extra {
    char chain[16];
    char iface[IF_NAMESIZE];
    char proto[8];
    int dport;
    char action[16];
    char comment[64];
};

struct nft_model {
    char schema[24];
    char table[32];
    char family[8];
    char input_policy[8];
    char forward_policy[8];
    char nft_path[128];
    struct nft_zone zones[NFT_MAX_ZONES];
    size_t nzones;
    struct nft_forward forwards[NFT_MAX_FORWARDS];
    size_t nforwards;
    int dmz;                    /* catch-all dnat for one host, or none */
    char dmz_to[64];
    struct nft_extra extras[NFT_MAX_EXTRA];
    size_t nextras;
    int has_nat;
    /* Per-client byte counters for the statistics plane (ADR-0035 phase 2):
     * two dynamic sets the kernel keeps counters on, one per direction. The
     * kernel is the only writer; the reader (v5statsd) lists them through
     * nft -j. 0 = absent, which is what a model without the key means - then
     * no sets and no rules are rendered at all. */
    int meter;
    int meter_timeout_s;
    int meter_size;
    /* Linux nf_flow_table offload (optional): fast-paths established TCP/UDP
     * forwarded flows across bridge/uplink devices directly at ingress. */
    int flow_offload;
    int flow_offload_counter;
    int flow_offload_hw;
    char flow_devices[NFT_MAX_IFS][IF_NAMESIZE];
    size_t nflow_devices;
    char err[NFT_ERRLEN];
};

void nft_init(struct nft_model *m);
int nft_parse(struct nft_model *m, const char *text, size_t len, const char *origin);
int nft_parse_file(struct nft_model *m, const char *path);

/* Merge an operator overlay (schema v5.portmap.v1) into a parsed model.
 *
 * The overlay is runtime data, not image data: /data/v5/etc/portmap.json holds
 * what an operator asked for, and net.json says which hosts may receive it (a
 * forward may only name a host inside a zone of role "lan", never the gateway
 * itself). Every refusal is named in m->err. Returns 0, or -1 with the model
 * untouched beyond the entries already merged. */
int nft_parse_portmap(struct nft_model *m, const char *path, const char *net_path);
const struct nft_zone *nft_find_zone(const struct nft_model *m, const char *name);

/* Render the full ruleset ("table inet v5 { ... }"). Returns 0 or -1. */
int nft_render(const struct nft_model *m, char *out, size_t outsz);
/* Render only the statements (no table wrapper), used by the diff reader. */
int nft_render_body(const struct nft_model *m, char *out, size_t outsz);

/* --- parsed actual ruleset -------------------------------------------- */
struct nft_chain_actual {
    char name[32];
    char policy[16];
    char rules[NFT_MAX_RULES][192];
    size_t nrules;
};

struct nft_actual {
    int found;
    char family[16];
    char table[64];
    struct nft_chain_actual chains[NFT_MAX_CHAINS];
    size_t nchains;
};

/* Parse "nft list table ..." text into a normalized structure. */
int nft_actual_parse(const char *text, size_t len, struct nft_actual *out);

struct nft_diff {
    int converged;
    int table_missing;
    char chains_missing[8][32];
    size_t nchains_missing;
    char chains_extra[8][32];
    size_t nchains_extra;
    char rules_added[16][224];
    size_t nrules_added;
    char rules_missing[16][224];
    size_t nrules_missing;
    char policy_changed[8][96];
    size_t npolicy_changed;
};

/* Diff desired model against the parsed actual table. */
void nft_diff_model(const struct nft_model *m, const struct nft_actual *a, struct nft_diff *d);
int nft_diff_json(const struct nft_diff *d, char *out, size_t outsz);
int nft_model_json(const struct nft_model *m, char *out, size_t outsz);

#endif /* NFTMODEL_H */
