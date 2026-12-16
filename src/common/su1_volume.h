// Volume slider position (0..1) <-> decibels <-> linear gain.
#pragma once

#define SU1_DB_MIN (-64.0f)
#define SU1_DB_MAX 0.0f
#define SU1_DEFAULT_SCALAR 0.5f // about -23 dB: the first start must not be loud

float su1_scalar_to_db(float scalar);
float su1_db_to_scalar(float db);
float su1_scalar_to_gain(float scalar); // 0 -> exact silence, 1 -> exactly 1.0
