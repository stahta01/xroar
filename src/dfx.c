/** \file
 *
 *  \brief DragonFX cartridge support.
 *
 *  \copyright Copyright 2026 Stewart Orchard
 *
 *  \copyright Copyright 2018-2026 Ciaran Anscomb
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
 *  Stewart Orchard's DragonFX cartridge.  Provides bank-switched ROM,
 *  ROM disk, native audio and SN76489 sound chip emulation
 *
 *  \par Sources
 *
 *  DragonFX  (todo: add link to DragonFX repo when it goes public)
 *
 */


/*
 * DragonFX emulation notes:
 * 
 * The 'hardware' is itself an emulation running on a Pi Pico 2,
 * connecting via the cartridge port.
 * Registers are mapped via the P2 select line (0xff40-0xff5f)
 * ROM is mapped via the R2 select line (0xc000 - 0xfeff)
 * Audio via the cartridge sound line
 * 
 * Main features provided by the DragonFX firmware: 
 * - 16 x 16K rom banks
 * - 2MB rom disk
 * - 4 channel native audio with variable duty pulse, dds waveforms and noise
 * - SN76489 emulation, 15 or 16 bit noise lfsr, three clock rates
 * 
 * The rom banks are restored from flash to ram on reset.
 * The rom image in ram may be overwritten by copying
 * sectors from the rom disk or rom image in flash.
 * 
 */


#include "top-config.h"

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "array.h"
#include "xalloc.h"

#include "ui.h"
#include "cart.h"
#include "events.h"
#include "fs.h"
#include "logging.h"
#include "part.h"
#include "rombank.h"
#include "serialise.h"
#include "dfx_audio.h"
#include "sound.h"
#include "becker.h"


// firmware version
#define DFX_FW_VERSION 1


// dfx rom geometry
#define DFX_ROM_BANKS 16
#define DFX_ROM_BANK_SIZE_BYTES 16384
#define DFX_ROM_IMAGE_SIZE_BYTES (DFX_ROM_BANKS*DFX_ROM_BANK_SIZE_BYTES)
#define DFX_ROMDISK_SIZE_BYTES 2048*1024

// feature IDs
#define DFX_FT_DISK_STREAM 1
#define DFX_FT_DISK_XFER 2
#define DFX_FT_DDS_LUT_WRITE 3


struct dfx {
	struct cart cart;
	struct dfx_audio *csg;
	struct sound_interface *snd;
	char *romdisk_filename;
	uint8_t *romdisk;
	uint8_t *rom_in_ram;
	uint32_t rom_bank;
	uint32_t rom_bank_mask;
	uint32_t rom_bank_offset;
	uint32_t feature_id;
	uint32_t disk_op_start_tick;
	char *disk_sector_src;
	char *disk_sector_dst;
	// rom disk stream feature state
	uint32_t stream_pos_h;
	uint32_t stream_pos;
	bool stream_busy;
	// rom disk sector copy feature state
	uint32_t source_offset_h;
	uint32_t source_offset;
	uint32_t dest_offset_h;
	bool sector_busy;
	// dds lut write feature state
	uint32_t dds_no;
	uint32_t dds_index;
	
	int msgr_client_id;  // messenger client id
	struct becker *becker;
};


#define DFX_SER_ROMDISK_FILENAME (2)
#define DFX_SER_ROM_IN_RAM (3)

static const struct ser_struct ser_struct_dfx[] = {
	SER_ID_STRUCT_NEST(1, &cart_ser_struct_data),
	SER_ID_STRUCT_UNHANDLED(DFX_SER_ROMDISK_FILENAME),
	SER_ID_STRUCT_UNHANDLED(DFX_SER_ROM_IN_RAM),
	SER_ID_STRUCT_ELEM(4, struct dfx, rom_bank),
	SER_ID_STRUCT_ELEM(5, struct dfx, rom_bank_offset),
	SER_ID_STRUCT_ELEM(6, struct dfx, feature_id),
	SER_ID_STRUCT_ELEM(7, struct dfx, disk_op_start_tick),
	SER_ID_STRUCT_ELEM(8, struct dfx, disk_sector_src),
	SER_ID_STRUCT_ELEM(9, struct dfx, disk_sector_dst),
	SER_ID_STRUCT_ELEM(10, struct dfx, stream_pos_h),
	SER_ID_STRUCT_ELEM(11, struct dfx, stream_pos),
	SER_ID_STRUCT_ELEM(12, struct dfx, stream_busy),
	SER_ID_STRUCT_ELEM(13, struct dfx, source_offset_h),
	SER_ID_STRUCT_ELEM(14, struct dfx, source_offset),
	SER_ID_STRUCT_ELEM(15, struct dfx, dest_offset_h),
	SER_ID_STRUCT_ELEM(16, struct dfx, sector_busy),
	SER_ID_STRUCT_ELEM(17, struct dfx, dds_no),
	SER_ID_STRUCT_ELEM(18, struct dfx, dds_index),
};

