/* The package check of ADR-0054 (the design's section 1), under the address
 * sanitizer.
 *
 * A package is judged on every run, and a refusal says what is wrong with it.
 * Two of the refusals from inside the directory's walk name an entry - and an
 * entry's name is memory the directory stream owns, which closedir frees.
 * glibc keeps a freed page mapped, so a name read after the close still reads
 * right there; musl gives the page back to the kernel, and the same read is
 * the box's runner dying on signal 11 (measured 2026-12-05). The sanitizer
 * makes every libc read freed memory as the fault it is.
 *
 * Usage: test-pluginpkg VENUE_DIR   (built with -fsanitize=address)
 */
#define _GNU_SOURCE
#include "pluginmanifest.h"
#include "pluginsandbox.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks = 0;
static int failures = 0;

static void check(int cond, const char *name, const char *detail)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL %s%s%s\n", name, detail != NULL && detail[0] != '\0' ? ": " : "",
               detail != NULL ? detail : "");
    }
}

static int put(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");

    if (f == NULL) {
        return -1;
    }
    if (len != 0 && fwrite(data, 1, len, f) != len) {
        (void)fclose(f);
        return -1;
    }
    return fclose(f);
}

/* dir/name in out, whole or not at all. */
static int under(char *out, size_t outsz, const char *dir, const char *name)
{
    int n = snprintf(out, outsz, "%s/%s", dir, name);

    return n < 0 || (size_t)n >= outsz ? -1 : 0;
}

/* A directory with nothing but plain files in it: emptied, then removed. */
static void remove_flat(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *ent;
    char path[PATH_MAX];

    if (d == NULL) {
        return;
    }
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (under(path, sizeof(path), dir, ent->d_name) == 0 && unlink(path) != 0) {
            (void)rmdir(path);
        }
    }
    (void)closedir(d);
    (void)rmdir(dir);
}

static const char MANIFEST[] =
    "{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"pkg\",\"name\":\"Package\",\"version\":\"1.0\","
    "\"entry\":\"main.lua\"}";
static const char LUA[] = "return nil\n";

/* The whole package, and nothing else. 0 when it stands. */
static int make_package(const char *dir)
{
    char path[PATH_MAX];

    remove_flat(dir);
    if (mkdir(dir, 0755) != 0) {
        return -1;
    }
    if (under(path, sizeof(path), dir, "plugin.json") != 0 ||
        put(path, MANIFEST, sizeof(MANIFEST) - 1) != 0) {
        return -1;
    }
    if (under(path, sizeof(path), dir, "main.lua") != 0) {
        return -1;
    }
    return put(path, LUA, sizeof(LUA) - 1);
}

static char g_venue[PATH_MAX];
static char g_dir[PATH_MAX];
static char g_err[256];
static struct plugin_manifest g_m;
static const char *const g_links[] = {"wan"};
static char g_big[PLUGIN_PKG_LUA_BYTES + PLUGIN_PKG_LUA_BYTES];   /* two Lua files' worth */

/* One check of the package as it stands: `want` is the whole reason, or - with
 * `tail` - what the reason ends in. */
static void refused(const char *name, const char *want, int tail)
{
    char got[256];
    int rc = plugin_package_check(g_dir, "pkg", g_links, 1, 0, &g_m, g_err, sizeof(g_err));

    snprintf(got, sizeof(got), "%s", g_err);
    check(rc != 0, name, "the package was taken");
    if (tail) {
        size_t wl = strlen(want), gl = strlen(got);

        check(gl >= wl && strcmp(got + (gl - wl), want) == 0, name, got);
    } else {
        check(strcmp(got, want) == 0, name, got);
    }
}

/* A Lua file of `bytes` bytes, made of a comment. */
static int lua_of(const char *dir, const char *file, size_t bytes)
{
    char path[PATH_MAX];

    if (under(path, sizeof(path), dir, file) != 0) {
        return -1;
    }
    memset(g_big, ' ', sizeof(g_big));
    g_big[0] = '-';
    g_big[1] = '-';
    g_big[bytes - 1] = '\n';
    return put(path, g_big, bytes);
}

