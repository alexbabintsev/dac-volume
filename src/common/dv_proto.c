#include "dv_proto.h"

#include <string.h>

xpc_object_t dv_list_encode(const dv_list *list) {
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t devices = xpc_array_create(NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", DV_OP_LIST);
    for (uint32_t i = 0; i < list->count; i++) {
        const dv_device *d = &list->devices[i];
        xpc_object_t item = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_string(item, "key", d->key);
        xpc_dictionary_set_string(item, "name", d->name);
        xpc_dictionary_set_uint64(item, "latency", d->latency);
        xpc_dictionary_set_uint64(item, "safety", d->safety);
        xpc_dictionary_set_double(item, "rate", d->rate);
        xpc_dictionary_set_data(item, "rates", d->rates, d->rate_count * sizeof(double));
        xpc_array_append_value(devices, item);
        xpc_release(item);
    }
    xpc_dictionary_set_value(msg, "devices", devices);
    xpc_release(devices);
    return msg;
}

static bool copy_text(xpc_object_t item, const char *name, char out[DV_TEXT]) {
    const char *text = xpc_dictionary_get_string(item, name);
    return text && *text && strlcpy(out, text, DV_TEXT) < DV_TEXT;
}

static bool decode_device(xpc_object_t item, dv_device *d) {
    if (xpc_get_type(item) != XPC_TYPE_DICTIONARY || !copy_text(item, "key", d->key) ||
        !copy_text(item, "name", d->name))
        return false;
    d->latency = (uint32_t)xpc_dictionary_get_uint64(item, "latency");
    d->safety = (uint32_t)xpc_dictionary_get_uint64(item, "safety");
    d->rate = xpc_dictionary_get_double(item, "rate");
    size_t size = 0;
    const void *rates = xpc_dictionary_get_data(item, "rates", &size);
    if (!(d->rate > 0) || !rates || !size || size > sizeof d->rates || size % sizeof(double)) return false;
    memcpy(d->rates, rates, size);
    d->rate_count = (uint32_t)(size / sizeof(double));
    return true;
}

bool dv_list_decode(xpc_object_t msg, dv_list *out) {
    xpc_object_t devices = xpc_dictionary_get_value(msg, "devices");
    if (!devices || xpc_get_type(devices) != XPC_TYPE_ARRAY) return false;
    dv_list list = {.count = (uint32_t)xpc_array_get_count(devices)};
    if (list.count > DV_MAX_DEVICES) return false;
    for (uint32_t i = 0; i < list.count; i++) {
        if (!decode_device(xpc_array_get_value(devices, i), &list.devices[i])) return false;
        for (uint32_t k = 0; k < i; k++)
            if (!strcmp(list.devices[k].key, list.devices[i].key)) return false;
    }
    *out = list;
    return true;
}

bool dv_device_equal(const dv_device *a, const dv_device *b) {
    return !strcmp(a->key, b->key) && !strcmp(a->name, b->name) && a->latency == b->latency &&
           a->safety == b->safety && a->rate == b->rate && a->rate_count == b->rate_count &&
           !memcmp(a->rates, b->rates, a->rate_count * sizeof(double));
}

bool dv_list_equal(const dv_list *a, const dv_list *b) {
    if (a->count != b->count) return false;
    for (uint32_t i = 0; i < a->count; i++)
        if (!dv_device_equal(&a->devices[i], &b->devices[i])) return false;
    return true;
}
