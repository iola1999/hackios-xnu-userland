/*
 * irtool: the infrared LED through /dev/annibale-ir.
 *
 * usage: irtool probe                         look at the hardware without lighting anything
 *        irtool status                        the last frame's numbers
 *        irtool keys                          the names of the keys
 *        irtool list                          list all built-in device brands and presets
 *        irtool tv KEY [FRAMES]               a Xiaomi television's key; FRAMES (1 to 18) in a row
 *        irtool box N KEY                     a China Mobile set-top box's key (code set 1 to 8)
 *        irtool preset BRAND[:N] KEY          send a key from any catalog brand (1-based scheme N)
 *        irtool ac BRAND[:N] off | swing | MODE TEMP [FAN] [swing]
 *        irtool mitv ADDRESS COMMAND [FRAMES] any code in Xiaomi's protocol, in hex
 *        irtool nec B0 B1 B2 B3               any NEC code, in hex
 *        irtool necx B0 B1 B2 B3              any NECx / Samsung32 code, in hex
 *        irtool sirc BITS ADDR CMD [FRAMES]   Sony SIRC 12/15/20-bit code, addr & cmd in hex
 *        irtool rc5 ADDR CMD [TOGGLE]         Philips RC5/RC5X code, addr & cmd in hex
 *        irtool raw HZ US...                  on, off, on, ... in microseconds
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "ir_db.h"

static int
usage(void)
{
	fprintf(stderr,
	    "usage: irtool probe | status | keys | list | tv KEY [FRAMES] | box N KEY |\n"
	    "              preset BRAND[:N] KEY | ac BRAND[:N] off|swing|MODE TEMP [FAN] [swing] |\n"
	    "              mitv ADDR CMD [FRAMES] | nec B0 B1 B2 B3 | necx B0 B1 B2 B3 |\n"
	    "              sirc BITS ADDR CMD [FRAMES] | rc5 ADDR CMD [TOGGLE] | raw HZ US...\n");
	return 2;
}

/* A number of `base` between `low` and `high`, or the end of the program. */
static uint32_t
number(const char *text, int base, unsigned long low, unsigned long high)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, base);
	if (errno != 0 || end == text || *end != '\0' || text[0] == '-' || value < low || value > high) {
		fprintf(stderr, "irtool: %s is not a number from %lu to %lu\n", text, low, high);
		exit(2);
	}
	return (uint32_t)value;
}

static enum ir_key
key_named(const char *name)
{
	for (int key = 0; key < IR_KEYS; key++) {
		if (strcmp(name, ir_key_names[key]) == 0) {
			return (enum ir_key)key;
		}
	}
	fprintf(stderr, "irtool: no key %s (see irtool keys)\n", name);
	exit(2);
}

static const struct ir_brand *
parse_brand_spec(const char *spec, unsigned *index_out)
{
	const char *colon = strchr(spec, ':');
	char id_buf[64];
	const struct ir_brand *brand;
	unsigned idx = 0;

	if (colon != NULL) {
		size_t len = (size_t)(colon - spec);
		if (len == 0 || len >= sizeof(id_buf)) {
			fprintf(stderr, "irtool: invalid brand spec %s\n", spec);
			exit(2);
		}
		memcpy(id_buf, spec, len);
		id_buf[len] = '\0';
		brand = ir_brand_by_id(id_buf);
	} else {
		brand = ir_brand_by_id(spec);
	}
	if (brand == NULL) {
		fprintf(stderr, "irtool: unknown brand %s (see irtool list)\n", spec);
		exit(2);
	}
	if (colon != NULL) {
		idx = number(colon + 1, 10, 1, brand->preset_count) - 1u;
	}
	*index_out = idx;
	return brand;
}

static enum ir_ac_mode
ac_mode_named(const char *name)
{
	if (strcmp(name, "cool") == 0) { return IR_AC_COOL; }
	if (strcmp(name, "heat") == 0) { return IR_AC_HEAT; }
	if (strcmp(name, "dry") == 0)  { return IR_AC_DRY; }
	if (strcmp(name, "fan") == 0)  { return IR_AC_FAN; }
	if (strcmp(name, "auto") == 0) { return IR_AC_AUTO; }
	fprintf(stderr, "irtool: unknown AC mode %s (expected cool|heat|dry|fan|auto)\n", name);
	exit(2);
}

