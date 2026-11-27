/** \file
 *
 *  \brief DragonFX audio.
 *
 *  \copyright Copyright 2026 Stewart Orchard
 *
 *  \copyright Copyright 2018-2024 Ciaran Anscomb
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
 *
 *  \par Sources
 *
 *  - DragonFX  (todo: add link to DragonFX repo when it goes public)
 * 
 *  - SN76489AN data sheet
 *
 *  - SMS Power!  SN76489 - Development, http://www.smspower.org/Development/SN76489
 */

#include "top-config.h"

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "array.h"
#include "intfuncs.h"

#include "events.h"
#include "filter.h"
#include "part.h"
#include "serialise.h"
#include "dfx_audio.h"
#include "dfx_dds_lut_init.h"


/*
 * DragonFX SN76489 emulation notes:
 *   Output is always positive and starts at 0
 *   Code is copied from sn76489.c with following changes:
 *   Noise LFSR can be switched between 15 and 16 bits, allowing
 *   emulation of TI and Sega Master System variants.
 *   Three clock rates equivalent to 4MHz, 3.56MHz & 2MHz, allowing
 *   emulation of a range of systems.
 *   Starts up silent unlike real TI chip
 *   No ready signal or restriction on write speed
 * 
 * Native audio notes:
 *   Output is balanced around zero with similar pk-pk to SN76489
 *   Pulse waveforms are generated using polyBLEP algorithm which dramatically
 *   reduces aliasing. Implemented on DragonFX using LUT and state machine
 *   for performance, though would probably be better calculated on demand
 *   when running on desktop cpu.
 *   DDS waveforms should have their harmonic content limited to avoid
 *   aliasing. A number of waveforms have been predefined to cover a wide
 *   frequency range.
 */


// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// defines for native audio

// size of channel phase counter
#define PHASE_COUNTER_SIZE 19
#define PHASE_COUNTER_PERIOD (1<<PHASE_COUNTER_SIZE)
#define PHASE_COUNTER_MASK (PHASE_COUNTER_PERIOD-1)
// position in phase counter of dds lookup table index
#define DDS_SHIFT (PHASE_COUNTER_SIZE - DFX_DDS_BITS)
// shift value to align duty cycle modifier with phase counter
#define DUTY_SHIFT (PHASE_COUNTER_SIZE - 8)
// initialise pulse waves to 50% duty
#define INIT_DUTY (0x80 << DUTY_SHIFT)
// number of entries in polyBlep look up table
#define BLEP_LUT_SIZE 128


struct dfx_native_audio_channel {
	unsigned type;		// 0 - pulse, 1 - dds
	unsigned phase;		// waveform phase counter
	unsigned freq;		// frequency tuning value (output frequency = freq * update_rate / (1<<PHASE_COUNTER_SIZE) )
	unsigned freq_h;	// latched value for atomic update
	unsigned duty;		// pulse waveform duty modifier
	int vol;			// channel volume
	int vol_sync;		// volume delayed for zero-crossing
	unsigned dds_wave_no;	// channel waveform number 0-31
	unsigned dds_wave_no_sync;	// waveform delayed for zero-crossing
	unsigned blep_state;	// pulse polyBLEP state machine current state
	unsigned phase_thr;		// pulse polyBLEP state machine time of next state
	unsigned t_blep;		// pulse polyBLEP lookup table index
	int cur_op;				// pulse polyBLEP current output
	int lfsr;			// noise lfsr
	int lfsr_op;		// current lfsr output
};


struct dfx_audio_private {
	struct dfx_audio public;

	uint32_t last_fragment_tick;

	int refrate;  // reference clock rate
	int framerate;  // output rate
	int tickrate;  // system clock rate

	int frameerror;  // track refrate/framerate error
	int tickerror;  // track redrate/tickrate error
	bool overrun;  // carry sample from previous call
	int nticks;

	dfx_audio_callback_fn callback_fn;
	void *callback_fn_context;

	uint8_t config;		// configuration byte for snapshot
	bool sn76489;		// enable sn76489 emulation, else native audio

