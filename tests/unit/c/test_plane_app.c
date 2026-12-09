/* The ADR-0024 acceptance application: an OpenWrt-style ubus application.
 *
 * It uses what an OpenWrt package would use - libubox's uloop event loop and
 * libubus object registration - publishes one method, answers a call, and
 * exits after a bounded run so the harness owns the clock.
 *
 * Not a V5 service: no state.json, no health facts, no config. This is the
 * instrument that proves the compatibility plane can carry an application at
 * all (checklist row 74); the first real application is admitted under
 * ADR-0024's five rules.
 */
#include <libubox/uloop.h>
#include <libubus.h>
#include <stdio.h>
#include <stdlib.h>

static struct ubus_context *ctx;
static struct blob_buf b;

static int handle_ping(struct ubus_context *c, struct ubus_object *obj,
                       struct ubus_request_data *req, const char *method,
                       struct blob_attr *msg)
{
    (void)obj;
    (void)method;
    (void)msg;
    blob_buf_init(&b, 0);
    blobmsg_add_string(&b, "answer", "pong");
    ubus_send_reply(c, req, b.head);
    return 0;
}

static const struct ubus_method methods[] = {
    UBUS_METHOD_NOARG("ping", handle_ping),
};

static struct ubus_object_type type = UBUS_OBJECT_TYPE("plane.test", methods);
static struct ubus_object obj = {
    .name = "plane.test",
    .type = &type,
    .methods = methods,
    .n_methods = 1,
};

int main(void)
{
    const char *sock = getenv("UBUS_SOCKET");

    uloop_init();
    ctx = ubus_connect(sock);
    if (!ctx) {
        fprintf(stderr, "plane_app: connect failed (sock=%s)\n",
                sock ? sock : "(default)");
        return 2;
    }
    ubus_add_uloop(ctx);
    if (ubus_add_object(ctx, &obj)) {
        fprintf(stderr, "plane_app: add object failed\n");
        return 3;
    }
    fprintf(stderr, "plane_app: published plane.test\n");
    uloop_run_timeout(3000);
    ubus_free(ctx);
    uloop_done();
    return 0;
}
