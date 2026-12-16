#include "server.h"

#include <os/log.h>
#include <sys/mman.h>
#include <unistd.h>

#include "dv_proto.h"
#include "dv_shm.h"
#include "output.h"

static dispatch_queue_t g_queue;
static xpc_connection_t g_peer; // the plug-in instance being served
static dv_shm *g_slots;         // DV_MAX_DEVICES of them
static size_t g_size;

static void send_list(const dv_list *list) {
    if (!g_peer) return;
    xpc_object_t msg = dv_list_encode(list);
    xpc_connection_send_message(g_peer, msg);
    xpc_release(msg);
}

static void replace_client(xpc_connection_t peer, dv_shm *slots, size_t size) {
    dv_output_stop_all(); // after this the old memory is unused
    if (g_slots) munmap(g_slots, g_size);
    if (peer) xpc_retain(peer);
    if (g_peer) xpc_release(g_peer);
    g_peer = peer;
    g_slots = slots;
    g_size = size;
}

static bool valid_slots(const dv_shm *slots, size_t size) {
    if (size < DV_MAX_DEVICES * sizeof *slots) return false;
    for (int i = 0; i < DV_MAX_DEVICES; i++)
        if (!dv_shm_valid(&slots[i], sizeof *slots)) return false;
    return true;
}

static void on_hello(xpc_connection_t peer, xpc_object_t msg) {
    xpc_object_t handle = xpc_dictionary_get_value(msg, "shm");
    if (!handle || xpc_get_type(handle) != XPC_TYPE_SHMEM) return;
    void *mem = NULL;
    size_t size = xpc_shmem_map(handle, &mem);
    if (!size) return;
    if (!valid_slots(mem, size)) {
        os_log_error(OS_LOG_DEFAULT, "dac-volume: plug-in and helper versions differ");
        munmap(mem, size);
        return;
    }
    replace_client(peer, mem, size);
    dv_list list;
    if (dv_output_list(&list)) send_list(&list); // otherwise it follows as soon as it is known
}

static void on_message(xpc_connection_t peer, xpc_object_t msg) {
    dispatch_assert_queue(g_queue);
    if (xpc_get_type(msg) != XPC_TYPE_DICTIONARY) { // the connection is gone
        if (peer == g_peer) replace_client(NULL, NULL, 0);
        return;
    }
    const uint64_t op = xpc_dictionary_get_uint64(msg, "op");
    if (op == DV_OP_HELLO) on_hello(peer, msg);
    const char *key = xpc_dictionary_get_string(msg, "key");
    if (peer != g_peer || !key) return;
    const uint64_t slot = xpc_dictionary_get_uint64(msg, "slot");
    if (op == DV_OP_RUN && slot < DV_MAX_DEVICES)
        dv_output_run(key, xpc_dictionary_get_bool(msg, "run") ? &g_slots[slot] : NULL);
    if (op == DV_OP_RATE) dv_output_set_rate(key, xpc_dictionary_get_double(msg, "rate"));
}

void dv_server_start(xpc_connection_t listener, dispatch_queue_t queue, void (*on_audio_reset)(void)) {
    g_queue = queue;
    dv_output_init(queue, send_list, on_audio_reset);
    xpc_connection_set_target_queue(listener, queue);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
      if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
      // Both sides run as _coreaudiod. Nobody else may feed a DAC through us.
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
