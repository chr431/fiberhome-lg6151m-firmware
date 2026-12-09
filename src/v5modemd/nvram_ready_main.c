/* CLI for the V5-owned NVRAM/CCCI readiness shim.
 *
 * Original code, MIT. Default operation is read-only: it reports a decision
 * from evidence supplied as explicit flags and writes nothing. Only the
 * combined --emit-marker PATH --allow-write action can write one byte.
 */
#include "nvram_ready.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct cli_config {
    struct nvram_ready_evidence evidence;
    const char *emit_path;
    int allow_write;
    int check_only;
};

static void usage(const char *prog)
{
    printf("usage: %s [evidence flags] [--check | --emit-marker PATH --allow-write]\n"
           "\n"
           "Evidence flags (all omitted = false; md1 omitted = unavailable):\n"
           "  --nvram-view-present --protect-view-present --ccci-device-present\n"
           "  --image-evidence --rpcd-ready --md1-state N\n"
           "  --check                 print the decision and exit (default)\n"
           "  --emit-marker PATH      explicit caller-selected output path\n"
           "  --allow-write           required second confirmation for emit\n"
           "\n"
           "No default marker path is used. No MIPC traffic is sent and no\n"
           "md1:4 or data-call state is claimed.\n", prog);
}

static int parse_nonnegative_int(const char *text, int *out)
{
    char *end = NULL;
    long value;

    if (text == NULL || text[0] == '\0') {
        return -1;
    }
    errno = 0;
    value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < 0 || value > 999) {
        return -1;
    }
    *out = (int)value;
    return 0;
}

static int parse_args(int argc, char **argv, struct cli_config *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->check_only = 1;
    cfg->evidence.md1_state = -1;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--nvram-view-present") == 0) {
            cfg->evidence.nvram_data_view_present = 1;
        } else if (strcmp(arg, "--protect-view-present") == 0) {
            cfg->evidence.protect_data_view_present = 1;
        } else if (strcmp(arg, "--ccci-device-present") == 0) {
            cfg->evidence.ccci_device_present = 1;
        } else if (strcmp(arg, "--image-evidence") == 0) {
            cfg->evidence.image_existence_evidence = 1;
        } else if (strcmp(arg, "--rpcd-ready") == 0) {
            cfg->evidence.ccci_rpcd_com_ready = 1;
        } else if (strcmp(arg, "--md1-state") == 0 && i + 1 < argc) {
            if (parse_nonnegative_int(argv[++i], &cfg->evidence.md1_state) != 0) {
                fprintf(stderr, "nvram_ready: invalid --md1-state\n");
                return -1;
            }
            cfg->evidence.md1_state_available = 1;
        } else if (strcmp(arg, "--check") == 0) {
            cfg->check_only = 1;
        } else if (strcmp(arg, "--emit-marker") == 0 && i + 1 < argc) {
            cfg->emit_path = argv[++i];
            cfg->check_only = 0;
        } else if (strcmp(arg, "--allow-write") == 0) {
            cfg->allow_write = 1;
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            usage(argv[0]);
            return 1;
        } else {
            fprintf(stderr, "nvram_ready: unknown or incomplete argument: %s\n", arg);
            return -1;
        }
    }
    if (!cfg->check_only && (cfg->emit_path == NULL || cfg->emit_path[0] == '\0')) {
        fprintf(stderr, "nvram_ready: --emit-marker requires a caller-selected PATH\n");
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct cli_config cfg;
    struct nvram_ready_decision decision;
    int rc;

    rc = parse_args(argc, argv, &cfg);
    if (rc != 0) {
        return rc > 0 ? 0 : 2;
    }
    decision = nvram_ready_decide(&cfg.evidence);
    printf("allowed=%d reason=%s md1_available=%d md1_state=%d\n",
           decision.allowed, nvram_ready_reason_name(decision.reason),
           cfg.evidence.md1_state_available != 0, cfg.evidence.md1_state);
    if (cfg.check_only) {
        return decision.allowed ? 0 : 3;
    }
    if (!cfg.allow_write) {
        fprintf(stderr, "nvram_ready: refusing emit without --allow-write\n");
        return 4;
    }
    if (nvram_ready_emit_marker(cfg.emit_path, &cfg.evidence, cfg.allow_write) != 0) {
        fprintf(stderr, "nvram_ready: refused marker emit (all gates must pass)\n");
        return 4;
    }
    puts("marker=emitted bytes=1");
    return 0;
}
