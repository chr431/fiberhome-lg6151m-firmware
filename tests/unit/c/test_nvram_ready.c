/* Host unit tests for V5 NVRAM/CCCI readiness shim. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L
#include "nvram_ready.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
static int checks;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

static struct nvram_ready_evidence all_pass(void)
{
    struct nvram_ready_evidence e;
    memset(&e, 0, sizeof e);
    e.nvram_data_view_present = 1;
    e.protect_data_view_present = 1;
    e.ccci_device_present = 1;
    e.image_existence_evidence = 1;
    e.ccci_rpcd_com_ready = 1;
    e.md1_state_available = 1;
    e.md1_state = 3; /* an observed pre-ready state; never claim state 4 */
    return e;
}

static void test_all_pass(void)
{
    struct nvram_ready_evidence e = all_pass();
    struct nvram_ready_decision d = nvram_ready_decide(&e);
    ok(d.allowed == 1 && d.reason == NVRAM_READY_ALLOWED, "all gates pass");
    ok(strcmp(nvram_ready_reason_name(NVRAM_READY_ALLOWED), "allowed") == 0,
       "reason name is stable");
}

static void test_each_gate(void)
{
    struct {
        size_t field;
        enum nvram_ready_reason reason;
        const char *name;
    } cases[] = {
        { offsetof(struct nvram_ready_evidence, nvram_data_view_present), NVRAM_READY_DENY_NVRAM_VIEW, "nvram view" },
        { offsetof(struct nvram_ready_evidence, protect_data_view_present), NVRAM_READY_DENY_PROTECT_VIEW, "protect view" },
        { offsetof(struct nvram_ready_evidence, ccci_device_present), NVRAM_READY_DENY_CCCI_DEVICE, "CCCI device" },
        { offsetof(struct nvram_ready_evidence, image_existence_evidence), NVRAM_READY_DENY_IMAGE_EVIDENCE, "image evidence" },
        { offsetof(struct nvram_ready_evidence, ccci_rpcd_com_ready), NVRAM_READY_DENY_RPCD, "RPC daemon" },
        { offsetof(struct nvram_ready_evidence, md1_state_available), NVRAM_READY_DENY_MD1_UNAVAILABLE, "md1 availability" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct nvram_ready_evidence e = all_pass();
        unsigned char *bytes = (unsigned char *)&e;
        struct nvram_ready_decision d;
        bytes[cases[i].field] = 0;
        d = nvram_ready_decide(&e);
        ok(d.allowed == 0 && d.reason == cases[i].reason, cases[i].name);
    }
    {
        struct nvram_ready_evidence e = all_pass();
        struct nvram_ready_decision d;
        e.md1_state = -1;
        d = nvram_ready_decide(&e);
        ok(d.allowed == 0 && d.reason == NVRAM_READY_DENY_MD1_UNAVAILABLE,
           "negative md1 while available is denied");
        e = all_pass();
        e.md1_state = 5;
        d = nvram_ready_decide(&e);
        ok(d.allowed == 0 && d.reason == NVRAM_READY_DENY_MD1_EXCEPTION,
           "observed md1 exception is denied");
        ok(nvram_ready_decide(NULL).allowed == 0, "null evidence is denied");
    }
}

static void test_no_auto_write(void)
{
    char path[] = "./v5-nvram-ready-XXXXXX";
    struct nvram_ready_evidence e = all_pass();
    int fd = mkstemp(path);
    ok(fd >= 0, "temporary marker path created");
    if (fd >= 0) {
        ok(close(fd) == 0, "temporary marker path closed");
    }
    ok(unlink(path) == 0, "temporary marker path made absent");
    ok(nvram_ready_emit_marker(path, &e, 0) == -1, "explicit flag absent refuses write");
    ok(access(path, F_OK) != 0, "no marker written without explicit flag");
    ok(nvram_ready_emit_marker(NULL, &e, 1) == -1, "null path refuses write");
}

static void test_gated_emit(void)
{
    char path[] = "./v5-nvram-ready-XXXXXX";
    struct nvram_ready_evidence e = all_pass();
    uint8_t byte = 0;
    int fd = mkstemp(path);
    ok(fd >= 0, "second temporary marker path created");
    if (fd >= 0) {
        ok(close(fd) == 0, "second temporary marker path closed");
    }
    ok(unlink(path) == 0, "second temporary marker path made absent");
    e.image_existence_evidence = 0;
    ok(nvram_ready_emit_marker(path, &e, 1) == -1, "failed gate refuses explicit write");
    ok(access(path, F_OK) != 0, "failed gate writes no marker");
    e = all_pass();
    ok(nvram_ready_emit_marker(path, &e, 1) == 0, "all gates plus flag emits marker");
    fd = open(path, O_RDONLY);
    ok(fd >= 0, "emitted marker is readable");
    if (fd >= 0) {
        ok(read(fd, &byte, 1) == 1 && byte == NVRAM_READY_MARKER_BYTE,
           "emitted marker is one ASCII one byte");
        ok(close(fd) == 0, "emitted marker closed");
    }
    ok(unlink(path) == 0, "temporary emitted marker removed");
}

static void test_pure_decision(void)
{
    struct nvram_ready_evidence e = all_pass();
    struct nvram_ready_evidence copy = e;
    (void)nvram_ready_decide(&e);
    ok(memcmp(&e, &copy, sizeof e) == 0, "decision does not mutate evidence");
}

int main(void)
{
    test_all_pass();
    test_each_gate();
    test_no_auto_write();
    test_gated_emit();
    test_pure_decision();
    printf("nvram_ready host tests: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
