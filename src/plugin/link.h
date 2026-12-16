// Connection from the plug-in to the helper. Every call is asynchronous, so the
// audio server is never blocked on another process.
#pragma once

#include "su1_proto.h"
#include "su1_shm.h"

typedef struct su1_link su1_link;
typedef void (*su1_link_info_fn)(const su1_info *info); // called on the link's queue

// Creates the raw connection. Replaced in tests; must not be NULL.
extern xpc_connection_t (*su1_link_connect)(dispatch_queue_t queue);

// Lives as long as the process, like the plug-in itself.
su1_link *su1_link_open(su1_shm *shm, su1_link_info_fn on_info);
void su1_link_run(su1_link *link, bool run);
void su1_link_set_rate(su1_link *link, double rate);
