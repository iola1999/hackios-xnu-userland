/*
 * annibale_settings_core.c - Strict allowlist/range validation, Dynamic Island
 * geometry invariants, Touch ID FOD packed state, allowlisted NVRAM boot-args
 * serializer/sanitizer, and atomic Apple XML plist persistence.
 */
#include "annibale_settings_core.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "annibale_settings_catalog.inc"

size_t
ann_settings_count(void)
{
	return ANN_SET_COUNT;
}

const struct ann_setting_desc *
ann_settings_desc(enum ann_setting_id id)
{
	if ((unsigned)id >= ANN_SET_COUNT) {
		return NULL;
	}
	return &kCatalog[id];
}

const struct ann_setting_desc *
ann_settings_find(const char *key)
{
	if (key == NULL || key[0] == '\0') {
		return NULL;
	}
	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		if (strcmp(kCatalog[i].key, key) == 0) {
			return &kCatalog[i];
		}
	}
	return NULL;
}

const char *
ann_group_name(enum ann_setting_group group)
{
	if ((unsigned)group >= ANN_GROUP_COUNT) {
		return NULL;
	}
	return kGroupNames[group];
}

bool
ann_group_from_name(const char *name, enum ann_setting_group *out_group)
{
	if (name == NULL || out_group == NULL) {
		return false;
	}
	for (unsigned g = 0; g < ANN_GROUP_COUNT; g++) {
		if (strcmp(kGroupNames[g], name) == 0) {
			*out_group = (enum ann_setting_group)g;
			return true;
		}
	}
	return false;
}

void
ann_settings_init_defaults(struct ann_settings_state *st)
{
	if (st == NULL) {
		return;
	}
	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		st->values[i] = kCatalog[i].default_val;
	}
}

void
ann_settings_reset_group(struct ann_settings_state *st, enum ann_setting_group group)
{
	if (st == NULL || (unsigned)group >= ANN_GROUP_COUNT) {
		return;
	}
	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		if (kCatalog[i].group == group) {
			st->values[i] = kCatalog[i].default_val;
		}
	}
}

bool
ann_setting_value_valid(const struct ann_setting_desc *desc, int32_t val)
{
	if (desc == NULL) {
		return false;
	}
	if ((desc->flags & ANN_FLAG_ZERO_OR_RANGE) != 0 && val == 0) {
		return true;
	}
	return val >= desc->min_val && val <= desc->max_val;
}

static int32_t
island_max_radius(int32_t w, int32_t h)
{
	int32_t m = w < h ? w : h;
	return (m + 1) / 2;
}

bool
ann_island_rect_valid(const struct ann_island_rect *rect)
{
	if (rect == NULL) {
		return false;
	}
	if (rect->enabled != 0 && rect->enabled != 1) {
		return false;
	}
	if (rect->w < ANN_ISLAND_MIN_W || rect->w > ANN_ISLAND_MAX_W) {
		return false;
	}
	if (rect->h < ANN_ISLAND_MIN_H || rect->h > ANN_ISLAND_MAX_H) {
		return false;
	}
	if (rect->x < 0 || rect->x > ANN_ISLAND_DISPLAY_W - rect->w) {
		return false;
	}
	if (rect->y < 0 || rect->y > ANN_ISLAND_MAX_Y || rect->y + rect->h > ANN_ISLAND_MAX_BOTTOM) {
		return false;
	}
	if (rect->r < 0 || rect->r > island_max_radius(rect->w, rect->h)) {
		return false;
	}
	return true;
}

