#pragma once

#include <dispatch/dispatch.h>
#include <xpc/xpc.h>

// Serves the plug-in on `listener`. Everything runs on `queue`.
void su1_server_start(xpc_connection_t listener, dispatch_queue_t queue, void (*on_audio_reset)(void));
