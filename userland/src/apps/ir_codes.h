/*
 * Remote control codes as the on and off times /dev/annibale-ir takes, for irtool.c and ir_app.m.
 * Where the codes come from: docs/plan/2026-12-25-ir-remote-app-design.md (3 and 4) in the top-level repository.
 */
#ifndef IR_CODES_H
#define IR_CODES_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "annibale_ir.h"

enum ir_key {
	IR_POWER, IR_UP, IR_DOWN, IR_LEFT, IR_RIGHT, IR_OK, IR_BACK, IR_HOME, IR_MENU, IR_VOLUME_UP, IR_VOLUME_DOWN,
	IR_MUTE, IR_SOURCE, IR_SETTINGS, IR_CHANNEL_UP, IR_CHANNEL_DOWN,
	IR_0, IR_1, IR_2, IR_3, IR_4, IR_5, IR_6, IR_7, IR_8, IR_9,
	IR_KEYS
};

static const char *const ir_key_names[IR_KEYS] = {
	"power", "up", "down", "left", "right", "ok", "back", "home", "menu", "vol+", "vol-",
	"mute", "source", "settings", "ch+", "ch-", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
};

/* A command as the tables keep it: 0 where the key is not known, otherwise the code with bit 8 set. */
#define IR_CODE(command)        (0x100u | (command))

/* Xiaomi's televisions: address 0x86, but 0x3c for the power key. */
static const uint16_t ir_tv_codes[IR_KEYS] = {
	[IR_POWER] = IR_CODE(0xcc), [IR_UP] = IR_CODE(0x05), [IR_DOWN] = IR_CODE(0x06), [IR_LEFT] = IR_CODE(0x0b),
	[IR_RIGHT] = IR_CODE(0x0c), [IR_OK] = IR_CODE(0x0d), [IR_BACK] = IR_CODE(0x07), [IR_HOME] = IR_CODE(0x08),
	[IR_MENU] = IR_CODE(0x04), [IR_VOLUME_UP] = IR_CODE(0x0e), [IR_VOLUME_DOWN] = IR_CODE(0x0f),
	[IR_MUTE] = IR_CODE(0xa1), [IR_SOURCE] = IR_CODE(0x01), [IR_SETTINGS] = IR_CODE(0xa4),
	[IR_0] = IR_CODE(0xca), [IR_1] = IR_CODE(0xc1), [IR_2] = IR_CODE(0xc2), [IR_3] = IR_CODE(0xc3),
	[IR_4] = IR_CODE(0xc4), [IR_5] = IR_CODE(0xc5), [IR_6] = IR_CODE(0xc6), [IR_7] = IR_CODE(0xc7),
	[IR_8] = IR_CODE(0xc8), [IR_9] = IR_CODE(0xc9),
};

/* China Mobile's set-top boxes, NEC: which of these a box listens to has to be tried. */
struct ir_box {
	uint8_t address[2];
	uint16_t codes[IR_KEYS];
};

#define IR_BOX_ARROWS \
	[IR_POWER] = IR_CODE(0xdc), [IR_UP] = IR_CODE(0xca), [IR_DOWN] = IR_CODE(0xd2), [IR_LEFT] = IR_CODE(0x99), \
	[IR_RIGHT] = IR_CODE(0xc1), [IR_OK] = IR_CODE(0xce), [IR_VOLUME_UP] = IR_CODE(0x80), [IR_VOLUME_DOWN] = IR_CODE(0x81)
#define IR_BOX_FEW \
	[IR_POWER] = IR_CODE(0xdc), [IR_UP] = IR_CODE(0xca), [IR_OK] = IR_CODE(0xce)

static const struct ir_box ir_boxes[] = {
	{ { 0x22, 0xdd }, { IR_BOX_ARROWS, [IR_BACK] = IR_CODE(0x95), [IR_MENU] = IR_CODE(0x82), [IR_HOME] = IR_CODE(0x88),
	    [IR_MUTE] = IR_CODE(0x9c), [IR_SETTINGS] = IR_CODE(0x8d), [IR_CHANNEL_UP] = IR_CODE(0x85),
	    [IR_CHANNEL_DOWN] = IR_CODE(0x86), [IR_0] = IR_CODE(0x87), [IR_1] = IR_CODE(0x92), [IR_2] = IR_CODE(0x93),
	    [IR_3] = IR_CODE(0xcc), [IR_4] = IR_CODE(0x8e), [IR_5] = IR_CODE(0x8f), [IR_6] = IR_CODE(0xc8),
	    [IR_7] = IR_CODE(0x8a), [IR_8] = IR_CODE(0x8b), [IR_9] = IR_CODE(0xc4) } },
	{ { 0xb3, 0x4c }, { IR_BOX_ARROWS, [IR_BACK] = IR_CODE(0xc5), [IR_MENU] = IR_CODE(0x82), [IR_HOME] = IR_CODE(0x88) } },
	{ { 0xb2, 0x4d }, { IR_BOX_ARROWS, [IR_BACK] = IR_CODE(0xc5), [IR_MENU] = IR_CODE(0x88) } },
	{ { 0x00, 0xff }, { [IR_POWER] = IR_CODE(0x18), [IR_UP] = IR_CODE(0x46), [IR_DOWN] = IR_CODE(0x16),
	    [IR_LEFT] = IR_CODE(0x47), [IR_RIGHT] = IR_CODE(0x15), [IR_OK] = IR_CODE(0x55), [IR_BACK] = IR_CODE(0x40),
	    [IR_MENU] = IR_CODE(0x04), [IR_HOME] = IR_CODE(0x4e), [IR_VOLUME_UP] = IR_CODE(0x14),
	    [IR_VOLUME_DOWN] = IR_CODE(0x10) } },
	/* boxes of the same family sold under other names: enough to find out whether one answers */
	{ { 0x01, 0xfd }, { IR_BOX_FEW } },
	{ { 0x00, 0xff }, { IR_BOX_FEW } },
	{ { 0xb1, 0x4e }, { IR_BOX_FEW } },
	{ { 0x3b, 0xc4 }, { IR_BOX_FEW } },
};
#define IR_BOXES                ((unsigned)(sizeof(ir_boxes) / sizeof(ir_boxes[0])))