	// SN76489 state

	unsigned sn_reg_sel;  // latched register select
	unsigned sn_reg_val[8];  // raw register value (interpreted below)
	unsigned sn_frequency[4];  // counter reset value
	float sn_amplitude[4][2];  // output amplitudes
	unsigned sn_counter[4];  // current counter value
	bool sn_state[4];  // current output state (0/1, indexes amplitude)
	float sn_level[4];  // set from amplitude[], decays over time
	bool sn_nstate;  // separate state toggle for noise channel
	// SN76489 noise-specific state
	bool sn_noise_white;  // 0 = periodic, 1 = white
	bool sn_noise_tone3;  // 1 = clocked from output of tone3
	unsigned sn_noise_lfsr;
	unsigned sn_lfsr_taps;		// lfsr feedback taps: TI 0x0003, SMS 0x0009
	unsigned sn_lfsr_top_bit;	// lfsr top bit: TI 14, SMS 15

	// Native audio state
	struct dfx_native_audio_channel nat_channel[4];
	int8_t dfx_dds_lut[DFX_DDS_LUTS][1<<DFX_DDS_BITS];  // waveform table

	// low-pass filter state
	struct filter_iir *filter;
};


#define DFX_AUDIO_SER_SN_REG_VAL (5)
#define DFX_AUDIO_SER_SN_COUNTER (6)
#define DFX_AUDIO_SER_SN_STATE (7)
#define DFX_AUDIO_SER_NATIVE_STATE (12)
#define DFX_AUDIO_SER_DDS_LUT_STATE (14)

static struct ser_struct ser_struct_dfx_audio[] = {

	SER_ID_STRUCT_ELEM(1, struct dfx_audio_private, refrate),
	SER_ID_STRUCT_ELEM(2, struct dfx_audio_private, tickrate),
	SER_ID_STRUCT_ELEM(3, struct dfx_audio_private, sn76489),
	SER_ID_STRUCT_ELEM(4, struct dfx_audio_private, sn_reg_sel),
	SER_ID_STRUCT_UNHANDLED(DFX_AUDIO_SER_SN_REG_VAL),
	SER_ID_STRUCT_UNHANDLED(DFX_AUDIO_SER_SN_COUNTER),
	SER_ID_STRUCT_UNHANDLED(DFX_AUDIO_SER_SN_STATE),
	SER_ID_STRUCT_ELEM(8, struct dfx_audio_private, sn_nstate),
	SER_ID_STRUCT_ELEM(9, struct dfx_audio_private, sn_noise_lfsr),
	SER_ID_STRUCT_ELEM(10, struct dfx_audio_private, sn_lfsr_taps),
	SER_ID_STRUCT_ELEM(11, struct dfx_audio_private, sn_lfsr_top_bit),
	SER_ID_STRUCT_UNHANDLED(DFX_AUDIO_SER_NATIVE_STATE),
	SER_ID_STRUCT_ELEM(13, struct dfx_audio_private, config),
	SER_ID_STRUCT_UNHANDLED(DFX_AUDIO_SER_DDS_LUT_STATE),
};

static bool dfx_audio_read_elem(void *sptr, struct ser_handle *sh, int tag);
static bool dfx_audio_write_elem(void *sptr, struct ser_handle *sh, int tag);

static const struct ser_struct_data dfx_audio_ser_struct_data = {
	.elems = ser_struct_dfx_audio,
	.num_elems = ARRAY_N_ELEMENTS(ser_struct_dfx_audio),
	.read_elem = dfx_audio_read_elem,
	.write_elem = dfx_audio_write_elem,
};

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// SN76489 attenuation lookup table, 10 ^ (-i / 10)
static const float sn_attenuation[16] = {
	1.000000/4.0, 0.794328/4.0, 0.630957/4.0, 0.501187/4.0,
	0.398107/4.0, 0.316228/4.0, 0.251189/4.0, 0.199526/4.0,
	0.158489/4.0, 0.125893/4.0, 0.100000/4.0, 0.079433/4.0,
	0.063096/4.0, 0.050119/4.0, 0.039811/4.0, 0.000000/4.0 };