void
ann_island_rect_normalize(struct ann_island_rect *rect)
{
	if (rect == NULL) {
		return;
	}
	rect->enabled = rect->enabled ? 1 : 0;
	if (rect->w < ANN_ISLAND_MIN_W) rect->w = ANN_ISLAND_MIN_W;
	if (rect->w > ANN_ISLAND_MAX_W) rect->w = ANN_ISLAND_MAX_W;
	if (rect->h < ANN_ISLAND_MIN_H) rect->h = ANN_ISLAND_MIN_H;
	if (rect->h > ANN_ISLAND_MAX_H) rect->h = ANN_ISLAND_MAX_H;
	if (rect->x < 0) rect->x = 0;
	if (rect->x > ANN_ISLAND_DISPLAY_W - rect->w) rect->x = ANN_ISLAND_DISPLAY_W - rect->w;
	if (rect->y < 0) rect->y = 0;
	int32_t max_y = ANN_ISLAND_MAX_BOTTOM - rect->h;
	if (max_y > ANN_ISLAND_MAX_Y) max_y = ANN_ISLAND_MAX_Y;
	if (rect->y > max_y) rect->y = max_y;
	int32_t max_r = island_max_radius(rect->w, rect->h);
	if (rect->r < 0) rect->r = 0;
	if (rect->r > max_r) rect->r = max_r;
}

void
ann_settings_get_island(const struct ann_settings_state *st, struct ann_island_rect *out)
{
	if (st == NULL || out == NULL) {
		return;
	}
	out->enabled = st->values[ANN_SET_FB_ISLAND];
	out->x = st->values[ANN_SET_FB_ISLAND_X];
	out->y = st->values[ANN_SET_FB_ISLAND_Y];
	out->w = st->values[ANN_SET_FB_ISLAND_W];
	out->h = st->values[ANN_SET_FB_ISLAND_H];
	out->r = st->values[ANN_SET_FB_ISLAND_R];
}

bool
ann_settings_set_island(struct ann_settings_state *st, const struct ann_island_rect *rect)
{
	if (st == NULL || !ann_island_rect_valid(rect)) {
		return false;
	}
	st->values[ANN_SET_FB_ISLAND] = rect->enabled;
	st->values[ANN_SET_FB_ISLAND_X] = rect->x;
	st->values[ANN_SET_FB_ISLAND_Y] = rect->y;
	st->values[ANN_SET_FB_ISLAND_W] = rect->w;
	st->values[ANN_SET_FB_ISLAND_H] = rect->h;
	st->values[ANN_SET_FB_ISLAND_R] = rect->r;
	return true;
}

bool
ann_settings_set_value(struct ann_settings_state *st, enum ann_setting_id id, int32_t val)
{
	const struct ann_setting_desc *desc = ann_settings_desc(id);
	if (st == NULL || desc == NULL || !ann_setting_value_valid(desc, val)) {
		return false;
	}
	if (desc->delivery == ANN_DELIV_ISLAND_RECT) {
		struct ann_island_rect rect;
		ann_settings_get_island(st, &rect);
		switch (id) {
		case ANN_SET_FB_ISLAND_X: rect.x = val; break;
		case ANN_SET_FB_ISLAND_Y: rect.y = val; break;
		case ANN_SET_FB_ISLAND_W: rect.w = val; break;
		case ANN_SET_FB_ISLAND_H: rect.h = val; break;
		case ANN_SET_FB_ISLAND_R: rect.r = val; break;
		default: return false;
		}
		ann_island_rect_normalize(&rect);
		return ann_settings_set_island(st, &rect);
	}
	st->values[id] = val;
	return true;
}

int
ann_island_format_rect(const struct ann_island_rect *rect, char *buf, size_t cap)
{
	if (rect == NULL || buf == NULL || cap == 0 || !ann_island_rect_valid(rect)) {
		return -1;
	}
	int n = snprintf(buf, cap, "%d,%d,%d,%d,%d", rect->x, rect->y, rect->w, rect->h, rect->r);
	if (n < 0 || (size_t)n >= cap) {
		return -1;
	}
	return n;
}

bool
ann_parse_int32(const char *s, int32_t *out)
{
	if (s == NULL || out == NULL || s[0] == '\0') {
		return false;
	}
	if (isspace((unsigned char)s[0])) {
		return false;
	}
	char *end = NULL;
	errno = 0;
	long long v = strtoll(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0') {
		return false;
	}
	if (v < INT32_MIN || v > INT32_MAX) {
		return false;
	}
	*out = (int32_t)v;
	return true;
}