static enum ir_ac_fan
ac_fan_named(const char *name)
{
	if (strcmp(name, "auto") == 0) { return IR_AC_FAN_AUTO; }
	if (strcmp(name, "low") == 0)  { return IR_AC_FAN_LOW; }
	if (strcmp(name, "med") == 0)  { return IR_AC_FAN_MED; }
	if (strcmp(name, "high") == 0) { return IR_AC_FAN_HIGH; }
	fprintf(stderr, "irtool: unknown AC fan %s (expected auto|low|med|high)\n", name);
	exit(2);
}

static void
list_brands(void)
{
	for (unsigned c = 0; c < IR_CATEGORIES; c++) {
		printf("[%s] %s\n", ir_category_ids[c], ir_category_names[c]);
		for (unsigned i = 0; i < IR_BRANDS_COUNT; i++) {
			const struct ir_brand *b = &ir_brands[i];
			if (b->category != (enum ir_category)c) {
				continue;
			}
			printf("  %-15s %-18s (%u %s)\n", b->id, b->title, b->preset_count,
			    b->is_ac ? "AC scheme(s)" : "preset(s)");
		}
	}
}

static void
show(const struct annibale_ir_status *s)
{
	printf("step %u, frames %u, errors %u\n", s->step, s->frames, s->errors);
	printf("found: pins %#x %#x %#x %#x, vote %#x, firmware %#x, fifo off %u, dma on %u\n", s->pins[0], s->pins[1], s->pins[2],
	    s->pins[3], s->clock_vote, s->firmware, s->fifo_off, s->dma_on);
	printf("sources:");
	for (int i = 0; i < 8; i++) {
		printf(" %u", s->source_hz[i]);
	}
	printf("\nclock: %u Hz / %u, carrier %u/%u samples\n", s->engine_hz, s->divider, s->high, s->period);
	printf("last: %u samples, %u words, dma %#x, engine %#x, %u us\n", s->samples, s->words, s->dma_status, s->irq_status,
	    s->elapsed_us);
}

