/** \file
 *
 *  \brief DragonFX audio.
 *
 *  \copyright Copyright 2026 Stewart Orchard
 *
 *  \copyright Copyright 2018-2021 Ciaran Anscomb
 *
 *  \licenseblock This file is part of XRoar, a Dragon/Tandy CoCo emulator.
 *
 *  XRoar is free software; you can redistribute it and/or modify it under the
 *  terms of the GNU General Public License as published by the Free Software
 *  Foundation, either version 3 of the License, or (at your option) any later
 *  version.
 *
 *  See COPYING.GPL for redistribution conditions.
 *
 *  \endlicenseblock
 */

#ifndef XROAR_DFX_AUDIO_H_
#define XROAR_DFX_AUDIO_H_

#include "part.h"


// total number of DDS lookup tables (must be power of 2)
#define DFX_DDS_LUTS 32
// size of dds lookup table index
#define DFX_DDS_BITS 9
#define DFX_DDS_MASK ((1<<DFX_DDS_BITS)-1)


// DFX only outputs audio which is handled by dfx_audio_get_audio()
// note there is no SN76489 READY line and no write timing constraint

struct dfx_audio {
	struct part part;
};

// Configure dfx audio
// config selects the mixer rate and emulation setup.
// framerate is the desired output rate to be written to supplied buffers.
// tickrate is the "system" tick rate (e.g., 14318180).
// tick indicates time of creation.

void dfx_audio_configure(struct dfx_audio *csg, int config, int framerate, int tickrate,
                       uint32_t tick);

// SN76489 register write
void dfx_audio_sn_write(struct dfx_audio *csg, uint8_t D);

// DFX native audio register write
// A in range 0..15
void dfx_audio_native_write(struct dfx_audio *csg, uint8_t addr, uint8_t data);

// write to dfx native audio wave table
void dfx_audio_write_dds_lut(struct dfx_audio *csg, int dds_no, int dds_index, uint8_t data);

// Fill a buffer with (float, mono) audio at the desired frame rate.  Returned
// value is the audio output at the elapsed system time (which due to sample
// rate conversion may not be in the returned buffer).  Also updates 'ready'
// state.
float dfx_audio_get_audio(void *sptr, uint32_t tick, int nframes, float *buf);

// set a callback function to be called during dfx_audio_get_audio
// a more general purpose callback would include the calling object but
// it's only being used here to regularly update status flags
typedef void (*dfx_audio_callback_fn)(void *context);
void dfx_audio_set_callback_fn(struct dfx_audio *csg, dfx_audio_callback_fn callback_fn, void *context);


#endif
