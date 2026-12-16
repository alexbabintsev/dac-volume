// Volume slider position (0..1) <-> decibels <-> linear gain.
#pragma once

#define DV_DB_MIN (-64.0f)
#define DV_DB_MAX 0.0f
#define DV_DEFAULT_SCALAR 0.5f // about -23 dB: the first start must not be loud

float dv_scalar_to_db(float scalar);
float dv_db_to_scalar(float db);
float dv_scalar_to_gain(float scalar); // 0 -> exact silence, 1 -> exactly 1.0
