#include "su1_proto.h"

#include <string.h>

xpc_object_t su1_info_encode(const su1_info *info) {
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", SU1_OP_INFO);
    xpc_dictionary_set_bool(msg, "present", info->present);
    xpc_dictionary_set_uint64(msg, "latency", info->latency);
    xpc_dictionary_set_uint64(msg, "safety", info->safety);
    xpc_dictionary_set_double(msg, "rate", info->rate);
    xpc_dictionary_set_data(msg, "rates", info->rates, info->rate_count * sizeof(double));
    return msg;
}

bool su1_info_decode(xpc_object_t msg, su1_info *out) {
    su1_info info = {
        .present = xpc_dictionary_get_bool(msg, "present"),
        .latency = (uint32_t)xpc_dictionary_get_uint64(msg, "latency"),
        .safety = (uint32_t)xpc_dictionary_get_uint64(msg, "safety"),
        .rate = xpc_dictionary_get_double(msg, "rate"),
    };
    size_t size = 0;
    const void *rates = xpc_dictionary_get_data(msg, "rates", &size);
    if (size > sizeof info.rates || size % sizeof(double)) return false;
    if (size) memcpy(info.rates, rates, size);
    info.rate_count = (uint32_t)(size / sizeof(double));
    if (info.present && (!(info.rate > 0) || info.rate_count == 0)) return false;
    *out = info;
    return true;
}

bool su1_info_equal(const su1_info *a, const su1_info *b) {
    return a->present == b->present && a->latency == b->latency && a->safety == b->safety && a->rate == b->rate &&
           a->rate_count == b->rate_count && !memcmp(a->rates, b->rates, a->rate_count * sizeof(double));
}
