/* v5cfg - versioned JSON configuration core. */
#define _GNU_SOURCE
#include "v5cfg.h"
#include "lg_util.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CFG_MAX_BYTES 262144
#define CFG_BACKUPS 3
#define CFG_MAX_SEGMENTS 8

static void set_err(char *err, size_t errsz, const char *msg)
{
    if (err != NULL && errsz > 0) {
        snprintf(err, errsz, "%.200s", msg == NULL ? "" : msg);
    }
}

void v5_cfg_init_doc(struct v5_cfg_doc *doc)
{
    if (doc == NULL) {
        return;
    }
    memset(doc, 0, sizeof(*doc));
    doc->version = V5_CFG_VERSION;
    doc->data = lg_json_new_obj();
}

void v5_cfg_free_doc(struct v5_cfg_doc *doc)
{
    if (doc == NULL) {
        return;
    }
    lg_json_free(doc->data);
    doc->data = NULL;
}

static int read_whole(const char *path, char **out)
{
    FILE *fp = fopen(path, "rb");
    long size;
    char *buf;

    if (fp == NULL) {
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    size = ftell(fp);
    if (size < 0 || size > CFG_MAX_BYTES) {
        fclose(fp);
        errno = EFBIG;
        return -1;
    }
    rewind(fp);
    buf = malloc((size_t)size + 1);
    if (buf == NULL) {
        fclose(fp);
        return -1;
    }
    if (size > 0 && fread(buf, 1, (size_t)size, fp) != (size_t)size) {
        free(buf);
        fclose(fp);
        return -1;
    }
    buf[size] = '\0';
    fclose(fp);
    *out = buf;
    return 0;
}

int v5_cfg_load(const char *path, struct v5_cfg_doc *doc, char *err, size_t errsz)
{
    char *body = NULL;
    struct lg_json *root;
    char jerr[128];
    const struct lg_json *data;
    const char *schema;

    if (doc == NULL || path == NULL) {
        return -1;
    }
    v5_cfg_init_doc(doc);
    if (read_whole(path, &body) != 0) {
        if (errno == ENOENT) {
            return 0; /* absent: a new, empty document */
        }
        set_err(err, errsz, "cannot read configuration file");
        return -1;
    }
    root = lg_json_parse(body, jerr, sizeof(jerr));
    free(body);
    if (root == NULL || root->type != LG_JSON_OBJ) {
        lg_json_free(root);
        set_err(err, errsz, "invalid JSON in configuration file");
        return -1;
    }
    schema = lg_json_get_str(root, "schema", "");
    data = lg_json_obj_get(root, "data");
    if (strcmp(schema, V5_CFG_SCHEMA) == 0) {
        struct lg_buf b;
        struct lg_json *copy;
        char cerr[96];
        if (data == NULL || data->type != LG_JSON_OBJ) {
            lg_json_free(root);
            set_err(err, errsz, "envelope has no data object");
            return -1;
        }
        lg_buf_init(&b);
        if (lg_json_serialize(data, &b) != 0) {
            lg_buf_free(&b);
            lg_json_free(root);
            set_err(err, errsz, "cannot copy data object");
            return -1;
        }
        copy = lg_json_parse(lg_buf_cstr(&b), cerr, sizeof(cerr));
        lg_buf_free(&b);
        if (copy == NULL || copy->type != LG_JSON_OBJ) {
            lg_json_free(copy);
            lg_json_free(root);
            set_err(err, errsz, "cannot copy data object");
            return -1;
        }
        doc->version = (unsigned long long)lg_json_get_int(root, "version", 0);
        {
            const char *stamp = lg_json_get_str(root, "updated_at", "");
            snprintf(doc->updated_at, sizeof(doc->updated_at), "%.31s", stamp);
        }
        lg_json_free(doc->data);
        doc->data = copy;
        lg_json_free(root);
        if (doc->version == 0) {
            doc->version = V5_CFG_VERSION; /* migrated legacy envelope */
        }
        return 1;
    }
    /* Legacy bare object: it is the data; migrate to the current version. */
    doc->version = 0;
    lg_json_free(doc->data);
    doc->data = root;
    return 1;
}

int v5_cfg_save(const char *path, struct v5_cfg_doc *doc, char *err, size_t errsz)
{
    struct lg_buf b;
    char dir[512];
    const char *slash;
    int rc;

    if (doc == NULL || path == NULL || doc->data == NULL) {
        set_err(err, errsz, "empty document");
        return -1;
    }
    slash = strrchr(path, '/');
    if (slash != NULL && slash != path) {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof(dir)) {
            set_err(err, errsz, "configuration path too long");
            return -1;
        }
        memcpy(dir, path, n);
        dir[n] = '\0';
        if (lg_mkdir_p(dir, 0755) != 0) {
            set_err(err, errsz, "cannot create configuration directory");
            return -1;
        }
    }
    (void)v5_cfg_backup(path, NULL, 0);
    doc->version = doc->version == 0 ? V5_CFG_VERSION : doc->version;
    lg_iso8601(doc->updated_at, sizeof(doc->updated_at));
    lg_buf_init(&b);
    if (lg_buf_putf(&b, "{\"schema\":\"%s\",\"version\":%llu,\"updated_at\":\"%s\",\"data\":",
                    V5_CFG_SCHEMA, doc->version, doc->updated_at) != 0 ||
        lg_json_serialize(doc->data, &b) != 0 ||
        lg_buf_puts(&b, "}\n") != 0) {
        lg_buf_free(&b);
        set_err(err, errsz, "cannot serialize configuration");
        return -1;
    }
    rc = lg_atomic_write_path(path, lg_buf_cstr(&b), b.len);
    lg_buf_free(&b);
    if (rc != 0) {
        set_err(err, errsz, "cannot write configuration atomically");
    }
    return rc;
}

