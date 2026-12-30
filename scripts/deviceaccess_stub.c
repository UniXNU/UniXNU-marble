/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal responder for com.apple.DeviceAccess.xpc while stock 24C101
 * deviceaccessd aborts inside SwiftData.ModelContainer.init on boot.
 * Keeps Preferences (BluetoothSettings) and audioaccessoryd from blocking
 * on a throttled crash loop or spinning on ENOENT lookups. */
#include <dispatch/dispatch.h>
#include <os/log.h>
#include <string.h>
#include <xpc/xpc.h>

extern xpc_connection_t da_xpc_listener(const char *, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static os_log_t logger;

static void handle_message(xpc_object_t message)
{
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
    const char *mtyp = xpc_dictionary_get_string(message, "mTyp");
    xpc_object_t reply = xpc_dictionary_create_reply(message);
    if (!reply) return;
    if (mtyp && (!strcmp(mtyp, "GADv") || !strcmp(mtyp, "GDvs"))) {
        xpc_object_t empty = xpc_array_create(NULL, 0);
        if (empty) {
            xpc_dictionary_set_value(reply, "devs", empty);
            xpc_release(empty);
        }
    }
    xpc_connection_t remote = xpc_dictionary_get_remote_connection(message);
    if (remote) xpc_connection_send_message(remote, reply);
    xpc_release(reply);
}

int main(void)
{
    logger = os_log_create("org.unixnu.marble", "deviceaccess-stub");
    dispatch_queue_t queue = dispatch_queue_create("org.unixnu.marble.deviceaccess", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = da_xpc_listener("com.apple.DeviceAccess.xpc", queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) {
        os_log_error(logger, "failed to create com.apple.DeviceAccess.xpc listener");
        return 1;
    }
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_target_queue(peer, queue);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
            handle_message(event);
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}
