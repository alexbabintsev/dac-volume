// The physical DAC. All functions must be called on the queue given to init.
#pragma once

#include <dispatch/dispatch.h>

#include "su1_proto.h"
#include "su1_shm.h"

void su1_output_init(dispatch_queue_t queue, void (*on_change)(const su1_info *info), void (*on_audio_reset)(void));
void su1_output_info(su1_info *out);
void su1_output_attach(su1_shm *shm, bool run); // NULL detaches; the old memory may be unmapped afterwards
void su1_output_run(bool run);
void su1_output_set_rate(double rate);
void su1_output_shutdown(void);

#ifndef SU1_BASE_FRAMES
#define SU1_BASE_FRAMES 32 // DAC buffer at 44.1/48 kHz; `make test-hw` shows 16 works too
#endif

// Frames per DAC buffer: the same duration at any rate.
uint32_t su1_buffer_frames(double rate);
// Extra head start for the plug-in on top of one DAC buffer.
uint32_t su1_margin_frames(double rate);
