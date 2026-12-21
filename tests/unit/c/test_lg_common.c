/* Host unit test for src/common/{lg_util,lg_json,lg_sink_v6}.
 * Exercises safety-critical helpers directly under -Werror (and ASan/UBSan in CI).
 */
#define _POSIX_C_SOURCE 200809L

#include "lg_json.h"
#include "lg_sink.h"
#include "lg_util.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks;
static int failures;

static void check(int cond, const char *name)
{
    checks++;
    if (!cond) {
        failures++;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

static void test_mem_find(void)
{
    const char buf[] = {'a', '\0', 'O', 'K', '\r', '\n'};
    const char *hit;

    check(lg_mem_find(NULL, 4, "OK") == NULL, "mem_find null hay");
    check(lg_mem_find(buf, sizeof buf, NULL) == NULL, "mem_find null needle");
    check(lg_mem_find(buf, sizeof buf, "") == NULL, "mem_find empty needle returns null");
    hit = lg_mem_find(buf, sizeof buf, "OK");
    check(hit == buf + 2, "mem_find past embedded nul");
    check(lg_mem_find(buf, 3, "OK") == NULL, "mem_find short buffer");
    check(lg_mem_find(buf, sizeof buf, "NO") == NULL, "mem_find absent");
}

static void test_parse_int(void)
{
    int v = 0;
    char hi[32];
    char lo[32];
    char over[32];

    (void)snprintf(hi, sizeof hi, "%d", INT_MAX);
    (void)snprintf(lo, sizeof lo, "%d", INT_MIN);
    (void)snprintf(over, sizeof over, "%lld", (long long)INT_MAX + 1LL);

    check(lg_parse_int("  42", 10, &v) == 0 && v == 42, "parse_int ws");
    check(lg_parse_int("-7", 10, &v) == 0 && v == -7, "parse_int neg");
    check(lg_parse_int(hi, 10, &v) == 0 && v == INT_MAX, "parse_int INT_MAX");
    check(lg_parse_int(lo, 10, &v) == 0 && v == INT_MIN, "parse_int INT_MIN");
    check(lg_parse_int("0x1f", 16, &v) == 0 && v == 31, "parse_int hex");
    check(lg_parse_int(over, 10, &v) != 0, "parse_int overflow");
    check(lg_parse_int("12x", 10, &v) != 0, "parse_int trailing");
    check(lg_parse_int("", 10, &v) != 0, "parse_int empty");
    check(lg_parse_int(NULL, 10, &v) != 0, "parse_int null");
    check(lg_parse_int("10", 1, &v) != 0, "parse_int bad base");

    check(lg_parse_int_prefix("  123ms", &v) == 0 && v == 123, "parse_int_prefix trailing");
    check(lg_parse_int_prefix("-5,1", &v) == 0 && v == -5, "parse_int_prefix neg");
    check(lg_parse_int_prefix(over, &v) != 0, "parse_int_prefix overflow");
    check(lg_parse_int_prefix("abc", &v) != 0, "parse_int_prefix no digits");
    check(lg_parse_int_prefix(NULL, &v) != 0, "parse_int_prefix null");
}

static void test_utf8_prefix(void)
{
    /* "a" (1) + "é" (2: C3 A9) + "中" (3: E4 B8 AD) + "😀" (4: F0 9F 98 80) */
    const char *s = "a\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80";

    check(lg_utf8_prefix(s, 0) == 0, "utf8_prefix 0");
    check(lg_utf8_prefix(s, 1) == 1, "utf8_prefix ascii");
    check(lg_utf8_prefix(s, 2) == 1, "utf8_prefix cuts 2B");
    check(lg_utf8_prefix(s, 3) == 3, "utf8_prefix keeps 2B");
    check(lg_utf8_prefix(s, 5) == 3, "utf8_prefix cuts 3B");
    check(lg_utf8_prefix(s, 6) == 6, "utf8_prefix keeps 3B");
    check(lg_utf8_prefix(s, 9) == 6, "utf8_prefix cuts 4B");
    check(lg_utf8_prefix(s, 10) == 10, "utf8_prefix keeps 4B");
    check(lg_utf8_prefix("\x80" "abc", 4) == 0, "utf8_prefix invalid lead");
}

static void test_json_buf_and_obj(void)
{
    struct lg_buf b;
    struct lg_json *obj;
    char key[16];
    char err[64];
    int i;

    lg_buf_init(&b);
    check(lg_buf_put_json_string(&b, "a\"b\\c\td\ne\x01") == 0, "buf put json string");
    check(strcmp(lg_buf_cstr(&b), "\"a\\\"b\\\\c\\td\\ne\\u0001\"") == 0,
          "buf json escape exact");
    lg_buf_free(&b);

    obj = lg_json_new_obj();
    check(obj != NULL, "json_new_obj");
    if (obj != NULL) {
        for (i = 0; i < 40; i++) {
            (void)snprintf(key, sizeof key, "k%d", i);
            check(lg_json_obj_set(obj, key, lg_json_new_int(i)) == 0, "json_obj_set grow");
        }
        check(lg_json_len(obj) == 40, "json len 40");
        check(lg_json_get_int(obj, "k0", -1) == 0, "json k0");
        check(lg_json_get_int(obj, "k39", -1) == 39, "json k39");
        check(lg_json_obj_set(obj, "k5", lg_json_new_int(999)) == 0, "json overwrite");
        check(lg_json_get_int(obj, "k5", -1) == 999, "json k5 overwritten");
        check(lg_json_len(obj) == 40, "json len unchanged after overwrite");
        lg_json_free(obj);
    }

    check(lg_json_parse("{\"a\":", err, sizeof err) == NULL, "json parse truncated fails");
}

static void test_sink_v6(void)
{
    char tmpl[] = "/tmp/lg_common_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    lg_sink_t sink;
    char state_path[256];
    char buf[1024];
    size_t out_len = 0;
    const char *keys[65];
    const char *vals[65];
    char keybuf[65][16];
    int i;

    check(dir != NULL, "mkdtemp");
    if (dir == NULL) {
        return;
    }
    check(lg_sink_init(&sink, NULL, NULL, dir, "ut") == 0, "sink_init");
    check(lg_sink_state_push(&sink, "mode", "line1\nline2\rline3", 0) == 0,
          "sink_state_push sanitize");
    (void)snprintf(state_path, sizeof state_path, "%s/ut.state", dir);
    check(lg_read_file(state_path, buf, sizeof buf - 1, &out_len) == 0, "read state");
    buf[out_len] = '\0';
    check(strstr(buf, "mode=line1 line2 line3\n") != NULL, "sink sanitized newlines");

    for (i = 0; i < 65; i++) {
        (void)snprintf(keybuf[i], sizeof keybuf[i], "f%d", i);
        keys[i] = keybuf[i];
        vals[i] = "v";
    }
    errno = 0;
    check(lg_sink_state_push_many(&sink, keys, vals, 65, 0) == -1 && errno == ENOSPC,
          "sink_state_push_many ENOSPC past LG_MAX_FACTS");

    (void)unlink(state_path);
    {
        char lock_path[272];
        (void)snprintf(lock_path, sizeof lock_path, "%s.lock", state_path);
        (void)unlink(lock_path);
    }
    (void)rmdir(dir);
}

int main(void)
{
    test_mem_find();
    test_parse_int();
    test_utf8_prefix();
    test_json_buf_and_obj();
    test_sink_v6();
    printf("test_lg_common: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