bool
ann_island_parse_rect(const char *text, struct ann_island_rect *out)
{
	if (text == NULL || out == NULL) {
		return false;
	}
	if (strcmp(text, "default") == 0) {
		out->enabled = ANN_ISLAND_DEF_ENABLED;
		out->x = ANN_ISLAND_DEF_X;
		out->y = ANN_ISLAND_DEF_Y;
		out->w = ANN_ISLAND_DEF_W;
		out->h = ANN_ISLAND_DEF_H;
		out->r = ANN_ISLAND_DEF_R;
		return true;
	}
	int32_t parts[5];
	const char *p = text;
	for (int i = 0; i < 5; i++) {
		const char *comma = strchr(p, ',');
		char tok[24];
		size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
		if (len == 0 || len >= sizeof(tok)) {
			return false;
		}
		if ((i < 4 && comma == NULL) || (i == 4 && comma != NULL)) {
			return false;
		}
		memcpy(tok, p, len);
		tok[len] = '\0';
		if (!ann_parse_int32(tok, &parts[i])) {
			return false;
		}
		p = comma != NULL ? comma + 1 : p + len;
	}
	struct ann_island_rect cand = {
		.enabled = out->enabled ? 1 : 0,
		.x = parts[0],
		.y = parts[1],
		.w = parts[2],
		.h = parts[3],
		.r = parts[4],
	};
	if (!ann_island_rect_valid(&cand)) {
		return false;
	}
	*out = cand;
	return true;
}

void
ann_settings_get_fod(const struct ann_settings_state *st, struct ann_fod_config *out)
{
	if (st == NULL || out == NULL) {
		return;
	}
	out->style = (uint32_t)st->values[ANN_SET_FOD_STYLE];
	out->scale_pct = (uint32_t)st->values[ANN_SET_FOD_SCALE_PCT];
	out->opacity_pct = (uint32_t)st->values[ANN_SET_FOD_OPACITY_PCT];
	out->color_preset = (uint32_t)st->values[ANN_SET_FOD_COLOR_PRESET];
}

bool
ann_settings_set_fod(struct ann_settings_state *st, const struct ann_fod_config *cfg)
{
	if (st == NULL || cfg == NULL) {
		return false;
	}
	if (cfg->style >= ANN_FOD_STYLE_COUNT ||
	    cfg->scale_pct < ANN_FOD_SCALE_MIN || cfg->scale_pct > ANN_FOD_SCALE_MAX ||
	    cfg->opacity_pct < ANN_FOD_OPACITY_MIN || cfg->opacity_pct > ANN_FOD_OPACITY_MAX ||
	    cfg->color_preset >= ANN_FOD_COLOR_COUNT) {
		return false;
	}
	st->values[ANN_SET_FOD_STYLE] = (int32_t)cfg->style;
	st->values[ANN_SET_FOD_SCALE_PCT] = (int32_t)cfg->scale_pct;
	st->values[ANN_SET_FOD_OPACITY_PCT] = (int32_t)cfg->opacity_pct;
	st->values[ANN_SET_FOD_COLOR_PRESET] = (int32_t)cfg->color_preset;
	return true;
}

uint64_t
ann_fod_pack(const struct ann_fod_config *cfg)
{
	uint32_t style = cfg != NULL && cfg->style < ANN_FOD_STYLE_COUNT ? cfg->style : ANN_FOD_STYLE_CLASSIC;
	uint32_t scale = cfg != NULL ? cfg->scale_pct : ANN_FOD_SCALE_DEF;
	uint32_t opacity = cfg != NULL ? cfg->opacity_pct : ANN_FOD_OPACITY_DEF;
	uint32_t color = cfg != NULL && cfg->color_preset < ANN_FOD_COLOR_COUNT ? cfg->color_preset : ANN_FOD_COLOR_CYAN;

	if (scale < ANN_FOD_SCALE_MIN) scale = ANN_FOD_SCALE_MIN;
	if (scale > ANN_FOD_SCALE_MAX) scale = ANN_FOD_SCALE_MAX;
	if (opacity < ANN_FOD_OPACITY_MIN) opacity = ANN_FOD_OPACITY_MIN;
	if (opacity > ANN_FOD_OPACITY_MAX) opacity = ANN_FOD_OPACITY_MAX;

	return ANN_FOD_NOTIFY_MAGIC |
	    ((uint64_t)(style & 0xfu) << 4) |
	    ((uint64_t)(scale & 0xffu) << 8) |
	    ((uint64_t)(opacity & 0xffu) << 16) |
	    ((uint64_t)(color & 0xfu) << 24);
}

