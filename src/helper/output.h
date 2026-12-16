// The physical DACs. All functions must be called on the queue given to init.
#pragma once

#include <dispatch/dispatch.h>

#include "dv_proto.h"
#include "dv_shm.h"

#ifndef DV_BASE_FRAMES
#define DV_BASE_FRAMES 32 // DAC buffer at 44.1/48 kHz; `make test-hw` shows 16 works too
#endif

void dv_output_init(dispatch_queue_t queue, void (*on_change)(const dv_list *list), void (*on_audio_reset)(void));
// False until Core Audio has been read once. An empty list means "nothing is
// connected", which hides the outputs, so it must never stand for "not known yet".
bool dv_output_list(dv_list *out);
// Plays from shm. NULL: plays silence and lets go of the old memory.
void dv_output_run(const char *key, dv_shm *shm);
void dv_output_stop_all(void);
void dv_output_set_rate(const char *key, double rate);
void dv_output_shutdown(void);

// Frames per DAC buffer: the same duration at any rate.
uint32_t dv_buffer_frames(double rate);
// Extra head start for the plug-in on top of two DAC buffers.
uint32_t dv_margin_frames(double rate);
