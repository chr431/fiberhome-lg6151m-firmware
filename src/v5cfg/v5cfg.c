/* v5cfg - versioned configuration CLI (get/set/delete/show/validate/backup/restore). */
#define _GNU_SOURCE
#include "v5cfg.h"
#include "lg_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-f FILE] <command> [args]\n"
            "  show [--json]         print the data object\n"
            "  get KEY [--json]      print one dotted key\n"
            "  set KEY VALUE         set a value (JSON literal, else string)\n"
            "  delete KEY            remove a key\n"
            "  validate              parse and version check\n"
            "  backup                write FILE.bak.<epoch> (keeps 3)\n"
            "  restore               restore the newest valid backup\n"
            "  migrate               upgrade an older document to the current schema\n"
            "  version               print the schema version\n",
            argv0);
}

static void print_json_node(const struct lg_json *node, int force_json)
{
    if (node == NULL) {
        printf("null\n");
        return;
    }
    if (node->type == LG_JSON_STR && !force_json) {
        printf("%s\n", node->str == NULL ? "" : node->str);
        return;
    }
    {
        struct lg_buf b;
        lg_buf_init(&b);
        if (lg_json_serialize(node, &b) != 0) {
            printf("null\n");
        } else {
            printf("%s\n", lg_buf_cstr(&b));
        }
        lg_buf_free(&b);
    }
}

int main(int argc, char **argv)
{
    const char *file = "/data/v5/cfg/v5.json";
    const char *command = NULL;
    const char *args[4] = { NULL, NULL, NULL, NULL };
    int nargs = 0;
    int force_json = 0;
    char err[220];
    struct v5_cfg_doc doc;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--file") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "v5cfg: %s needs a path\n", argv[i]);
                return 2;
            }
            file = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            force_json = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("v5cfg 0.2.0 (schema %s version %d)\n", V5_CFG_SCHEMA, V5_CFG_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else if (command == NULL) {
            command = argv[i];
        } else if (nargs < 4) {
            args[nargs++] = argv[i];
        } else {
            fprintf(stderr, "v5cfg: too many arguments\n");
            return 2;
        }
    }
    if (command == NULL) {
        usage(argv[0]);
        return 2;
    }
    if (strcmp(command, "version") == 0) {
        printf("%s %d\n", V5_CFG_SCHEMA, V5_CFG_VERSION);
        return 0;
    }
    v5_cfg_init_doc(&doc);
    if (strcmp(command, "backup") == 0) {
        if (v5_cfg_backup(file, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5cfg: %s\n", err);
            v5_cfg_free_doc(&doc);
            return 1;
        }
        printf("OK backup\n");
        v5_cfg_free_doc(&doc);
        return 0;
    }
    if (strcmp(command, "restore") == 0) {
        if (v5_cfg_restore(file, err, sizeof(err)) != 0) {
            fprintf(stderr, "v5cfg: %s\n", err);
            v5_cfg_free_doc(&doc);
            return 1;
        }
        printf("OK restore\n");
        v5_cfg_free_doc(&doc);
        return 0;
    }
    {
        int loaded = v5_cfg_load(file, &doc, err, sizeof(err));
        if (loaded < 0) {
            fprintf(stderr, "v5cfg: %s\n", err);
            v5_cfg_free_doc(&doc);
            return 1;
        }
        if (strcmp(command, "show") == 0) {
            print_json_node(doc.data, force_json);
        } else if (strcmp(command, "get") == 0) {
            const struct lg_json *node;
            if (nargs < 1) {
                fprintf(stderr, "v5cfg: get needs a key\n");
                v5_cfg_free_doc(&doc);
                return 2;
            }
            node = v5_cfg_get_node(&doc, args[0]);
            if (node == NULL) {
                fprintf(stderr, "v5cfg: key not found: %s\n", args[0]);
                v5_cfg_free_doc(&doc);
                return 1;
            }
            print_json_node(node, force_json);
        } else if (strcmp(command, "set") == 0) {
            if (nargs < 2) {
                fprintf(stderr, "v5cfg: set needs KEY VALUE\n");
                v5_cfg_free_doc(&doc);
                return 2;
            }
            if (v5_cfg_set_text(&doc, args[0], args[1], err, sizeof(err)) != 0 ||
                v5_cfg_save(file, &doc, err, sizeof(err)) != 0) {
                fprintf(stderr, "v5cfg: %s\n", err);
                v5_cfg_free_doc(&doc);
                return 1;
            }
            printf("OK %s version=%llu\n", file, doc.version);
        } else if (strcmp(command, "delete") == 0) {
            if (nargs < 1) {
                fprintf(stderr, "v5cfg: delete needs a key\n");
                v5_cfg_free_doc(&doc);
                return 2;
            }
            if (v5_cfg_delete(&doc, args[0], err, sizeof(err)) != 0 ||
                v5_cfg_save(file, &doc, err, sizeof(err)) != 0) {
                fprintf(stderr, "v5cfg: %s\n", err);
                v5_cfg_free_doc(&doc);
                return 1;
            }
            printf("OK %s\n", file);
        } else if (strcmp(command, "validate") == 0) {
            if (v5_cfg_validate(&doc, err, sizeof(err)) != 0) {
                fprintf(stderr, "v5cfg: %s\n", err);
                v5_cfg_free_doc(&doc);
                return 1;
            }
            printf("OK %s version=%llu loaded=%s\n", V5_CFG_SCHEMA, doc.version,
                   loaded == 1 ? "true" : "false");
        } else if (strcmp(command, "migrate") == 0) {
            unsigned long long before = doc.version;
            if (doc.version == 0) {
                doc.version = V5_CFG_VERSION;
            }
            if (doc.version < V5_CFG_VERSION) {
                printf("OK migrate %llu -> %d\n", before, V5_CFG_VERSION);
                doc.version = V5_CFG_VERSION;
            }
            if (v5_cfg_save(file, &doc, err, sizeof(err)) != 0) {
                fprintf(stderr, "v5cfg: %s\n", err);
                v5_cfg_free_doc(&doc);
                return 1;
            }
            printf("OK %s version=%llu\n", file, doc.version);
        } else {
            fprintf(stderr, "v5cfg: unknown command %s\n", command);
            v5_cfg_free_doc(&doc);
            return 2;
        }
    }
    v5_cfg_free_doc(&doc);
    return 0;
}