static bool dfx_read_elem(void *sptr, struct ser_handle *sh, int tag);
static bool dfx_write_elem(void *sptr, struct ser_handle *sh, int tag);

static const struct ser_struct_data dfx_ser_struct_data = {
	.elems = ser_struct_dfx,
	.num_elems = ARRAY_N_ELEMENTS(ser_struct_dfx),
	.read_elem = dfx_read_elem,
	.write_elem = dfx_write_elem,
};

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

static void dfx_attach(struct cart *c);
static void dfx_detach(struct cart *c);
static uint8_t dfx_read(struct cart *, uint16_t A, bool P2, bool R2, uint8_t D);
static uint8_t dfx_write(struct cart *, uint16_t A, bool P2, bool R2, uint8_t D);
static void dfx_reset(struct cart *c, bool hard);
static bool dfx_has_interface(struct cart *c, const char *ifname);
static void dfx_attach_interface(struct cart *c, const char *ifname, void *intf);
static void dfx_ui_set_hd_filename(void *, int tag, void *smsg);

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// DFX part creation

static struct part *dfx_allocate(void);
static void dfx_initialise(struct part *p, void *options);
static bool dfx_finish(struct part *p);
static void dfx_free(struct part *p);
static int dfx_load_rom_image(void *rom, const char *descrip, const char *filename, off_t rom_size);


static const struct partdb_entry_funcs dfx_funcs = {
	.allocate = dfx_allocate,
	.initialise = dfx_initialise,
	.finish = dfx_finish,
	.free = dfx_free,

	.ser_struct_data = &dfx_ser_struct_data,

	.is_a = dragon_cart_is_a,
};

const struct cart_partdb_entry dfx_part = { .partdb_entry = { .name = "dfx", .description = "Stewart Orchard | DragonFX", .funcs = &dfx_funcs } };

static struct part *dfx_allocate(void) {
	struct dfx *dfx = part_new(sizeof(*dfx));
	struct cart *c = &dfx->cart;
	struct part *p = &c->part;

	*dfx = (struct dfx){0};

	cart_rom_init(c);
	
	dfx->romdisk = xmalloc(DFX_ROMDISK_SIZE_BYTES);
	dfx->rom_in_ram = xmalloc(DFX_ROM_IMAGE_SIZE_BYTES);

	c->attach = dfx_attach;
	c->detach = dfx_detach;
	c->read = dfx_read;
	c->write = dfx_write;
	c->reset = dfx_reset;
	c->has_interface = dfx_has_interface;
	c->attach_interface = dfx_attach_interface;

	return p;
}

static void dfx_initialise(struct part *p, void *options) {
	cart_rom_initialise(p, options);
	struct dfx *dfx = (struct dfx *)p;
	memset(dfx->romdisk, 0xff, DFX_ROMDISK_SIZE_BYTES);
	memset(dfx->rom_in_ram, 0xff, DFX_ROM_IMAGE_SIZE_BYTES);
	part_add_component(p, part_create("dfx_audio", NULL), "CSG");
}

void dfx_status_update_fn(struct dfx *dfx);


static bool dfx_finish(struct part *p) {
	struct dfx *dfx = (struct dfx *)p;
	struct cart *c = &dfx->cart;

	// Find attached parts
	dfx->csg = (struct dfx_audio *)part_component_by_id_is_a(p, "CSG", "dfx_audio");

	// Check all required parts are attached
	if (dfx->csg == NULL) {
		return 0;
	}

	if (c->config->becker_port) {
		dfx->becker = becker_open();
	}

	if (!cart_rom_finish(p)) {
		return 0;
	}
	
	// get the dfx audio update routine to call our status update routine
	// to avoid tick delta overflow
	dfx_audio_set_callback_fn(dfx->csg, (void *)dfx_status_update_fn, dfx);

	// Join the ui messenger groups we're interested in
	dfx->msgr_client_id = messenger_client_register();
	ui_messenger_join_group(dfx->msgr_client_id, ui_tag_hd_filename, MESSENGER_NOTIFY_DELEGATE(dfx_ui_set_hd_filename, dfx));

	dfx->rom_bank_mask = (c->ROM->slot_size - 1) & 0x3c000;	// todo: is this right?

	return 1;
}

