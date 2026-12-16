// Connection from the plug-in to the helper. Every call is asynchronous, so the
// audio server is never blocked on another process.
#pragma once

#include "dv_proto.h"
#include "dv_shm.h"

typedef struct dv_link dv_link;
typedef void (*dv_link_list_fn)(const dv_list *list); // called on the link's queue

// Creates the raw connection. Replaced in tests; must not be NULL.
extern xpc_connection_t (*dv_link_connect)(dispatch_queue_t queue);

// `slots` is an mmap'ed array of DV_MAX_DEVICES. The link lives as long as the
// process, like the plug-in itself.
dv_link *dv_link_open(dv_shm *slots, dv_link_list_fn on_list);
void dv_link_run(dv_link *link, uint32_t slot, const char *key, bool run);
void dv_link_set_rate(dv_link *link, const char *key, double rate);