int
main(int argc, char **argv)
{
	struct annibale_ir_frame frame = { 0 };
	struct annibale_ir_status status;
	const char *what = argc > 1 ? argv[1] : "";
	unsigned long request = ANNIBALE_IR_SEND;
	bool known = true;
	int device;

	if (strcmp(what, "keys") == 0) {
		for (int key = 0; key < IR_KEYS; key++) {
			printf("%s%s", ir_key_names[key], key + 1 < IR_KEYS ? " " : "\n");
		}
		return 0;
	}
	if (strcmp(what, "list") == 0 && argc == 2) {
		list_brands();
		return 0;
	}
	if (strcmp(what, "probe") == 0 && argc == 2) {
		request = ANNIBALE_IR_PROBE;
	} else if (strcmp(what, "status") == 0 && argc == 2) {
		request = ANNIBALE_IR_STATUS;
	} else if (strcmp(what, "tv") == 0 && (argc == 3 || argc == 4)) {
		enum ir_key key = key_named(argv[2]);

		known = ir_tv_frame(&frame, key);
		if (argc == 4) {
			ir_mitv(&frame, key == IR_POWER ? 0x3c : 0x86, (uint8_t)ir_tv_codes[key], number(argv[3], 10, 1, 18));
		}
	} else if (strcmp(what, "box") == 0 && argc == 4) {
		known = ir_box_frame(&frame, number(argv[2], 10, 1, IR_BOXES) - 1, key_named(argv[3]), false);
	} else if (strcmp(what, "preset") == 0 && argc == 4) {
		unsigned idx = 0;
		const struct ir_brand *brand = parse_brand_spec(argv[2], &idx);
		const struct ir_preset *preset = ir_preset_for(brand, idx);

		if (preset == NULL) {
			fprintf(stderr, "irtool: %s is an air conditioner; use 'irtool ac'\n", brand->id);
			return 2;
		}
		known = ir_preset_frame(&frame, preset, key_named(argv[3]), false, false);
	} else if (strcmp(what, "ac") == 0 && argc >= 4 && argc <= 7) {
		unsigned idx = 0;
		const struct ir_brand *brand = parse_brand_spec(argv[2], &idx);
		const struct ir_ac_preset *preset = ir_ac_preset_for(brand, idx);
		struct ir_ac_state st = { .power = true, .mode = IR_AC_COOL, .temp_c = 26, .fan = IR_AC_FAN_AUTO, .swing = false };
		bool swing_toggle = false;

		if (preset == NULL) {
			fprintf(stderr, "irtool: %s is not an air conditioner; use 'irtool preset'\n", brand->id);
			return 2;
		}
		if (argc == 4 && strcmp(argv[3], "off") == 0) {
			st.power = false;
		} else if (argc == 4 && strcmp(argv[3], "swing") == 0) {
			st.swing = true;
			swing_toggle = true;
		} else if (argc >= 5) {
			st.mode = ac_mode_named(argv[3]);
			st.temp_c = (uint8_t)number(argv[4], 10, ir_ac_min_temp(preset->proto), ir_ac_max_temp(preset->proto));
			if (argc >= 6) {
				if (strcmp(argv[5], "swing") == 0 && argc == 6) {
					st.swing = true;
				} else {
					st.fan = ac_fan_named(argv[5]);
				}
			}
			if (argc == 7) {
				if (strcmp(argv[6], "swing") != 0) {
					return usage();
				}
				st.swing = true;
			}
			if (st.swing && preset->proto == IR_AC_COOLIX) {
				fprintf(stderr, "irtool: Coolix sends swing as a standalone command; use 'irtool ac %s swing'\n", argv[2]);
				return 2;
			}
		} else {
			return usage();
		}
		ir_ac_frame(&frame, preset->proto, &st, swing_toggle);
	} else if (strcmp(what, "mitv") == 0 && (argc == 4 || argc == 5)) {
		ir_mitv(&frame, (uint8_t)number(argv[2], 16, 0, 255), (uint8_t)number(argv[3], 16, 0, 255),
		    argc == 5 ? number(argv[4], 10, 1, 18) : 3);
	} else if ((strcmp(what, "nec") == 0 || strcmp(what, "necx") == 0) && argc == 6) {
		uint8_t bytes[4];

		for (int i = 0; i < 4; i++) {
			bytes[i] = (uint8_t)number(argv[2 + i], 16, 0, 255);
		}
		if (strcmp(what, "necx") == 0) {
			ir_necx(&frame, bytes);
		} else {
			ir_nec(&frame, bytes);
		}
	} else if (strcmp(what, "sirc") == 0 && (argc == 5 || argc == 6)) {
		uint32_t bits = number(argv[2], 10, 12, 20);
		if (bits != 12 && bits != 15 && bits != 20) {
			fprintf(stderr, "irtool: SIRC bits must be 12, 15, or 20\n");
			return 2;
		}
		ir_sirc(&frame, (uint16_t)number(argv[3], 16, 0, 0x1fff), (uint8_t)number(argv[4], 16, 0, 0x7f),
		    bits, argc == 6 ? number(argv[5], 10, 1, 8) : 3);
	} else if (strcmp(what, "rc5") == 0 && (argc == 4 || argc == 5)) {
		ir_rc5(&frame, (uint8_t)number(argv[2], 16, 0, 0x1f), (uint8_t)number(argv[3], 16, 0, 0x7f),
		    argc == 5 ? number(argv[4], 10, 0, 1) != 0 : false);
	} else if (strcmp(what, "raw") == 0 && argc >= 4 && argc - 3 <= (int)ANNIBALE_IR_TIMES_MAX) {
		frame.carrier_hz = number(argv[2], 10, ANNIBALE_IR_CARRIER_MIN, ANNIBALE_IR_CARRIER_MAX);
		for (int i = 3; i < argc; i++) {
			frame.times_us[frame.count++] = number(argv[i], 10, ANNIBALE_IR_TIME_MIN, ANNIBALE_IR_TOTAL_MAX);
		}
	} else {
		return usage();
	}
	if (!known) {
		fprintf(stderr, "irtool: the code of that key is not known\n");
		return 1;
	}

	device = open(ANNIBALE_IR_DEVICE, O_RDWR);
	if (device < 0) {
		fprintf(stderr, "irtool: %s: %s\n", ANNIBALE_IR_DEVICE, strerror(errno));
		return 1;
	}
	if (request == ANNIBALE_IR_SEND) {
		int error = ioctl(device, ANNIBALE_IR_SEND, &frame) != 0 ? errno : 0;

		printf("irtool: %s\n", error != 0 ? strerror(error) : "sent");
		if (ioctl(device, ANNIBALE_IR_STATUS, &status) == 0) {
			show(&status);
		}
		return error != 0;
	}
	if (ioctl(device, request, &status) != 0) {
		fprintf(stderr, "irtool: %s\n", strerror(errno));
		return 1;
	}
	show(&status);
	return status.step > ANNIBALE_IR_STEP_OK;
}
