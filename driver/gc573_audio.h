/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GC573_AUDIO_H
#define GC573_AUDIO_H
#include "gc573_block.h"
struct gc573_audio_signal {
	unsigned char status[16], clock[5], controls[16], output;
	unsigned int valid;
};
int gc573_audio_signal_enable(const struct gc573_block_io *io, struct gc573_audio_signal *r);
int gc573_audio_signal_read(const struct gc573_block_io *io, struct gc573_audio_signal *r);
#endif
