// su1-helper: a launchd daemon that plays the virtual device's audio on the DAC.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server.h"
#include "su1_proto.h"

// coreaudiod restarted: every Core Audio object we hold is dead. launchd gives
// us a clean start, which is simpler and safer than rebuilding in place.
static void restart(void) { exit(0); }

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts(SU1_VERSION);
        return 0;
    }
    xpc_connection_t listener = xpc_connection_create_mach_service(SU1_SERVICE, dispatch_get_main_queue(),
                                                                   XPC_CONNECTION_MACH_SERVICE_LISTENER);
    su1_server_start(listener, dispatch_get_main_queue(), restart);
    dispatch_main();
}
