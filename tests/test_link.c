// The plug-in's side of the connection, against an in-process XPC service.
#include <sys/mman.h>

#include "link.h"
#include "test.h"

static dispatch_queue_t sq;
static xpc_connection_t _Atomic listener, peer;
static xpc_object_t _Atomic last_hello;
static _Atomic int hellos, invalid_left, lists;
static _Atomic int run_on, run_off;
static _Atomic char run_key, rate_key; // first letter of the key
static _Atomic uint64_t run_slot;
static _Atomic double rate;
static dv_list got;
static dv_shm *shm;

static void serve(void) {
    sq = dispatch_queue_create("server", NULL);
    listener = xpc_connection_create(NULL, sq);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t p) {
      if (xpc_get_type(p) != XPC_TYPE_CONNECTION) return;
      xpc_connection_set_target_queue(p, sq);
      xpc_connection_set_event_handler(p, ^(xpc_object_t m) {
        if (xpc_get_type(m) != XPC_TYPE_DICTIONARY) return;
        switch (xpc_dictionary_get_uint64(m, "op")) {
            case DV_OP_HELLO:
                if (last_hello) xpc_release(last_hello);
                last_hello = xpc_retain(m);
                peer = xpc_retain(p);
                hellos++;
                break;
            case DV_OP_RUN:
                run_key = *xpc_dictionary_get_string(m, "key");
                run_slot = xpc_dictionary_get_uint64(m, "slot");
                xpc_dictionary_get_bool(m, "run") ? run_on++ : run_off++;
                break;
            case DV_OP_RATE:
                rate_key = *xpc_dictionary_get_string(m, "key");
                rate = xpc_dictionary_get_double(m, "rate"); break;
        }
      });
      xpc_connection_resume(p);
    });
    xpc_connection_resume(listener);
}

static xpc_connection_t connect_test(dispatch_queue_t queue) {
    if (invalid_left > 0) { // helper not registered yet
        invalid_left--;
        xpc_connection_t c = xpc_connection_create_mach_service("com.alexbabintsev.dacvolume.does-not-exist", queue, 0);
        return c;
    }
    xpc_endpoint_t e = xpc_endpoint_create(listener);
    xpc_connection_t c = xpc_connection_create_from_endpoint(e);
    xpc_connection_set_target_queue(c, queue);
    xpc_release(e);
    return c;
}

static void on_list(const dv_list *list) { got = *list, lists++; }

static void send(const dv_list *list) {
    xpc_object_t m = dv_list_encode(list);
    xpc_connection_send_message(peer, m);
    xpc_release(m);
}

int main(void) {
    shm = mmap(NULL, DV_MAX_DEVICES * sizeof *shm, PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    for (int i = 0; i < DV_MAX_DEVICES; i++) dv_shm_init(&shm[i]);
    serve();

    // The default target is the real mach service. Only create it, never talk to it.
    dispatch_queue_t q = dispatch_queue_create("q", NULL);
    xpc_connection_t real = dv_link_connect(q);
    CHECK(real);
    xpc_connection_set_event_handler(real, ^(xpc_object_t e) { (void)e; });
    xpc_connection_resume(real);
    xpc_connection_cancel(real);

    puts("  retries until the helper exists, then says hello with shared memory");
    dv_link_connect = connect_test;
    invalid_left = 1;
    dv_link *link = dv_link_open(shm, on_list);
    EVENTUALLY(invalid_left == 0);
    usleep(100000);
    dv_link_run(link, 5, "E30", true); // while disconnected: remembered, sent after hello
    EVENTUALLY(hellos == 1 && run_on == 1);
    CHECK(run_key == 'E' && run_slot == 5);
    void *mem = NULL;
    size_t size = xpc_shmem_map(xpc_dictionary_get_value(last_hello, "shm"), &mem);
    CHECK(size >= DV_MAX_DEVICES * sizeof(dv_shm));
    dv_gain_set(&shm[7], 0.25f);
    CHECK(dv_gain_get((dv_shm *)mem + 7) == 0.25f); // really the same memory

    puts("  forwards commands");
    dv_link_run(link, 5, "E30", false);
    dv_link_run(link, 2, "SMSL", true);
    dv_link_set_rate(link, "SMSL", 96000);
    EVENTUALLY(rate == 96000);
    CHECK(run_off == 1 && run_on == 2 && run_slot == 2 && rate_key == 'S');

    puts("  delivers lists, ignores junk");
    dv_list list = {.count = 1, .devices = {{.key = "SMSL", .name = "SMSL", .rate = 48000, .rate_count = 1, .rates = {48000}}}};
    dv_list broken = list;
    broken.devices[0].rate = 0;
    send(&broken);
    xpc_object_t junk = xpc_dictionary_create(NULL, NULL, 0);
    xpc_connection_send_message(peer, junk);
    xpc_release(junk);
    send(&list);
    EVENTUALLY(lists > 0);
    CHECK(lists == 1 && dv_list_equal(&got, &list));

    puts("  reconnects when the helper goes away");
    xpc_connection_cancel(peer);
    EVENTUALLY(hellos == 2 && run_on == 3);
    usleep(50000);
    CHECK(run_on == 3 && run_slot == 2); // what was playing resumes, and only that
    return 0;
}
