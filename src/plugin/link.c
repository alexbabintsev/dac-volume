#include "link.h"

#include <stdlib.h>
#include <string.h>

#define RETRY_NS (NSEC_PER_SEC / 2)

struct dv_link {
    dispatch_queue_t queue; // serialises everything below
    xpc_connection_t conn;
    xpc_object_t shm;
    dv_link_list_fn on_list;
    struct {
        bool run;
        char key[DV_TEXT];
    } slots[DV_MAX_DEVICES]; // repeated to a restarted helper
};

static xpc_connection_t connect_service(dispatch_queue_t queue) {
    return xpc_connection_create_mach_service(DV_SERVICE, queue, 0);
}

xpc_connection_t (*dv_link_connect)(dispatch_queue_t queue) = connect_service;

static void link_connect(dv_link *link);

static xpc_object_t message(dv_op op) {
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", op);
    return msg;
}

static void send_and_release(dv_link *link, xpc_object_t msg) {
    // Without a connection the message is dropped; the next hello makes up for it.
    if (link->conn) xpc_connection_send_message(link->conn, msg);
    xpc_release(msg);
}

static void send_run(dv_link *link, uint32_t slot) {
    xpc_object_t msg = message(DV_OP_RUN);
    xpc_dictionary_set_string(msg, "key", link->slots[slot].key);
    xpc_dictionary_set_uint64(msg, "slot", slot);
    xpc_dictionary_set_bool(msg, "run", link->slots[slot].run);
    send_and_release(link, msg);
}

static void send_hello(dv_link *link) {
    xpc_object_t msg = message(DV_OP_HELLO);
    xpc_dictionary_set_value(msg, "shm", link->shm);
    send_and_release(link, msg);
    for (uint32_t i = 0; i < DV_MAX_DEVICES; i++)
        if (link->slots[i].run) send_run(link, i);
}

static void on_event(dv_link *link, xpc_object_t event) {
    dispatch_assert_queue(link->queue);
    if (event == XPC_ERROR_CONNECTION_INTERRUPTED) {
        send_hello(link); // the helper died; launchd starts a new one for this message
    } else if (event == XPC_ERROR_CONNECTION_INVALID) {
        xpc_release(link->conn);
        link->conn = NULL;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RETRY_NS), link->queue, ^{
          link_connect(link);
        });
    } else if (xpc_get_type(event) == XPC_TYPE_DICTIONARY && xpc_dictionary_get_uint64(event, "op") == DV_OP_LIST) {
        dv_list list;
        if (dv_list_decode(event, &list)) link->on_list(&list);
    }
}

static void link_connect(dv_link *link) {
    link->conn = dv_link_connect(link->queue);
    xpc_connection_set_event_handler(link->conn, ^(xpc_object_t event) {
      on_event(link, event);
    });
    xpc_connection_resume(link->conn);
    send_hello(link);
}

dv_link *dv_link_open(dv_shm *slots, dv_link_list_fn on_list) {
    dv_link *link = calloc(1, sizeof *link);
    dispatch_queue_attr_t attr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    link->queue = dispatch_queue_create(DV_BUNDLE_ID ".link", attr);
    link->shm = xpc_shmem_create(slots, DV_MAX_DEVICES * sizeof *slots);
    link->on_list = on_list;
    dispatch_async(link->queue, ^{
      link_connect(link);
    });
    return link;
}

void dv_link_run(dv_link *link, uint32_t slot, const char *key, bool run) {
    char *copy = strdup(key);
    dispatch_async(link->queue, ^{
      link->slots[slot].run = run;
      strlcpy(link->slots[slot].key, copy, DV_TEXT);
      free(copy);
      send_run(link, slot);
    });
}

void dv_link_set_rate(dv_link *link, const char *key, double rate) {
    xpc_object_t msg = message(DV_OP_RATE);
    xpc_dictionary_set_string(msg, "key", key);
    xpc_dictionary_set_double(msg, "rate", rate);
    dispatch_async(link->queue, ^{
      send_and_release(link, msg);
    });
}