static unsigned long long backup_stamp(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL) {
        return 0;
    }
    return strtoull(dot + 1, NULL, 10);
}

static int backup_cmp(const void *a, const void *b)
{
    unsigned long long va = backup_stamp((const char *)a);
    unsigned long long vb = backup_stamp((const char *)b);
    if (va < vb) {
        return -1;
    }
    return va > vb ? 1 : 0;
}

static int split_dir_base(const char *path, char *dir, size_t dirsz, char *base, size_t basesz)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL) {
        snprintf(dir, dirsz, ".");
        snprintf(base, basesz, "%s", path);
        return 0;
    }
    {
        size_t n = (size_t)(slash - path);
        if (n >= dirsz || strlen(slash + 1) >= basesz) {
            return -1;
        }
        memcpy(dir, path, n);
        dir[n] = '\0';
        snprintf(base, basesz, "%s", slash + 1);
    }
    return 0;
}

static int list_backups(const char *path, char names[][512], int max)
{
    char dir[512];
    char base[256];
    char prefix[288];
    DIR *d;
    struct dirent *ent;
    int count = 0;

    if (split_dir_base(path, dir, sizeof(dir), base, sizeof(base)) != 0) {
        return 0;
    }
    snprintf(prefix, sizeof(prefix), "%s.bak.", base);
    d = opendir(dir);
    if (d == NULL) {
        return 0;
    }
    while ((ent = readdir(d)) != NULL && count < max) {
        if (strncmp(ent->d_name, prefix, strlen(prefix)) != 0) {
            continue;
        }
        snprintf(names[count], 512, "%s", ent->d_name);
        count++;
    }
    (void)closedir(d);
    qsort(names, (size_t)count, 512, backup_cmp);
    return count;
}

int v5_cfg_backup(const char *path, char *err, size_t errsz)
{
    char names[16][512];
    char dir[512];
    char base[256];
    char dst[800];
    char *body = NULL;
    int count;

    if (path == NULL || access(path, R_OK) != 0) {
        return 0; /* nothing to back up */
    }
    if (split_dir_base(path, dir, sizeof(dir), base, sizeof(base)) != 0) {
        return -1;
    }
    if (read_whole(path, &body) != 0) {
        return -1;
    }
    snprintf(dst, sizeof(dst), "%s/%s.bak.%llu", dir, base, lg_now_ms());
    if (lg_atomic_write_path(dst, body, strlen(body)) != 0) {
        free(body);
        set_err(err, errsz, "cannot write configuration backup");
        return -1;
    }
    free(body);
    count = list_backups(path, names, 16);
    for (int i = 0; i < count - CFG_BACKUPS; i++) {
        char victim[800];
        snprintf(victim, sizeof(victim), "%.400s/%.300s", dir, names[i]);
        (void)unlink(victim);
    }
    return 0;
}

/* Preserve the file being replaced by a restore, under a name that restore
 * never selects. Keeping it out of the .bak rotation makes restore repeatable
 * instead of bouncing between two historical states. */
static int preserve_pre_restore(const char *path)
{
    char *body = NULL;
    char keep[800];
    char dir[512];
    char base[256];
    int rc;

    if (read_whole(path, &body) != 0) {
        return 0; /* nothing readable to preserve */
    }
    if (split_dir_base(path, dir, sizeof(dir), base, sizeof(base)) != 0) {
        free(body);
        return -1;
    }
    snprintf(keep, sizeof(keep), "%.400s/%.300s.pre-restore", dir, base);
    rc = lg_atomic_write_path(keep, body, strlen(body));
    free(body);
    return rc;
}