void
ann_fod_unpack(uint64_t packed, struct ann_fod_config *out)
{
	if (out == NULL) {
		return;
	}
	if ((packed & 0xfULL) != ANN_FOD_NOTIFY_MAGIC) {
		out->style = ANN_FOD_STYLE_CLASSIC;
		out->scale_pct = ANN_FOD_SCALE_DEF;
		out->opacity_pct = ANN_FOD_OPACITY_DEF;
		out->color_preset = ANN_FOD_COLOR_CYAN;
		return;
	}
	uint32_t style = (uint32_t)((packed >> 4) & 0xfu);
	uint32_t scale = (uint32_t)((packed >> 8) & 0xffu);
	uint32_t opacity = (uint32_t)((packed >> 16) & 0xffu);
	uint32_t color = (uint32_t)((packed >> 24) & 0xfu);

	out->style = style < ANN_FOD_STYLE_COUNT ? style : ANN_FOD_STYLE_CLASSIC;
	out->scale_pct = (scale >= ANN_FOD_SCALE_MIN && scale <= ANN_FOD_SCALE_MAX) ? scale : ANN_FOD_SCALE_DEF;
	out->opacity_pct = (opacity >= ANN_FOD_OPACITY_MIN && opacity <= ANN_FOD_OPACITY_MAX) ? opacity : ANN_FOD_OPACITY_DEF;
	out->color_preset = color < ANN_FOD_COLOR_COUNT ? color : ANN_FOD_COLOR_CYAN;
}

bool
ann_bootarg_key_forbidden(const char *key)
{
	if (key == NULL || key[0] == '\0') {
		return true;
	}
	for (size_t i = 0; kForbiddenBootArgs[i] != NULL; i++) {
		if (strcmp(kForbiddenBootArgs[i], key) == 0) {
			return true;
		}
	}
	return false;
}

static const struct ann_setting_desc *
find_bootarg_desc(const char *bootarg_name)
{
	if (bootarg_name == NULL || bootarg_name[0] == '\0' || ann_bootarg_key_forbidden(bootarg_name)) {
		return NULL;
	}
	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		if (kCatalog[i].delivery == ANN_DELIV_BOOT_ARG &&
		    kCatalog[i].target_name != NULL &&
		    strcmp(kCatalog[i].target_name, bootarg_name) == 0) {
			return &kCatalog[i];
		}
	}
	return NULL;
}

bool
ann_bootarg_token_allowed(const char *key, int32_t value)
{
	const struct ann_setting_desc *desc = find_bootarg_desc(key);
	if (desc == NULL) {
		return false;
	}
	return ann_setting_value_valid(desc, value);
}

