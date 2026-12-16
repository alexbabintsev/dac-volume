// The plug-in's side of the connection, against an in-process XPC service.
#include <sys/mman.h>

#include "link.h"
#include "test.h"

static dispatch_queue_t sq;
static xpc_connection_t listener, peer;
static xpc_object_t last_hello;
static _Atomic int hellos, invalid_left, infos;
static _Atomic int run_on, run_off;
static _Atomic double rate;
static su1_info got;
static su1_shm *shm;

static void serve(void) {
    sq = dispatch_queue_create("server", NULL);
    listener = xpc_connection_create(NULL, sq);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t p) {
      if (xpc_get_type(p) != XPC_TYPE_CONNECTION) return;
      xpc_connection_set_target_queue(p, sq);
      xpc_connection_set_event_handler(p, ^(xpc_object_t m) {
        if (xpc_get_type(m) != XPC_TYPE_DICTIONARY) return;
        switch (xpc_dictionary_get_uint64(m, "op")) {
            case SU1_OP_HELLO:
                if (last_hello) xpc_release(last_hello);
                last_hello = xpc_retain(m);
                peer = xpc_retain(p);
                hellos++;
                break;
            case SU1_OP_RUN: xpc_dictionary_get_bool(m, "run") ? run_on++ : run_off++; break;
            case SU1_OP_RATE: rate = xpc_dictionary_get_double(m, "rate"); break;
        }
      });
      xpc_connection_resume(p);
    });
    xpc_connection_resume(listener);
}

static xpc_connection_t connect_test(dispatch_queue_t queue) {
    if (invalid_left > 0) { // helper not registered yet
        invalid_left--;
        xpc_connection_t c = xpc_connection_create_mach_service("com.alexbabintsev.su1volume.does-not-exist", queue, 0);
        return c;
    }
    xpc_endpoint_t e = xpc_endpoint_create(listener);
    xpc_connection_t c = xpc_connection_create_from_endpoint(e);
    xpc_connection_set_target_queue(c, queue);
    xpc_release(e);
    return c;
}

static void on_info(const su1_info *info) { got = *info, infos++; }

static void send(const su1_info *info) {
    xpc_object_t m = su1_info_encode(info);
    xpc_connection_send_message(peer, m);
    xpc_release(m);
}

int main(void) {
    shm = mmap(NULL, sizeof *shm, PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    su1_shm_init(shm);
    serve();

    // The default target is the real mach service. Only create it, never talk to it.
    dispatch_queue_t q = dispatch_queue_create("q", NULL);
    xpc_connection_t real = su1_link_connect(q);
    CHECK(real);
    xpc_connection_set_event_handler(real, ^(xpc_object_t e) { (void)e; });
    xpc_connection_resume(real);
    xpc_connection_cancel(real);

    puts("  retries until the helper exists, then says hello with shared memory");
    su1_link_connect = connect_test;
    invalid_left = 1;
    su1_link *link = su1_link_open(shm, on_info);
    EVENTUALLY(invalid_left == 0);
    usleep(100000);
    su1_link_run(link, true); // while disconnected: remembered, reported in hello
    EVENTUALLY(hellos == 1);
    CHECK(xpc_dictionary_get_bool(last_hello, "run"));
    void *mem = NULL;
    size_t size = xpc_shmem_map(xpc_dictionary_get_value(last_hello, "shm"), &mem);
    CHECK(su1_shm_valid(mem, size));
    su1_gain_set(shm, 0.25f);
    CHECK(su1_gain_get(mem) == 0.25f); // really the same memory

    puts("  forwards commands");
    su1_link_run(link, false);
    su1_link_run(link, true);
    su1_link_set_rate(link, 96000);
    EVENTUALLY(rate == 96000);
    CHECK(run_off == 1 && run_on == 1);

    puts("  delivers info, ignores junk");
    su1_info info = {.present = true, .rate = 48000, .rate_count = 1, .rates = {48000}, .safety = 7};
    su1_info broken = info;
    broken.rate = 0;
    send(&broken);
    xpc_object_t junk = xpc_dictionary_create(NULL, NULL, 0);
    xpc_connection_send_message(peer, junk);
    xpc_release(junk);
    send(&info);
    EVENTUALLY(infos > 0);
    CHECK(infos == 1 && su1_info_equal(&got, &info));

    puts("  reconnects when the helper goes away");
    xpc_connection_cancel(peer);
    EVENTUALLY(hellos == 2);
    CHECK(xpc_dictionary_get_bool(last_hello, "run")); // playback resumes by itself
    return 0;
}