int v5_cfg_restore(const char *path, char *err, size_t errsz)
{
    char names[16][512];
    char dir[512];
    char base[256];
    int count;

    if (path == NULL || split_dir_base(path, dir, sizeof(dir), base, sizeof(base)) != 0) {
        set_err(err, errsz, "configuration path invalid");
        return -1;
    }
    (void)base;
    count = list_backups(path, names, 16);
    for (int i = count - 1; i >= 0; i--) {
        char candidate[800];
        char *body = NULL;
        struct lg_json *root;
        char jerr[96];

        snprintf(candidate, sizeof(candidate), "%.400s/%.300s", dir, names[i]);
        if (read_whole(candidate, &body) != 0) {
            continue;
        }
        root = lg_json_parse(body, jerr, sizeof(jerr));
        if (root == NULL) {
            free(body);
            continue;
        }
        lg_json_free(root);
        (void)preserve_pre_restore(path);
        if (lg_atomic_write_path(path, body, strlen(body)) != 0) {
            free(body);
            set_err(err, errsz, "restore: cannot write the restored file");
            return -1;
        }
        free(body);
        return 0;
    }
    set_err(err, errsz, "restore: no valid backup exists");
    return -1;
}

const struct lg_json *v5_cfg_get_node(const struct v5_cfg_doc *doc, const char *dotted)
{
    if (doc == NULL || doc->data == NULL || dotted == NULL) {
        return NULL;
    }
    if (dotted[0] == '\0') {
        return doc->data;
    }
    return lg_json_obj_get_path(doc->data, dotted);
}

static int split_path(const char *dotted, char seg[][96], int max, int *count)
{
    int n = 0;
    const char *p = dotted;

    while (p != NULL && *p != '\0') {
        const char *dot = strchr(p, '.');
        size_t len = dot == NULL ? strlen(p) : (size_t)(dot - p);
        if (len == 0 || len >= 96 || n >= max) {
            return -1;
        }
        memcpy(seg[n], p, len);
        seg[n][len] = '\0';
        n++;
        p = dot == NULL ? NULL : dot + 1;
    }
    *count = n;
    return n > 0 ? 0 : -1;
}

int v5_cfg_delete(struct v5_cfg_doc *doc, const char *dotted, char *err, size_t errsz)
{
    char seg[CFG_MAX_SEGMENTS][96];
    int n = 0;
    struct lg_json *cur;

    if (doc == NULL || doc->data == NULL || dotted == NULL ||
        split_path(dotted, seg, CFG_MAX_SEGMENTS, &n) != 0) {
        set_err(err, errsz, "invalid configuration key");
        return -1;
    }
    cur = doc->data;
    for (int i = 0; i < n - 1; i++) {
        const struct lg_json *child = lg_json_obj_get(cur, seg[i]);
        if (child == NULL || child->type != LG_JSON_OBJ) {
            set_err(err, errsz, "configuration key does not exist");
            return -1;
        }
        cur = (struct lg_json *)child;
    }
    if (lg_json_obj_del(cur, seg[n - 1]) != 0) {
        set_err(err, errsz, "configuration key does not exist");
        return -1;
    }
    return 0;
}

static struct lg_json *json_from_text(const char *value)
{
    struct lg_json *parsed;
    char err[64];

    parsed = lg_json_parse(value, err, sizeof(err));
    if (parsed != NULL) {
        return parsed;
    }
    return lg_json_new_str(value);
}

int v5_cfg_set_text(struct v5_cfg_doc *doc, const char *dotted, const char *value,
                    char *err, size_t errsz)
{
    char seg[CFG_MAX_SEGMENTS][96];
    int n = 0;
    struct lg_json *cur;

    if (doc == NULL || doc->data == NULL || dotted == NULL || value == NULL ||
        split_path(dotted, seg, CFG_MAX_SEGMENTS, &n) != 0) {
        set_err(err, errsz, "invalid configuration key");
        return -1;
    }
    cur = doc->data;
    for (int i = 0; i < n - 1; i++) {
        const struct lg_json *child = lg_json_obj_get(cur, seg[i]);
        if (child == NULL || child->type != LG_JSON_OBJ) {
            struct lg_json *created = lg_json_new_obj();
            if (created == NULL || lg_json_obj_set(cur, seg[i], created) != 0) {
                lg_json_free(created);
                set_err(err, errsz, "cannot create configuration object");
                return -1;
            }
            child = created;
        }
        cur = (struct lg_json *)child;
    }
    {
        struct lg_json *node = json_from_text(value);
        if (node == NULL) {
            set_err(err, errsz, "cannot encode configuration value");
            return -1;
        }
        if (lg_json_obj_set(cur, seg[n - 1], node) != 0) {
            lg_json_free(node);
            set_err(err, errsz, "cannot store configuration value");
            return -1;
        }
    }
    return 0;
}

int v5_cfg_validate(const struct v5_cfg_doc *doc, char *err, size_t errsz)
{
    if (doc == NULL || doc->data == NULL || doc->data->type != LG_JSON_OBJ) {
        set_err(err, errsz, "configuration data is not an object");
        return -1;
    }
    if (doc->version > V5_CFG_VERSION) {
        set_err(err, errsz, "configuration version is newer than this binary");
        return -1;
    }
    return 0;
}