int
ann_settings_build_bootargs(const struct ann_settings_state *st, char *buf, size_t cap)
{
	if (st == NULL || buf == NULL || cap == 0) {
		return -1;
	}
	size_t max_out = cap - 1;
	if (max_out > ANN_BOOTARGS_MAX_LEN) {
		max_out = ANN_BOOTARGS_MAX_LEN;
	}
	size_t pos = 0;
	buf[0] = '\0';

	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		const struct ann_setting_desc *d = &kCatalog[i];
		if (d->delivery != ANN_DELIV_BOOT_ARG) {
			continue;
		}
		int32_t v = st->values[i];
		if (v == d->default_val) {
			continue; /* omit factory defaults for zero boot-line delta */
		}
		if (!ann_bootarg_token_allowed(d->target_name, v)) {
			return -1;
		}
		char token[64];
		int tn = snprintf(token, sizeof(token), "%s=%d", d->target_name, v);
		if (tn <= 0 || (size_t)tn >= sizeof(token)) {
			return -1;
		}
		size_t need = (pos > 0 ? 1u : 0u) + (size_t)tn;
		if (pos + need > max_out) {
			return -1;
		}
		if (pos > 0) {
			buf[pos++] = ' ';
		}
		memcpy(buf + pos, token, (size_t)tn);
		pos += (size_t)tn;
		buf[pos] = '\0';
	}
	return (int)pos;
}

/*
 * Sanitize an arbitrary NVRAM annibale-boot-args string with the exact same allowlist
 * and bounds rules used by xnuloader. Drops unknown, forbidden, malformed, duplicate,
 * or out-of-range tokens and returns the sanitized string length.
 */
int
ann_bootargs_sanitize(const char *raw, char *out, size_t cap)
{
	if (out == NULL || cap == 0) {
		return -1;
	}
	out[0] = '\0';
	if (raw == NULL || raw[0] == '\0') {
		return 0;
	}
	size_t max_out = cap - 1;
	if (max_out > ANN_BOOTARGS_MAX_LEN) {
		max_out = ANN_BOOTARGS_MAX_LEN;
	}
	bool seen[ANN_SET_COUNT];
	memset(seen, 0, sizeof(seen));

	size_t pos = 0;
	const char *p = raw;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *start = p;
		while (*p != '\0' && *p != ' ' && *p != '\t') {
			p++;
		}
		size_t tlen = (size_t)(p - start);
		if (tlen < 3 || tlen >= 64) {
			continue;
		}
		char tok[64];
		memcpy(tok, start, tlen);
		tok[tlen] = '\0';

		bool chars_ok = true;
		char *eq = NULL;
		for (size_t i = 0; i < tlen; i++) {
			unsigned char c = (unsigned char)tok[i];
			if (c == '=') {
				if (eq != NULL) {
					chars_ok = false;
					break;
				}
				eq = &tok[i];
			} else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
				chars_ok = false;
				break;
			}
		}
		if (!chars_ok || eq == NULL || eq == tok || eq[1] == '\0') {
			continue;
		}
		*eq = '\0';
		const char *key = tok;
		const char *val_str = eq + 1;
		int32_t val = 0;
		if (!ann_parse_int32(val_str, &val)) {
			continue;
		}
		const struct ann_setting_desc *d = find_bootarg_desc(key);
		if (d == NULL || !ann_setting_value_valid(d, val) || seen[d->id]) {
			continue;
		}
		seen[d->id] = true;

		char clean[64];
		int cn = snprintf(clean, sizeof(clean), "%s=%d", d->target_name, val);
		if (cn <= 0 || (size_t)cn >= sizeof(clean)) {
			continue;
		}
		size_t need = (pos > 0 ? 1u : 0u) + (size_t)cn;
		if (pos + need > max_out) {
			break;
		}
		if (pos > 0) {
			out[pos++] = ' ';
		}
		memcpy(out + pos, clean, (size_t)cn);
		pos += (size_t)cn;
		out[pos] = '\0';
	}
	return (int)pos;
}

/* --- Pure-C Apple XML 1.0 Plist Serializer & Parser --- */

static int
append_fmt(char *buf, size_t cap, size_t *pos, const char *s)
{
	size_t n = strlen(s);
	if (*pos + n >= cap) {
		return -1;
	}
	memcpy(buf + *pos, s, n);
	*pos += n;
	buf[*pos] = '\0';
	return 0;
}

