// The daemon's entry point, with the server replaced.
#include <xpc/xpc.h>

#include "server.h"
#include "test.h"

int helper_main(int argc, char **argv);

void dv_server_start(xpc_connection_t listener, dispatch_queue_t queue, void (*on_audio_reset)(void)) {
    CHECK(listener && queue == dispatch_get_main_queue());
    dispatch_async(queue, ^{
      on_audio_reset(); // must end the process cleanly so that launchd starts a new one
    });
}

#undef main
int main(void) {
    puts("  --version");
    char *version[] = {"dac-volume-helper", "--version", NULL};
    CHECK(helper_main(2, version) == 0);
    puts("  exits cleanly when the audio server restarts");
    fflush(stdout);
    char *other[] = {"dac-volume-helper", "--unknown", NULL}; // ignored
    helper_main(2, other); // ends in exit(0) through restart()
    return 1;
}
