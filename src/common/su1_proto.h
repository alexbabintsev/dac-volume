// XPC messages between the plug-in (client) and the helper (service).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <xpc/xpc.h>

#define SU1_BUNDLE_ID "com.alexbabintsev.su1volume"
#define SU1_SERVICE "com.alexbabintsev.su1volume.helper"
#define SU1_MAX_RATES 16

typedef enum {
    SU1_OP_HELLO = 1, // plug-in -> helper: {shm, run}
    SU1_OP_RUN = 2,   // plug-in -> helper: {run}
    SU1_OP_RATE = 3,  // plug-in -> helper: {rate}
    SU1_OP_INFO = 4,  // helper -> plug-in: su1_info
} su1_op;

// What the virtual device must look like right now.
typedef struct {
    bool present;     // the DAC is connected
    uint32_t latency; // frames, from the DAC
    uint32_t safety;  // frames the plug-in must write ahead of the DAC clock
    uint32_t rate_count;
    double rate;
    double rates[SU1_MAX_RATES];
} su1_info;

xpc_object_t su1_info_encode(const su1_info *info);            // returns +1
bool su1_info_decode(xpc_object_t msg, su1_info *out);         // false if malformed
bool su1_info_equal(const su1_info *a, const su1_info *b);