static void update_sn_reg(struct dfx_audio_private *csg_, unsigned reg_sel, unsigned reg_val);

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// dfx_audio part creation

static struct part *dfx_audio_allocate(void);
static void dfx_audio_initialise(struct part *p, void *options);
static bool dfx_audio_finish(struct part *p);
static void dfx_audio_free(struct part *p);


static const struct partdb_entry_funcs dfx_audio_funcs = {
	.allocate = dfx_audio_allocate,
	.initialise = dfx_audio_initialise,
	.finish = dfx_audio_finish,
	.free = dfx_audio_free,

	.ser_struct_data = &dfx_audio_ser_struct_data,
};

const struct partdb_entry dfx_audio_part = { .name = "dfx_audio", .description = "Stewart Orchard | DragonFX Audio", .funcs = &dfx_audio_funcs };

static struct part *dfx_audio_allocate(void) {
	struct dfx_audio_private *csg_ = part_new(sizeof(*csg_));
	struct dfx_audio *csg = &csg_->public;
	struct part *p = &csg->part;

	*csg_ = (struct dfx_audio_private){0};

	csg_->sn76489 = false;	// select native audio

	// dfx initialises all sn76489 channels to full attenuation (off)
	for (int c = 0; c < 4; c++) {
		csg_->sn_frequency[c] = csg_->sn_counter[c] = 0x400;
		csg_->sn_amplitude[c][1] = sn_attenuation[15];
	}
	
	for (int c = 0; c < 4; c++) {
		struct dfx_native_audio_channel *ch = &csg_->nat_channel[c];
		ch->type = 0;
		ch->phase = 0;
		ch->freq = 0;
		ch->freq_h = 0;
		ch->duty = INIT_DUTY;
		ch->vol = 0;
		ch->dds_wave_no = 0;
		ch->vol_sync = 0;
		ch->dds_wave_no_sync = 0;
		ch->blep_state = 0;
		ch->phase_thr = 0;
		ch->t_blep = 0;
		ch->cur_op = 0;
		ch->lfsr = 1;
		ch->lfsr_op = 0;
	}

	// set up dds waveform tables with defaults
	memset(&csg_->dfx_dds_lut, 0, sizeof(csg_->dfx_dds_lut));
	memcpy(&csg_->dfx_dds_lut, &dfx_dds_lut_init, sizeof(dfx_dds_lut_init));

	return p;
}

static void dfx_audio_initialise(struct part *p, void *options) {
	(void)options;
	struct dfx_audio_private *csg_ = (struct dfx_audio_private *)p;
	struct dfx_audio *csg = &csg_->public;
	dfx_audio_configure(csg, 0, 48000, 14318180, 0);
}

static bool dfx_audio_finish(struct part *p) {
	struct dfx_audio_private *csg_ = (struct dfx_audio_private *)p;
	struct dfx_audio *csg = &csg_->public;
	dfx_audio_configure(csg, csg_->config, csg_->refrate, csg_->tickrate, event_current_tick);
	return 1;
}

static void dfx_audio_free(struct part *p) {
	struct dfx_audio_private *csg_ = (struct dfx_audio_private *)p;
	if (csg_->filter) {
		filter_iir_free(csg_->filter);
	}
}

