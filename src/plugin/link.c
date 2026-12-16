#include "link.h"

#include <stdlib.h>

#define RETRY_NS (NSEC_PER_SEC / 2)

struct su1_link {
    dispatch_queue_t queue; // serialises everything below
    xpc_connection_t conn;
    xpc_object_t shm;
    su1_link_info_fn on_info;
    bool run;
};

static xpc_connection_t connect_service(dispatch_queue_t queue) {
    return xpc_connection_create_mach_service(SU1_SERVICE, queue, 0);
}

xpc_connection_t (*su1_link_connect)(dispatch_queue_t queue) = connect_service;

static void link_connect(su1_link *link);

static void send_hello(su1_link *link) {
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", SU1_OP_HELLO);
    xpc_dictionary_set_value(msg, "shm", link->shm);
    xpc_dictionary_set_bool(msg, "run", link->run);
    xpc_connection_send_message(link->conn, msg);
    xpc_release(msg);
}

static void on_event(su1_link *link, xpc_object_t event) {
    dispatch_assert_queue(link->queue);
    if (event == XPC_ERROR_CONNECTION_INTERRUPTED) {
        send_hello(link); // the helper died; launchd starts a new one for this message
    } else if (event == XPC_ERROR_CONNECTION_INVALID) {
        xpc_release(link->conn);
        link->conn = NULL;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RETRY_NS), link->queue, ^{
          link_connect(link);
        });
    } else if (xpc_get_type(event) == XPC_TYPE_DICTIONARY && xpc_dictionary_get_uint64(event, "op") == SU1_OP_INFO) {
        su1_info info;
        if (su1_info_decode(event, &info)) link->on_info(&info);
    }
}

static void link_connect(su1_link *link) {
    link->conn = su1_link_connect(link->queue);
    xpc_connection_set_event_handler(link->conn, ^(xpc_object_t event) {
      on_event(link, event);
    });
    xpc_connection_resume(link->conn);
    send_hello(link);
}

su1_link *su1_link_open(su1_shm *shm, su1_link_info_fn on_info) {
    su1_link *link = calloc(1, sizeof *link);
    dispatch_queue_attr_t attr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    link->queue = dispatch_queue_create(SU1_BUNDLE_ID ".link", attr);
    link->shm = xpc_shmem_create(shm, sizeof *shm);
    link->on_info = on_info;
    dispatch_async(link->queue, ^{
      link_connect(link);
    });
    return link;
}

static void send_async(su1_link *link, xpc_object_t msg) {
    dispatch_async(link->queue, ^{
      if (xpc_dictionary_get_uint64(msg, "op") == SU1_OP_RUN) link->run = xpc_dictionary_get_bool(msg, "run");
      // Without a connection the message is dropped; hello carries `run` later.
      if (link->conn) xpc_connection_send_message(link->conn, msg);
      xpc_release(msg);
    });
}

void su1_link_run(su1_link *link, bool run) {
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", SU1_OP_RUN);
    xpc_dictionary_set_bool(msg, "run", run);
    send_async(link, msg);
}

void su1_link_set_rate(su1_link *link, double rate) {
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", SU1_OP_RATE);
    xpc_dictionary_set_double(msg, "rate", rate);
    send_async(link, msg);
}