int
ann_settings_serialize_plist(const struct ann_settings_state *st, char *buf, size_t cap)
{
	if (st == NULL || buf == NULL || cap < 256) {
		return -1;
	}
	size_t pos = 0;
	buf[0] = '\0';

	if (append_fmt(buf, cap, &pos,
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n"
	    "<dict>\n"
	    "\t<key>schema_version</key>\n"
	    "\t<integer>1</integer>\n") != 0) {
		return -1;
	}

	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		const struct ann_setting_desc *d = &kCatalog[i];
		if ((d->flags & ANN_FLAG_PERSIST) == 0) {
			continue;
		}
		char line[160];
		int n;
		if (d->kind == ANN_KIND_BOOL) {
			n = snprintf(line, sizeof(line), "\t<key>%s</key>\n\t<%s/>\n",
			    d->key, st->values[i] != 0 ? "true" : "false");
		} else {
			n = snprintf(line, sizeof(line), "\t<key>%s</key>\n\t<integer>%d</integer>\n",
			    d->key, st->values[i]);
		}
		if (n <= 0 || (size_t)n >= sizeof(line) || append_fmt(buf, cap, &pos, line) != 0) {
			return -1;
		}
	}

	if (append_fmt(buf, cap, &pos, "</dict>\n</plist>\n") != 0) {
		return -1;
	}
	return (int)pos;
}

static const char *
skip_ws(const char *p, const char *end)
{
	while (p < end && isspace((unsigned char)*p)) {
		p++;
	}
	return p;
}

static bool
starts_with_n(const char *p, const char *end, const char *lit)
{
	size_t n = strlen(lit);
	return (size_t)(end - p) >= n && memcmp(p, lit, n) == 0;
}

bool
ann_settings_parse_plist(const char *xml, size_t len, struct ann_settings_state *st)
{
	if (xml == NULL || st == NULL || len == 0 || len >= 16384) {
		return false;
	}
	char copy[16384];
	memcpy(copy, xml, len);
	copy[len] = '\0';

	struct ann_settings_state parsed;
	ann_settings_init_defaults(&parsed);

	const char *end = copy + len;
	const char *dict = strstr(copy, "<dict>");
	const char *dict_end = dict != NULL ? strstr(dict, "</dict>") : NULL;
	if (dict == NULL || dict_end == NULL || dict_end > end) {
		return false;
	}
	const char *p = dict + 6;
	bool saw_any = false;

	while (p < dict_end) {
		p = skip_ws(p, dict_end);
		if (p >= dict_end) {
			break;
		}
		if (starts_with_n(p, dict_end, "<!--")) {
			const char *ce = strstr(p, "-->");
			if (ce == NULL || ce >= dict_end) {
				return false;
			}
			p = ce + 3;
			continue;
		}
		if (!starts_with_n(p, dict_end, "<key>")) {
			return false;
		}
		p += 5;
		const char *ke = strstr(p, "</key>");
		if (ke == NULL || ke >= dict_end) {
			return false;
		}
		size_t klen = (size_t)(ke - p);
		if (klen == 0 || klen >= 64) {
			return false;
		}
		char key[64];
		memcpy(key, p, klen);
		key[klen] = '\0';
		p = skip_ws(ke + 6, dict_end);

		int32_t val = 0;
		bool has_val = false;
		if (starts_with_n(p, dict_end, "<true/>")) {
			val = 1;
			has_val = true;
			p += 7;
		} else if (starts_with_n(p, dict_end, "<false/>")) {
			val = 0;
			has_val = true;
			p += 8;
		} else if (starts_with_n(p, dict_end, "<integer>")) {
			p += 9;
			const char *ve = strstr(p, "</integer>");
			if (ve == NULL || ve >= dict_end) {
				return false;
			}
			size_t vlen = (size_t)(ve - p);
			if (vlen == 0 || vlen >= 24) {
				return false;
			}
			char vbuf[24];
			memcpy(vbuf, p, vlen);
			vbuf[vlen] = '\0';
			if (!ann_parse_int32(vbuf, &val)) {
				return false;
			}
			has_val = true;
			p = ve + 10;
		} else if (starts_with_n(p, dict_end, "<string>")) {
			const char *ve = strstr(p, "</string>");
			if (ve == NULL || ve >= dict_end) {
				return false;
			}
			p = ve + 9;
		} else {
			return false;
		}

		saw_any = true;
		if (!has_val || strcmp(key, "schema_version") == 0) {
			continue;
		}
		const struct ann_setting_desc *d = ann_settings_find(key);
		if (d != NULL && (d->flags & ANN_FLAG_PERSIST) != 0 && ann_setting_value_valid(d, val)) {
			parsed.values[d->id] = val;
		}
	}

	struct ann_island_rect island;
	ann_settings_get_island(&parsed, &island);
	ann_island_rect_normalize(&island);
	(void)ann_settings_set_island(&parsed, &island);

	if (!saw_any) {
		return false;
	}
	*st = parsed;
	return true;
}

