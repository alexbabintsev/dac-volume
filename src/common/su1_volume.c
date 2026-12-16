#include "su1_volume.h"

#include <math.h>

// dB = -64 * (1 - s)^1.5. Steps stay useful over the whole slider: 16 volume-key
// presses move 1..6 dB each, finer near the top.

static float clamp(float v, float lo, float hi) { return v >= lo ? (v <= hi ? v : hi) : lo; } // NaN -> lo

float su1_scalar_to_db(float scalar) {
    float q = 1.0f - clamp(scalar, 0.0f, 1.0f);
    return SU1_DB_MIN * q * sqrtf(q) + 0.0f; // + 0 turns -0 into 0
}

float su1_db_to_scalar(float db) {
    float q = cbrtf(clamp(db, SU1_DB_MIN, SU1_DB_MAX) / SU1_DB_MIN);
    return 1.0f - q * q;
}

float su1_scalar_to_gain(float scalar) {
    if (!(scalar > 0.0f)) return 0.0f;
    if (scalar >= 1.0f) return 1.0f;
    return powf(10.0f, su1_scalar_to_db(scalar) / 20.0f);
}