/* ---- protocols ---- */

#define IR_MITV_FRAME           24u             /* times in a frame, its gap included */

/*
 * Xiaomi: two bits in the length of a gap, address, command and the XOR of their four nibbles, high bits first
 * ({36k,290,msb}<2,-2|2,-3|2,-4|2,-5>(1000u,-2,D:8,F:8,C:4,2,-12500u)). A key is a few frames in a row.
 */
static inline void
ir_mitv(struct annibale_ir_frame *out, uint8_t address, uint8_t command, unsigned frames)
{
	uint32_t check = (uint32_t)((address >> 4) ^ (address & 15) ^ (command >> 4) ^ (command & 15));
	uint32_t bits = (uint32_t)address << 12 | (uint32_t)command << 4 | check;
	uint32_t *t = out->times_us;

	memset(out, 0, sizeof(*out));
	out->carrier_hz = 38000;
	for (unsigned frame = 0; frame < frames && out->count + IR_MITV_FRAME <= ANNIBALE_IR_TIMES_MAX; frame++) {
		*t++ = 1000;
		*t++ = 580;
		for (int shift = 18; shift >= 0; shift -= 2) {
			*t++ = 580;
			*t++ = 580 + 290 * (bits >> shift & 3);
		}
		*t++ = 580;
		*t++ = 12500;
		out->count += IR_MITV_FRAME;
	}
}

/* The rest of the 108 ms a NEC frame or repeat has to itself. */
static inline void
ir_nec_gap(struct annibale_ir_frame *out)
{
	uint32_t total = 0;

	for (uint32_t i = 0; i < out->count; i++) {
		total += out->times_us[i];
	}
	out->times_us[out->count++] = 108000 - total;
}

/* NEC: four bytes, low bits first. */
static inline void
ir_nec(struct annibale_ir_frame *out, const uint8_t bytes[4])
{
	uint32_t *t = out->times_us;

	memset(out, 0, sizeof(*out));
	out->carrier_hz = 38000;
	*t++ = 9000;
	*t++ = 4500;
	for (unsigned i = 0; i < 32; i++) {
		*t++ = 560;
		*t++ = (bytes[i / 8] >> (i % 8) & 1) ? 1690 : 560;
	}
	*t++ = 560;
	out->count = 67;
	ir_nec_gap(out);
}

static inline void
ir_nec_repeat(struct annibale_ir_frame *out)
{
	memset(out, 0, sizeof(*out));
	out->carrier_hz = 38000;
	out->times_us[0] = 9000;
	out->times_us[1] = 2250;
	out->times_us[2] = 560;
	out->count = 3;
	ir_nec_gap(out);
}

/* ---- keys ---- */

/* The frame of a television's key, or of what follows while it is held; false if there is no such key. */
static inline bool
ir_tv_frame(struct annibale_ir_frame *out, enum ir_key key)
{
	uint16_t code = ir_tv_codes[key];

	/* the remote itself sends the power key for longer than the others */
	ir_mitv(out, key == IR_POWER ? 0x3c : 0x86, (uint8_t)code, key == IR_POWER ? 8 : 3);
	return code != 0;
}

static inline bool
ir_box_frame(struct annibale_ir_frame *out, unsigned box, enum ir_key key, bool held)
{
	const struct ir_box *b = &ir_boxes[box];
	uint8_t command = (uint8_t)b->codes[key];
	const uint8_t bytes[4] = { b->address[0], b->address[1], command, (uint8_t)~command };

	if (held) {
		ir_nec_repeat(out);
	} else {
		ir_nec(out, bytes);
	}
	return b->codes[key] != 0;
}

/* Keys that go on while they are held. */
static inline bool
ir_key_repeats(enum ir_key key)
{
	return (key >= IR_UP && key <= IR_RIGHT) || key == IR_VOLUME_UP || key == IR_VOLUME_DOWN || key == IR_CHANNEL_UP ||
	    key == IR_CHANNEL_DOWN;
}

#endif /* IR_CODES_H */