static int
ensure_parent_dir(const char *path)
{
	char dir[512];
	const char *slash = strrchr(path, '/');
	if (slash == NULL || slash == path) {
		return 0;
	}
	size_t len = (size_t)(slash - path);
	if (len >= sizeof(dir)) {
		return ENAMETOOLONG;
	}
	memcpy(dir, path, len);
	dir[len] = '\0';

	for (size_t i = 1; i <= len; i++) {
		if (dir[i] == '/' || dir[i] == '\0') {
			char saved = dir[i];
			dir[i] = '\0';
			if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
				int err = errno;
				dir[i] = saved;
				return err;
			}
			dir[i] = saved;
		}
	}
	return 0;
}

int
ann_settings_save_plist(const char *path, const struct ann_settings_state *st)
{
	if (path == NULL || st == NULL) {
		return EINVAL;
	}
	int dir_err = ensure_parent_dir(path);
	if (dir_err != 0) {
		return dir_err;
	}
	char xml[16384];
	int len = ann_settings_serialize_plist(st, xml, sizeof(xml));
	if (len <= 0) {
		return EOVERFLOW;
	}

	char tmp[576];
	int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
	if (tn <= 0 || (size_t)tn >= sizeof(tmp)) {
		return ENAMETOOLONG;
	}

	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return errno;
	}
	size_t off = 0;
	while (off < (size_t)len) {
		ssize_t w = write(fd, xml + off, (size_t)len - off);
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			int err = errno;
			close(fd);
			(void)unlink(tmp);
			return err;
		}
		off += (size_t)w;
	}
	if (fsync(fd) != 0) {
		int err = errno;
		close(fd);
		(void)unlink(tmp);
		return err;
	}
	if (close(fd) != 0) {
		int err = errno;
		(void)unlink(tmp);
		return err;
	}
	if (rename(tmp, path) != 0) {
		int err = errno;
		(void)unlink(tmp);
		return err;
	}
	(void)chmod(path, 0644);

	const char *slash = strrchr(path, '/');
	if (slash != NULL && slash > path) {
		char pdir[512];
		size_t plen = (size_t)(slash - path);
		if (plen < sizeof(pdir)) {
			memcpy(pdir, path, plen);
			pdir[plen] = '\0';
			int dfd = open(pdir, O_RDONLY);
			if (dfd >= 0) {
				(void)fsync(dfd);
				close(dfd);
			}
		}
	}
	return 0;
}

int
ann_settings_load_plist(const char *path, struct ann_settings_state *st)
{
	if (path == NULL || st == NULL) {
		return EINVAL;
	}
	ann_settings_init_defaults(st);
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return errno;
	}
	char xml[16384];
	size_t total = 0;
	while (total + 1 < sizeof(xml)) {
		ssize_t r = read(fd, xml + total, sizeof(xml) - 1 - total);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			int err = errno;
			close(fd);
			return err;
		}
		if (r == 0) {
			break;
		}
		total += (size_t)r;
	}
	close(fd);
	xml[total] = '\0';
	if (!ann_settings_parse_plist(xml, total, st)) {
		ann_settings_init_defaults(st);
		return EFTYPE;
	}
	return 0;
}
