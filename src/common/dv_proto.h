// XPC messages between the plug-in (client) and the helper (service).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <xpc/xpc.h>

#define DV_BUNDLE_ID "com.alexbabintsev.dacvolume"
#define DV_SERVICE "com.alexbabintsev.dacvolume.helper"
#define DV_MAX_DEVICES 8
#define DV_MAX_RATES 16
#define DV_TEXT 128 // bytes, including the terminating zero

typedef enum {
    DV_OP_HELLO = 1, // plug-in -> helper: {shm}, an array of DV_MAX_DEVICES dv_shm
    DV_OP_RUN = 2,   // plug-in -> helper: {key, slot, run}
    DV_OP_RATE = 3,  // plug-in -> helper: {key, rate}
    DV_OP_LIST = 4,  // helper -> plug-in: every usable DAC, sent in full on each change
} dv_op;

typedef struct {
    char key[DV_TEXT];  // identifies the DAC by model, independent of the USB port
    char name[DV_TEXT]; // as shown by macOS
    uint32_t latency;   // frames, from the DAC
    uint32_t safety;    // frames the plug-in must write ahead of the DAC clock
    uint32_t rate_count;
    double rate;
    double rates[DV_MAX_RATES];
} dv_device;

typedef struct {
    uint32_t count;
    dv_device devices[DV_MAX_DEVICES];
} dv_list;

xpc_object_t dv_list_encode(const dv_list *list);      // returns +1
bool dv_list_decode(xpc_object_t msg, dv_list *out);   // false if malformed
bool dv_device_equal(const dv_device *a, const dv_device *b);
bool dv_list_equal(const dv_list *a, const dv_list *b);