static void dfx_free(struct part *p) {
	struct dfx *dfx = (struct dfx *)p;
	free(dfx->romdisk);
	free(dfx->romdisk_filename);
	free(dfx->rom_in_ram);
	messenger_client_unregister(dfx->msgr_client_id);
	becker_close(dfx->becker);
	cart_rom_free(p);
}


static int dfx_load_rom_image(void *rom, const char *descrip, const char *filename, off_t rom_size) {

	if (!filename) {
		return -1;
	}

	FILE *fd = fopen(filename, "rb");
	if (!fd) {
		LOG_MOD_DEBUG(2, "dfx", "%s %s: %s\n", descrip, filename, strerror(errno));
		return -1;
	}

	off_t file_size = fs_file_size(fd);
	LOG_MOD_DEBUG(2, "dfx", "opened: %s %s (%lld bytes)\n", descrip, filename, (long long)file_size);

	if (file_size < 0 || file_size > rom_size) {
		fclose(fd);
		return -1;
	}

	memset(rom, 0xff, DFX_ROMDISK_SIZE_BYTES);
	size_t nread = fread(rom, 1, rom_size, fd);
	if (nread == 0) {
		fclose(fd);
		return -1;
	}
	fclose(fd);

	LOG_PAR_MOD_PRINT("dfx", descrip, "%s (%u bytes)\n", filename, file_size);
	return 1;
}


static bool dfx_read_elem(void *sptr, struct ser_handle *sh, int tag) {
	struct dfx *dfx = sptr;
	switch (tag) {
	case DFX_SER_ROMDISK_FILENAME:
		free(dfx->romdisk_filename);
		dfx->romdisk_filename = ser_read_string(sh);
		if (dfx->romdisk_filename) {
			dfx_load_rom_image(dfx->romdisk, "romdisk", dfx->romdisk_filename, DFX_ROMDISK_SIZE_BYTES);
		}	
		return 1;
	case DFX_SER_ROM_IN_RAM:
		ser_read(sh, dfx->rom_in_ram, DFX_ROM_IMAGE_SIZE_BYTES);
		return 1;
	default:
		return 0;
	}
}

static bool dfx_write_elem(void *sptr, struct ser_handle *sh, int tag) {
	struct dfx *dfx = sptr;
	switch (tag) {
	case DFX_SER_ROMDISK_FILENAME:
		ser_write_string(sh, tag, dfx->romdisk_filename);
		return 1;
	case DFX_SER_ROM_IN_RAM:
		ser_write(sh, tag, dfx->rom_in_ram, DFX_ROM_IMAGE_SIZE_BYTES);
		return 1;
	default:
		return 0;
	}
}

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

static void dfx_ui_set_hd_filename(void *sptr, int tag, void *smsg) {
	struct dfx *dfx = sptr;
	struct ui_state_message *uimsg = smsg;
	assert(tag == ui_tag_hd_filename);
	int drive = uimsg->value;
	if (drive != 0) {
		return;
	}
	if (uimsg->data) {
		const char *filename = uimsg->data;
		free(dfx->romdisk_filename);
		dfx->romdisk_filename = xstrdup(filename);
		dfx_load_rom_image(dfx->romdisk, "romdisk", filename, DFX_ROMDISK_SIZE_BYTES);
	}
}


static void dfx_reset(struct cart *c, bool hard) {
	struct dfx *dfx = (struct dfx *)c;
	cart_rom_reset(c, hard);
	// copy rom banks from rom to ram
	for (int i=0; i<DFX_ROM_BANKS; i++) {
		unsigned offset = DFX_ROM_BANK_SIZE_BYTES * i;
		void *p = rombank_a8(c->ROM, offset);
		if (p) {
			memcpy(dfx->rom_in_ram + offset, p, DFX_ROM_BANK_SIZE_BYTES);
		}
	}
	dfx->rom_bank = 0;
	dfx->rom_bank_offset = 0;
	dfx->feature_id = 0;
	dfx->stream_pos_h = 0;
	dfx->stream_pos = 0;
	dfx->stream_busy = false;
	dfx->source_offset_h = 0;
	dfx->source_offset = 0;
	dfx->dest_offset_h = 0;
	dfx->sector_busy = false;
	dfx->dds_no = 0;
	dfx->dds_index = 0;
	
	dfx_audio_configure(dfx->csg, 0, dfx->snd->framerate, EVENT_TICK_RATE, event_current_tick);
	if (dfx->becker)
		becker_reset(dfx->becker);
}