static bool dfx_audio_read_elem(void *sptr, struct ser_handle *sh, int tag) {
	struct dfx_audio_private *csg_ = sptr;
	switch (tag) {
	case DFX_AUDIO_SER_SN_REG_VAL:
		for (int i = 0; i < 8; i++) {
			unsigned v = ser_read_uint16(sh);
			update_sn_reg(csg_, i, v);
		}
		return 1;
	case DFX_AUDIO_SER_SN_COUNTER:
		for (int i = 0; i < 4; i++) {
			csg_->sn_counter[i] = ser_read_uint16(sh);
		}
		return 1;
	case DFX_AUDIO_SER_SN_STATE:
		for (int i = 0; i < 4; i++) {
			csg_->sn_state[i] = ser_read_uint8(sh);
		}
		return 1;
	case DFX_AUDIO_SER_NATIVE_STATE:
		for (int i = 0; i < 4; i++) {
			ser_read(sh, &csg_->nat_channel[i], sizeof(struct dfx_native_audio_channel));
		}
		return 1;
	case DFX_AUDIO_SER_DDS_LUT_STATE:
		ser_read(sh, &csg_->dfx_dds_lut, sizeof(csg_->dfx_dds_lut));
		return 1;
	default:
		return 0;
	}
}

static bool dfx_audio_write_elem(void *sptr, struct ser_handle *sh, int tag) {
	struct dfx_audio_private *csg_ = sptr;
	switch (tag) {
	case DFX_AUDIO_SER_SN_REG_VAL:
		ser_write_tag(sh, tag, 8*2);
		for (int i = 0; i < 8; i++) {
			ser_write_uint16_untagged(sh, csg_->sn_reg_val[i]);
		}
		ser_write_close_tag(sh);
		return 1;
	case DFX_AUDIO_SER_SN_COUNTER:
		ser_write_tag(sh, tag, 4*2);
		for (int i = 0; i < 4; i++) {
			ser_write_uint16_untagged(sh, csg_->sn_counter[i]);
		}
		ser_write_close_tag(sh);
		return 1;
	case DFX_AUDIO_SER_SN_STATE:
		ser_write_tag(sh, tag, 4);
		for (int i = 0; i < 4; i++) {
			ser_write_uint8_untagged(sh, csg_->sn_state[i]);
		}
		ser_write_close_tag(sh);
		return 1;
	case DFX_AUDIO_SER_NATIVE_STATE:
		ser_write_tag(sh, tag, 4*sizeof(struct dfx_native_audio_channel));
		for (int i = 0; i < 4; i++) {
			ser_write_untagged(sh, &csg_->nat_channel[i], sizeof(struct dfx_native_audio_channel));
		}
		ser_write_close_tag(sh);
		return 1;
	case DFX_AUDIO_SER_DDS_LUT_STATE:
		ser_write_tag(sh, tag, sizeof(csg_->dfx_dds_lut));
		ser_write_untagged(sh, &csg_->dfx_dds_lut, sizeof(csg_->dfx_dds_lut));
		ser_write_close_tag(sh);
		return 1;
	default:
		return 0;
	}
}

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// polyBLEP lookup table (todo: may be better to calculate on fly on desktop cpu?)
static const int8_t polyblep_lut[BLEP_LUT_SIZE] = {
	127,127,127,127,127,127,127,127,126,126,126,126,126,126,125,125,
	125,125,124,124,124,123,123,123,122,122,122,121,121,120,120,119,
	119,118,118,117,117,116,116,115,114,114,113,113,112,111,110,110,
	109,108,108,107,106,105,104,103,103,102,101,100,99,98,97,96,
	95,94,93,92,91,90,89,88,87,86,84,83,82,81,80,79,
	77,76,75,74,72,71,70,68,67,66,64,63,61,60,58,57,
	55,54,52,51,49,48,46,45,43,41,40,38,36,35,33,31,
	30,28,26,24,23,21,19,17,15,13,12,10,8,6,4,2
};

// C integer type-safe delta between two unsigned values that may overflow.
// Depends on 2's-complement behaviour (guaranteed by C99 spec where types are
// available).

static int tick_delta(uint32_t t0, uint32_t t1) {
        uint32_t dt = t0 - t1;
        return *(int32_t *)&dt;
}

// set up dfx audio according to config byte
// lower nybble: 0 - native audio, 1 - SMS SN76489, 2 - TI SN76489
// upper nybble: 0 - 125KHz (native), 1 - 222KHz (SMS), 2 - 250KHz (BBC, GMC)