int main(int argc, char **argv)
{
    char path[PATH_MAX], want[160];
    int rc;

    if (argc != 2 || snprintf(g_venue, sizeof(g_venue), "%s", argv[1]) >= (int)sizeof(g_venue) ||
        snprintf(g_dir, sizeof(g_dir), "%s/pkg", g_venue) >= (int)sizeof(g_dir)) {
        fprintf(stderr, "usage: test-pluginpkg VENUE_DIR\n");
        return 2;
    }
    memset(g_big, 0, sizeof(g_big));
    check(make_package(g_dir) == 0, "a whole package stands", strerror(errno));

    /* --- taken ---------------------------------------------------------------- */
    memset(&g_m, 0, sizeof(g_m));
    rc = plugin_package_check(g_dir, "pkg", g_links, 1, 0, &g_m, g_err, sizeof(g_err));
    check(rc == 0, "the whole package is taken", g_err);
    check(strcmp(g_m.version, "1.0") == 0, "and read: its version", g_m.version);
    check(strcmp(g_m.entry, "main.lua") == 0, "and read: its entry", g_m.entry);

    /* --- refused from inside the walk, the entry named ------------------------ */
    /* These are the two whose reason is built from the entry's own name. */
    (void)under(path, sizeof(path), g_dir, "notes.txt");
    check(put(path, "x", 1) == 0, "a file that is not part of a package is put", strerror(errno));
    refused("a file that is not part of a package", "notes.txt is not part of a package", 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    (void)under(path, sizeof(path), g_dir, ".hidden");
    check(put(path, "x", 1) == 0, "a hidden file is put", strerror(errno));
    refused("a hidden file is not part of a package", ".hidden is not part of a package", 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    (void)under(path, sizeof(path), g_dir, "sub");
    rc = mkdir(path, 0755);
    check(rc == 0, "a directory is put", strerror(errno));
    refused("a directory is not part of a package", "sub is not part of a package", 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    check(lua_of(g_dir, "big.lua", (size_t)PLUGIN_PKG_LUA_BYTES + 1) == 0, "an oversize Lua file is put",
          strerror(errno));
    snprintf(want, sizeof(want), "big.lua is over %d bytes", PLUGIN_PKG_LUA_BYTES);
    refused("a Lua file over its size", want, 0);

    /* --- the rest of the walk's rules ---------------------------------------- */
    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    for (int i = 1; i <= PLUGIN_PKG_LUA_MAX; i++) {
        snprintf(path, sizeof(path), "f%d.lua", i);
        check(lua_of(g_dir, path, 16) == 0, "one more Lua file is put", strerror(errno));
    }
    snprintf(want, sizeof(want), "the package has more than %d Lua files", PLUGIN_PKG_LUA_MAX);
    refused("one Lua file over the count", want, 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    check(lua_of(g_dir, "a.lua", PLUGIN_PKG_LUA_BYTES) == 0, "a Lua file is put", strerror(errno));
    check(lua_of(g_dir, "b.lua", PLUGIN_PKG_LUA_BYTES) == 0, "another is put", strerror(errno));
    check(lua_of(g_dir, "c.lua", PLUGIN_PKG_LUA_BYTES) == 0, "and another", strerror(errno));
    snprintf(want, sizeof(want), "the package is over %d bytes", PLUGIN_PKG_TOTAL_BYTES);
    refused("the package over its size", want, 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    memset(g_big, ' ', PLUGIN_MANIFEST_BYTES);
    g_big[0] = '/';
    g_big[1] = '*';
    g_big[PLUGIN_MANIFEST_BYTES - 2] = '*';
    g_big[PLUGIN_MANIFEST_BYTES - 1] = '/';
    (void)under(path, sizeof(path), g_dir, "plugin.json");
    check(put(path, g_big, (size_t)PLUGIN_MANIFEST_BYTES + 1) == 0, "an oversize manifest is put",
          strerror(errno));
    snprintf(want, sizeof(want), "plugin.json is over %d bytes", PLUGIN_MANIFEST_BYTES);
    refused("a manifest over its size", want, 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    (void)under(path, sizeof(path), g_dir, "link.lua");
    rc = symlink("main.lua", path);
    check(rc == 0, "a link is put", strerror(errno));
    snprintf(want, sizeof(want), "%s", "link.lua is a symlink; a package is files in place");
    refused("a link is refused, and named", want, 1);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    (void)under(path, sizeof(path), g_dir, "plugin.json");
    (void)unlink(path);
    refused("a package without its manifest", "plugin.json is missing", 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    (void)under(path, sizeof(path), g_dir, "main.lua");
    (void)unlink(path);
    refused("a package with no Lua file", "the package has no Lua file", 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    (void)under(path, sizeof(path), g_dir, "other.lua");
    check(put(path, LUA, sizeof(LUA) - 1) == 0, "a second Lua file is put", strerror(errno));
    static const char third[] =
        "{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"pkg\",\"name\":\"Package\","
        "\"version\":\"1.0\",\"entry\":\"third.lua\"}";
    (void)under(path, sizeof(path), g_dir, "plugin.json");
    check(put(path, third, sizeof(third) - 1) == 0,
          "a manifest naming an entry that is not there is put", strerror(errno));
    refused("an entry that is not in the package", "the entry third.lua is not in the package", 0);

    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    static const char other[] =
        "{\"schema\":\"v5.uplink.plugin.v1\",\"id\":\"other\",\"name\":\"Package\","
        "\"version\":\"1.0\",\"entry\":\"main.lua\"}";
    (void)under(path, sizeof(path), g_dir, "plugin.json");
    check(put(path, other, sizeof(other) - 1) == 0, "a manifest with another id is put",
          strerror(errno));
    rc = plugin_package_check(g_dir, "pkg", g_links, 1, 0, &g_m, g_err, sizeof(g_err));
    check(rc != 0, "a manifest with another id is refused", g_err);

    /* --- the directory itself -------------------------------------------------- */
    remove_flat(g_dir);
    (void)under(path, sizeof(path), g_venue, "file");
    check(put(path, "x", 1) == 0, "a plain file is put", strerror(errno));
    rc = plugin_package_check(path, "file", g_links, 1, 0, &g_m, g_err, sizeof(g_err));
    check(rc != 0, "a file is not a package", g_err);

    remove_flat(g_dir);
    check(make_package(g_dir) == 0, "the package is whole again", strerror(errno));
    (void)under(path, sizeof(path), g_venue, "link");
    (void)unlink(path);
    rc = symlink("pkg", path);
    check(rc == 0, "a link to it is put", strerror(errno));
    rc = plugin_package_check(path, "pkg", g_links, 1, 0, &g_m, g_err, sizeof(g_err));
    check(rc != 0 && strstr(g_err, "is a symlink; a package is a directory in place") != NULL,
          "a link is not a package, and says so", g_err);
    (void)unlink(path);

    (void)under(path, sizeof(path), g_venue, "nowhere");
    rc = plugin_package_check(path, "pkg", g_links, 1, 0, &g_m, g_err, sizeof(g_err));
    check(rc != 0 && strstr(g_err, "No such file or directory") != NULL,
          "a directory that is not there is refused, and says why", g_err);
    remove_flat(g_dir);

    printf("test_pluginpkg: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
