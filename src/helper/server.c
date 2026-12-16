#include "server.h"

#include <os/log.h>
#include <sys/mman.h>
#include <unistd.h>

#include "output.h"
#include "su1_proto.h"
#include "su1_shm.h"

static dispatch_queue_t g_queue;
static xpc_connection_t g_peer; // the plug-in instance being served
static su1_shm *g_shm;
static size_t g_shm_size;

static void send_info(const su1_info *info) {
    if (!g_peer) return;
    xpc_object_t msg = su1_info_encode(info);
    xpc_connection_send_message(g_peer, msg);
    xpc_release(msg);
}

static void replace_client(xpc_connection_t peer, su1_shm *shm, size_t size, bool run) {
    su1_output_attach(shm, run); // after this the old memory is unused
    if (g_shm) munmap(g_shm, g_shm_size);
    if (peer) xpc_retain(peer);
    if (g_peer) xpc_release(g_peer);
    g_peer = peer;
    g_shm = shm;
    g_shm_size = size;
}

static void on_hello(xpc_connection_t peer, xpc_object_t msg) {
    xpc_object_t handle = xpc_dictionary_get_value(msg, "shm");
    if (!handle || xpc_get_type(handle) != XPC_TYPE_SHMEM) return;
    void *mem = NULL;
    size_t size = xpc_shmem_map(handle, &mem);
    if (!size) return;
    if (!su1_shm_valid(mem, size)) {
        os_log_error(OS_LOG_DEFAULT, "su1: plug-in and helper versions differ");
        munmap(mem, size);
        return;
    }
    replace_client(peer, mem, size, xpc_dictionary_get_bool(msg, "run"));
    su1_info info;
    su1_output_info(&info);
    send_info(&info);
}

static void on_message(xpc_connection_t peer, xpc_object_t msg) {
    dispatch_assert_queue(g_queue);
    if (xpc_get_type(msg) != XPC_TYPE_DICTIONARY) { // the connection is gone
        if (peer == g_peer) replace_client(NULL, NULL, 0, false);
        return;
    }
    const uint64_t op = xpc_dictionary_get_uint64(msg, "op");
    if (op == SU1_OP_HELLO) on_hello(peer, msg);
    if (peer != g_peer) return;
    if (op == SU1_OP_RUN) su1_output_run(xpc_dictionary_get_bool(msg, "run"));
    if (op == SU1_OP_RATE) su1_output_set_rate(xpc_dictionary_get_double(msg, "rate"));
}

void su1_server_start(xpc_connection_t listener, dispatch_queue_t queue, void (*on_audio_reset)(void)) {
    g_queue = queue;
    su1_output_init(queue, send_info, on_audio_reset);
    xpc_connection_set_target_queue(listener, queue);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
      if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
      // Both sides run as _coreaudiod. Nobody else may feed the DAC through us.
      if (xpc_connection_get_euid(peer) != geteuid()) {
          xpc_connection_cancel(peer);
          return;
      }
      xpc_connection_set_target_queue(peer, queue);
      xpc_connection_set_event_handler(peer, ^(xpc_object_t msg) {
        on_message(peer, msg);
      });
      xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
}