void dfx_audio_configure(struct dfx_audio *csg, int config, int framerate, int tickrate,
		       uint32_t tick) {
	struct dfx_audio_private *csg_ = (struct dfx_audio_private *)csg;

	if (config >= 0) {
		csg_->config = config;
	} else {
		config = csg_->config;
	}

	csg_->framerate = framerate;
	csg_->tickrate = tickrate;
	csg_->last_fragment_tick = tick;

	switch(config & 15) {
	case 1:
		// SMS SN76489 (16 bit lfsr)
		csg_->sn76489 = true;
		csg_->sn_lfsr_taps = 0x0009;
		csg_->sn_lfsr_top_bit = 15;
		csg_->sn_noise_lfsr = 0x8000;
		break;
	case 2:
		// TI SN76489 (15 bit lfsr)
		csg_->sn76489 = true;
		csg_->sn_lfsr_taps = 0x0003;
		csg_->sn_lfsr_top_bit = 14;
		csg_->sn_noise_lfsr = 0x4000;
		break;
	default:
		// native audio
		csg_->sn76489 = false;
	}

	switch((config >> 4) & 3) {
	case 1:
		csg_->refrate = 222222; // for SN76489 in PAL SMS (NTSC would ideally be 224KHz but PAL is close enough)
		break;
	case 2:
		csg_->refrate = 250000; // for SN76489 @ 4MHz e.g. BBC micro & GMC
		break;
	default:
		csg_->refrate = 125000; // for native audio or SN76489 @ 2MHz e.g. VTech CreatiVision or some arcade hardware
	}

	// todo: reduce cost of config changes by changing filter only when necessary
	if (csg_->filter) {
		filter_iir_free(csg_->filter);
	}
	csg_->filter = filter_iir_new(FILTER_BU|FILTER_LP, 3, csg_->refrate, framerate/2, 0);
}

static void update_sn_reg(struct dfx_audio_private *csg_, unsigned reg_sel, unsigned reg_val) {
	csg_->sn_reg_val[reg_sel] = reg_val;
	unsigned c = reg_sel >> 1;
	if (reg_sel & 1) {
		csg_->sn_amplitude[c][1] = sn_attenuation[reg_val];
		bool state = csg_->sn_state[c];
		csg_->sn_level[c] = csg_->sn_amplitude[c][state];
	} else {
		if (c < 3) {
			csg_->sn_frequency[c] = reg_val ? reg_val : 0x400;
		} else {
			// noise channel is special
			csg_->sn_noise_white = reg_val & 0x04;
			csg_->sn_noise_tone3 = (reg_val & 3) == 3;
			switch (reg_val & 3) {
			case 0:
				csg_->sn_frequency[3] = 0x10;
				break;
			case 1:
				csg_->sn_frequency[3] = 0x20;
				break;
			case 2:
				csg_->sn_frequency[3] = 0x40;
				break;
			default:
				break;
			}
			// always reset shift register
			csg_->sn_noise_lfsr = 1 << csg_->sn_lfsr_top_bit;
		}
	}
}

// handle write to SN76489 register
void dfx_audio_sn_write(struct dfx_audio *csg, uint8_t D) {
	struct dfx_audio_private *csg_ = (struct dfx_audio_private *)csg;

	unsigned reg_sel;
	unsigned mask;
	unsigned val;

	if (!(D & 0x80)) {
		// Data
		reg_sel = csg_->sn_reg_sel;
		if (!(reg_sel & 1)) {
			// Tone/noise
			mask = 0x000f;
			val = (D & 0x3f) << 4;
		} else {
			// Attenuation
			mask = 0;  // ignored
			val = D & 0x0f;
		}
	} else {
		// Latch register + data
		reg_sel = csg_->sn_reg_sel = (D >> 4) & 0x07;
		mask = 0x03f0;  // ignored for attenuation
		val = D & 0x0f;
	}

	unsigned reg_val = (csg_->sn_reg_val[reg_sel] & mask) | val;
	update_sn_reg(csg_, reg_sel, reg_val);
}