static void dfx_attach(struct cart *c) {
	cart_rom_attach(c);
}

static void dfx_detach(struct cart *c) {
	struct dfx *dfx = (struct dfx *)c;
	if (dfx->snd)
		dfx->snd->get_cart_audio.func = NULL;
	if (dfx->becker)
		becker_reset(dfx->becker);
	cart_rom_detach(c);
}

static bool dfx_has_interface(struct cart *c, const char *ifname) {
	return c && (0 == strcmp(ifname, "sound"));
}

static void dfx_attach_interface(struct cart *c, const char *ifname, void *intf) {
	if (!c || (0 != strcmp(ifname, "sound")))
		return;
	struct dfx *dfx = (struct dfx *)c;
	dfx->snd = intf;
	dfx_audio_configure(dfx->csg, -1, dfx->snd->framerate, EVENT_TICK_RATE, event_current_tick);
	dfx->snd->get_cart_audio = DELEGATE_AS3(float, uint32, int, floatp, dfx_audio_get_audio, dfx->csg);
}


static void write_feature_disk_stream(struct dfx *dfx, unsigned addr, unsigned data);
static uint8_t read_feature_disk_stream(struct dfx *dfx);
static void write_feature_disk_sector(struct dfx *dfx, unsigned addr, unsigned data);
static void write_feature_dds_lut(struct dfx *dfx, unsigned addr, unsigned data);


// C integer type-safe delta between two unsigned values that may overflow.
// Depends on 2's-complement behaviour (guaranteed by C99 spec where types are
// available).
static int tick_delta(uint32_t t0, uint32_t t1) {
	uint32_t dt = t0 - t1;
	return *(int32_t *)&dt;
}

static uint8_t dfx_feature_status(struct dfx *dfx) {
	if (!dfx->stream_busy & !dfx->sector_busy) return 0;
	int dt = tick_delta(event_current_tick, dfx->disk_op_start_tick);
	if (dfx->stream_busy && (dt > EVENT_US(160))) {
		dfx->stream_busy = false;
	}
	if (dfx->sector_busy && (dt > EVENT_US(160))) {
		dfx->sector_busy = false;
		memcpy(dfx->disk_sector_dst, dfx->disk_sector_src, 256);
	}
	return (dfx->stream_busy | dfx->sector_busy) & 1;
}


void dfx_status_update_fn(struct dfx *dfx) {
	(void)dfx_feature_status(dfx);
}


static uint8_t dfx_read(struct cart *c, uint16_t A, bool P2, bool R2, uint8_t D) {
	struct dfx *dfx = (struct dfx *)c;

	if (R2) {
		return dfx->rom_in_ram[dfx->rom_bank | (A & 0x3fff)];
	}

	if (!P2) {
		return D;
	}

	(void)dfx_feature_status(dfx);

	switch (A & 0x1f) {
	case 0x01:
		if (dfx->becker) {
			return becker_read_status(dfx->becker);
		}
		break;
	case 0x02:
		if (dfx->becker) {
			return becker_read_data(dfx->becker);
		}
		break;
	case 0x08:
		// todo: returned data should depend on selected feature
		return read_feature_disk_stream(dfx);
	case 0x0f:
		return dfx_feature_status(dfx);
	case 0x1f:
		return DFX_FW_VERSION;
	}
	return D;
}