// handle write to dfx native audio register
void dfx_audio_native_write(struct dfx_audio *csg, uint8_t addr, uint8_t data) {

	struct dfx_audio_private *csg_ = (struct dfx_audio_private *)csg;
	struct dfx_native_audio_channel *ch = &csg_->nat_channel[(addr >> 2) & 3];

	switch(addr & 3) {
	case 0x00:
		ch->freq_h = data;
		break;
	case 0x01:
		ch->freq = (ch->freq_h << 8) | data;
		break;
	case 0x02:
		ch->vol = data;
		break;
	default:
		if (data & 0x80) {
			ch->type = 1 + (data == 0xff);
			unsigned temp = data & (DFX_DDS_LUTS-1);
			if (ch->dds_wave_no != temp) {
				ch->dds_wave_no = temp;
				// perhaps perform phase reset here
			}
		} else {
			ch->type = 0;
			ch->duty = ((data & 0x7f) + 1) << DUTY_SHIFT;
		}
	}
}

// write to dfx native audio wave table
void dfx_audio_write_dds_lut(struct dfx_audio *csg, int dds_no, int dds_index, uint8_t data) {
	struct dfx_audio_private *csg_ = (struct dfx_audio_private *)csg;
	csg_->dfx_dds_lut[dds_no & (DFX_DDS_LUTS-1)][dds_index & DFX_DDS_MASK] = data;
}


float dfx_audio_get_audio(void *sptr, uint32_t tick, int nframes, float *buf) {
	struct dfx_audio_private *csg_ = sptr;
	struct dfx_audio *csg = &csg_->public;

	if (csg_->callback_fn) {
		csg_->callback_fn(csg_->callback_fn_context);
	}

	int nticks = csg_->nticks + tick_delta(tick, csg_->last_fragment_tick);
	csg_->last_fragment_tick = tick;

	float output = csg_->filter->output;
	float new_output = output;

	// if previous call overran
	if (csg_->overrun && nframes > 0) {
		if (buf) {
			*(buf++) = output;
		}
		nframes--;
		csg_->overrun = 0;
	}

	while (nticks > 0) {

		// framerate will *always* be less than refrate, so this is a
		// simple test.  allow for 1 overrun sample.
		csg_->frameerror += csg_->framerate;
		if (csg_->frameerror >= csg_->refrate) {
			csg_->frameerror -= csg_->refrate;
			if (nframes > 0) {
				if (buf) {
					*(buf++) = output;
				}
				nframes--;
			} else {
				csg_->overrun = 1;
			}
		}

		// tickrate may be higher than refrate: calculate remainder.
		csg_->tickerror += csg_->tickrate;
		int dtick = csg_->tickerror / csg_->refrate;
		if (dtick > 0) {
			nticks -= dtick;
			csg_->tickerror -= (dtick * csg_->refrate);
		}

		if (csg_->sn76489) {

			// noise is either clocked by independent frequency select, or
			// by the output of tone generator 3
			bool noise_clock = 0;

			// tone generators 1, 2, 3
			for (int c = 0; c < 3; c++) {
				bool state = csg_->sn_state[c] & 1;
				if (--csg_->sn_counter[c] == 0) {
					state = !state;
					csg_->sn_counter[c] = csg_->sn_frequency[c];
					csg_->sn_state[c] = state;
					csg_->sn_level[c] = csg_->sn_amplitude[c][state];
					if (c == 2 && csg_->sn_noise_tone3) {
						// noise channel clocked from tone3
						noise_clock = state;
					}
				}
			}

			if (!csg_->sn_noise_tone3) {
				// noise channel clocked independently
				if (--csg_->sn_counter[3] == 0) {
					csg_->sn_nstate = !csg_->sn_nstate;
					csg_->sn_counter[3] = csg_->sn_frequency[3];
					noise_clock = csg_->sn_nstate;
				}
			}

			if (noise_clock) {
				// input transition to high clocks the LFSR
				csg_->sn_noise_lfsr = (csg_->sn_noise_lfsr >> 1) |
							((unsigned)(csg_->sn_noise_white
							? u32_parity(csg_->sn_noise_lfsr & csg_->sn_lfsr_taps)
					     : (csg_->sn_noise_lfsr & 1)) << csg_->sn_lfsr_top_bit);
				bool state = csg_->sn_noise_lfsr & 1;
				csg_->sn_state[3] = state;
				csg_->sn_level[3] = csg_->sn_amplitude[3][state];
			}

			// sum the output channels
			new_output = csg_->sn_level[0] + csg_->sn_level[1] +
						csg_->sn_level[2] + csg_->sn_level[3];

		} else {
			// native audio

			int i_output = 0;

			for (int c=0; c<4; c++) {
				struct dfx_native_audio_channel *ch = &csg_->nat_channel[c];

				switch(ch->type) {
				case 0:	// polyBlep pulse waveform
					if(ch->phase >= ch->phase_thr) {
						switch(ch->blep_state) {
						case 0:
							ch->cur_op = polyblep_lut[BLEP_LUT_SIZE - ch->t_blep - 1];
							ch->blep_state = 1;
							break;
						case 1:
							ch->cur_op = 127;
							ch->phase_thr = ch->duty;
							ch->blep_state = 2;
							break;
						case 2:
							ch->t_blep = BLEP_LUT_SIZE * (ch->phase - ch->phase_thr) / ch->freq;
							ch->t_blep &= (BLEP_LUT_SIZE-1);
							ch->cur_op = polyblep_lut[ch->t_blep];
							ch->phase_thr = 0;
							ch->blep_state = 3;
							break;
						case 3:
							ch->cur_op = -polyblep_lut[BLEP_LUT_SIZE - ch->t_blep - 1];
							ch->blep_state = 4;
							break;
						case 4:
							ch->cur_op = -127;
							ch->phase_thr = PHASE_COUNTER_PERIOD;
							ch->blep_state = 5;
							break;
						default:
							ch->t_blep = BLEP_LUT_SIZE * (ch->phase - ch->phase_thr) / ch->freq;
							ch->t_blep &= (BLEP_LUT_SIZE-1);
							ch->phase &= PHASE_COUNTER_MASK;
							ch->cur_op = -polyblep_lut[ch->t_blep];
							ch->phase_thr = 0;
							ch->blep_state = 0;
						}
					}
					i_output += ch->cur_op * ch->vol >> 7;
					break;

				case 1:	// dds waveform
					ch->phase &= PHASE_COUNTER_MASK;
					if(ch->phase < ch->freq) {
						// synchronise waveform changes at zero phase to reduce clicking
						ch->dds_wave_no_sync = ch->dds_wave_no;
						ch->vol_sync = ch->vol;
					}
					i_output += (csg_->dfx_dds_lut[ch->dds_wave_no_sync][ch->phase >> DDS_SHIFT] * ch->vol_sync) >> 7;
					break;

				default: // noise
					if (ch->phase & 0x10000) {
						ch->phase &= 0xffff;
						ch->lfsr_op = -(ch->lfsr & 1);
						ch->lfsr >>= 1;
						ch->lfsr ^= ch->lfsr_op & 0xd008; // pretty decent lfsr for noise
					}
					i_output += ((ch->lfsr_op << 1) + 1) * ch->vol;
				}

				ch->phase = (ch->phase + ch->freq);
			}
			new_output = (float)i_output * (1.0 / 600.0);
		}

		output = filter_iir_apply(csg_->filter, new_output);
	}

	csg_->nticks = nticks;

	// in case of underrun
	if (buf) {
		while (nframes > 0) {
			*(buf++) = output;
			nframes--;
		}
	}

	// return final unfiltered output value
	return new_output;
}


// register a callback function to be called each time dfx_audio_get_audio() runs
void dfx_audio_set_callback_fn(struct dfx_audio *csg, dfx_audio_callback_fn callback_fn, void *context) {
	struct dfx_audio_private *csg_ = (struct dfx_audio_private *)csg;
	csg_->callback_fn = callback_fn;
	csg_->callback_fn_context = context;
}