static uint8_t dfx_write(struct cart *c, uint16_t A, bool P2, bool R2, uint8_t D) {
	struct dfx *dfx = (struct dfx *)c;

	if (R2 || !P2) {
		return D;
	}

	switch (A & 0x1f) {
	case 0:
		// rom bank select
		dfx->rom_bank = (((D + dfx->rom_bank_offset) & 15) << 14) & dfx->rom_bank_mask;
		return D;
	case 1:
		// 76489 sound register
		sound_update(dfx->snd);
		if (dfx->csg) {
			dfx_audio_sn_write(dfx->csg, D);
		}
		return D;
	case 2:
		if (dfx->becker) {
			becker_write_data(dfx->becker, D);
		}
		return D;
	case 3:
		// audio config
		sound_update(dfx->snd);
		if (dfx->csg) {
			dfx_audio_configure(dfx->csg, D, dfx->snd->framerate, EVENT_TICK_RATE, event_current_tick);
		}
		return D;
	case 4:
		// rom bank select offset
		dfx->rom_bank_offset = D & 15;
		return D;
	case 7:
		// feature select
		dfx->feature_id = D;
		return D;
	case 0x8 ... 0xf:
		// feature registers
		switch (dfx->feature_id) {
		case DFX_FT_DISK_STREAM:
			write_feature_disk_stream(dfx, A & 7, D);
			break;
		case DFX_FT_DISK_XFER:
			write_feature_disk_sector(dfx, A & 7, D);
			break;
		case DFX_FT_DDS_LUT_WRITE:
			write_feature_dds_lut(dfx, A & 7, D);
			break;
		}
		return D;
	case 0x10 ... 0x1f:
		// native audio registers
		sound_update(dfx->snd);
		if (dfx->csg) {
			dfx_audio_native_write(dfx->csg, A & 15, D);
		}
		return D;
	default:
		return D;
	}
}

// - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

// dfx feature read/write

// rom disk stream
// write 16 bit LSN to start a stream of data from rom disk.
// stream is then read out one byte at a time.

static void write_feature_disk_stream(struct dfx *dfx, unsigned addr, unsigned data) {
	switch(addr) {
	case 0:
		dfx->stream_pos_h = data << 16;
		break;
	case 1:
		dfx->stream_pos = dfx->stream_pos_h + (data << 8);
		dfx->disk_op_start_tick = event_current_tick;
		dfx->sector_busy = false;	// cancel pending operation
		dfx->stream_busy = true;
		break;
	}
}

// returns a pointer given an offset into the rom disk/rom banks
// (DragonFX rom banks follow immediately after the rom disk)
// It would be easier to index into a single array containing all dfx storage
// but we are taking advantage of xroar's cart rom
static uint8_t *rom_disk_pointer(struct dfx *dfx, unsigned offset) {
	if (offset < DFX_ROMDISK_SIZE_BYTES) {
		return dfx->romdisk + offset;
	}
	offset -= DFX_ROMDISK_SIZE_BYTES;
	if (offset < DFX_ROM_IMAGE_SIZE_BYTES) {
		struct cart *c = (struct cart *)dfx;
		return rombank_a8(c->ROM, offset);
	}
	return NULL;
}

static uint8_t read_feature_disk_stream(struct dfx *dfx) {
	if (dfx->stream_busy) return 0xff;
	uint8_t *p = rom_disk_pointer(dfx, dfx->stream_pos++);
	if (p) {
		return *p;
	}
	return 0xff;
}

// copy sector from rom disk or cart rom to rom image in ram
// write 16 bit source LSN
// write 16 bit destination page (offset into banked rom image in ram)
// one 256 byte sector is copied from source to dest
static void write_feature_disk_sector(struct dfx *dfx, unsigned addr, unsigned data) {
	switch(addr) {
	case 0:
		dfx->source_offset_h = (data << 16);
		break;
	case 1:
		dfx->source_offset = dfx->source_offset_h + (data << 8);
		break;
	case 2:
		dfx->dest_offset_h = (data << 16);
		break;
	case 3:
		dfx->stream_busy = false;	// cancel pending operations
		dfx->sector_busy = false;
		unsigned dest_offset = dfx->dest_offset_h + (data << 8);
		if (dest_offset > (DFX_ROM_IMAGE_SIZE_BYTES - 256)) break;
		dfx->disk_sector_src = rom_disk_pointer(dfx, dfx->source_offset);
		if (dfx->disk_sector_src) {
			dfx->disk_sector_dst = dfx->rom_in_ram + dest_offset;
			dfx->sector_busy = true;
			dfx->disk_op_start_tick = event_current_tick;
			// sector is copied after busy delay
		}
		break;
	}

}


// write to dds wave table
// write waveform entry no. 0-31
// write 512 bytes defining waveform (excess will wrap within selected wave entry)
static void write_feature_dds_lut(struct dfx *dfx, unsigned addr, unsigned data) {
	switch(addr) {
	case 0:
		dfx->dds_no = data;
		dfx->dds_index = 0;
		break;
	default:
		dfx_audio_write_dds_lut(dfx->csg, dfx->dds_no, dfx->dds_index, data);
		break;
	}
}
