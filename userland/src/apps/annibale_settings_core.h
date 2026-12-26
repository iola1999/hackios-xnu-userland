/*
 * annibale_settings_core.h - Shared catalog, validation, atomic Apple XML plist
 * persistence, FOD 64-bit style ABI, Dynamic Island geometry invariants, and
 * allowlisted NVRAM boot-arg builder for AnnibaleControl and annibale-settingsd.
 */
#ifndef ANNIBALE_SETTINGS_CORE_H
#define ANNIBALE_SETTINGS_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ANN_SETTINGS_DIR_DEFAULT        "/private/var/annibale-settings"
#define ANN_SETTINGS_PLIST_DEFAULT      "/private/var/annibale-settings/settings.plist"
#define ANN_SETTINGS_MESCAL_OFF_DEFAULT "/private/var/annibale-settings/mescal.disabled"
#define ANN_SETTINGS_SOCK_DEFAULT       "/private/var/run/annibale-settingsd.sock"
#define ANN_SETTINGS_NVRAM_KEY          "annibale-boot-args"
#define ANN_SETTINGS_FOD_STYLE_NOTIFY   "com.annibale.fod.style"

/* K90 logical display geometry & factory Dynamic Island defaults (MiniFramebufferIsland.h). */
#define ANN_ISLAND_DISPLAY_W            1206
#define ANN_ISLAND_DISPLAY_H            2622
#define ANN_ISLAND_DEF_ENABLED          1
#define ANN_ISLAND_DEF_X                415
#define ANN_ISLAND_DEF_Y                44
#define ANN_ISLAND_DEF_W                376
#define ANN_ISLAND_DEF_H                107
#define ANN_ISLAND_DEF_R                54  /* clamps to exact min(w,h)/2 = 53.5 px in kernel */

/* Strict safety bounds keeping the mask in the top cutout zone and well under 2 MiB IOVA. */
#define ANN_ISLAND_MIN_W                48
#define ANN_ISLAND_MAX_W                720
#define ANN_ISLAND_MIN_H                24
#define ANN_ISLAND_MAX_H                240
#define ANN_ISLAND_MAX_Y                360
#define ANN_ISLAND_MAX_BOTTOM           500

/* Touch ID on-screen indicator styles & bounds. */
#define ANN_FOD_STYLE_CLASSIC           0
#define ANN_FOD_STYLE_MINIMAL_RING      1
#define ANN_FOD_STYLE_SOFT_HALO         2
#define ANN_FOD_STYLE_HIDDEN            3
#define ANN_FOD_STYLE_COUNT             4

#define ANN_FOD_COLOR_CYAN              0
#define ANN_FOD_COLOR_WHITE             1
#define ANN_FOD_COLOR_BLUE              2
#define ANN_FOD_COLOR_EMERALD           3
#define ANN_FOD_COLOR_AMBER             4
#define ANN_FOD_COLOR_COUNT             5

#define ANN_FOD_SCALE_MIN               70
#define ANN_FOD_SCALE_MAX               140
#define ANN_FOD_SCALE_DEF               100
#define ANN_FOD_OPACITY_MIN             20
#define ANN_FOD_OPACITY_MAX             100
#define ANN_FOD_OPACITY_DEF             100

/* Packed notifyd state word magic in bits [0..3]. Uninitialized 0 falls back to defaults. */
#define ANN_FOD_NOTIFY_MAGIC            0x5ULL

/* Maximum length of allowlisted NVRAM annibale-boot-args string (excluding NUL). */
#define ANN_BOOTARGS_MAX_LEN            256u
/* Maximum single RPC request line length (excluding NUL). */
#define ANN_RPC_MAX_LINE                1024u

enum ann_setting_group {
	ANN_GROUP_POWER_HUD = 0,
	ANN_GROUP_DISPLAY_ISLAND = 1,
	ANN_GROUP_TOUCHID_UI = 2,
	ANN_GROUP_GENERAL = 3,
	ANN_GROUP_DEVELOPER = 4,
	ANN_GROUP_COUNT = 5,
};

enum ann_setting_kind {
	ANN_KIND_BOOL = 0,
	ANN_KIND_INT = 1,
	ANN_KIND_ENUM = 2,
};

enum ann_delivery_mode {
	ANN_DELIV_SYSCTL_INT = 0,
	ANN_DELIV_ISLAND_EN = 1,
	ANN_DELIV_ISLAND_RECT = 2,
	ANN_DELIV_FOD_NOTIFY = 3,
	ANN_DELIV_MESCAL_FLAG = 4,
	ANN_DELIV_BOOT_ARG = 5,
};

enum ann_setting_flags {
	ANN_FLAG_PERSIST       = (1u << 0),
	ANN_FLAG_REBOOT        = (1u << 1),
	ANN_FLAG_DEVELOPER     = (1u << 2),
	ANN_FLAG_CONFIRM       = (1u << 3),
	ANN_FLAG_ZERO_OR_RANGE = (1u << 4),
};

enum ann_setting_id {
	/* Power & HUD */
	ANN_SET_FB_OVERLAY = 0,
	ANN_SET_BATTERY_ONLY,

	/* Display & Dynamic Island */
	ANN_SET_FB_ISLAND,
	ANN_SET_FB_ISLAND_X,
	ANN_SET_FB_ISLAND_Y,
	ANN_SET_FB_ISLAND_W,
	ANN_SET_FB_ISLAND_H,
	ANN_SET_FB_ISLAND_R,
	ANN_SET_FB_STILL,
	ANN_SET_FB_FRAMEINFO,
	ANN_SET_FB_FRAMEINFO_HOLD,

	/* Touch ID UI */
	ANN_SET_FOD_STYLE,
	ANN_SET_FOD_SCALE_PCT,
	ANN_SET_FOD_OPACITY_PCT,
	ANN_SET_FOD_COLOR_PRESET,

	/* General & Hardware */
	ANN_SET_MESCAL_ENABLED,
	ANN_SET_WIFI_POWERSAVE,
	ANN_SET_WIFI_CARD_SLEEP,
	ANN_SET_CPUFREQ_PARK,
	ANN_SET_CPUFREQ_BOOST,
	ANN_SET_TORCH_MAX_S,
	ANN_SET_CPUFREQ_MHZ,
	ANN_SET_NFC_ENABLED,
	ANN_SET_IR_ENABLED,
	ANN_SET_MESA_ENABLED,

	/* Developer & Experimental */
	ANN_SET_GPU_LOG,
	ANN_SET_ADRENO8_GOVERNOR,
	ANN_SET_GPU_TARGET,
	ANN_SET_CPUFREQ_DDR_MHZ,
	ANN_SET_CPUFREQ_GET_MS,
	ANN_SET_CPU_IDLE_DEPTH,
	ANN_SET_UFS_NATIVE_SPIN,
	ANN_SET_BATTERY_UNPLUGGED,
	ANN_SET_DDR_SLEEP_MODE,
	ANN_SET_SYSSLEEP,
	ANN_SET_FB_RELBUF,
	ANN_SET_IPA_Q6_HALT,
	ANN_SET_FB_DIM_DCS,
	ANN_SET_ANNIBALE_USB,
	ANN_SET_PMIC_ADC5,

	ANN_SET_COUNT
};

struct ann_setting_desc {
	enum ann_setting_id id;
	const char *key;                /* plist & RPC key */
	enum ann_setting_group group;
	enum ann_setting_kind kind;
	enum ann_delivery_mode delivery;
	uint32_t flags;
	int32_t default_val;
	int32_t min_val;
	int32_t max_val;
	int32_t step;
	const char *target_name;        /* sysctl name or boot-arg token name */
	const char *title;              /* clean user-facing title */
	const char *subtitle;           /* short user-facing description */
};

struct ann_settings_state {
	int32_t values[ANN_SET_COUNT];
};

struct ann_island_rect {
	int32_t enabled;
	int32_t x;
	int32_t y;
	int32_t w;
	int32_t h;
	int32_t r;
};

struct ann_fod_config {
	uint32_t style;
	uint32_t scale_pct;
	uint32_t opacity_pct;
	uint32_t color_preset;
};

/* Catalog queries. */
size_t ann_settings_count(void);
const struct ann_setting_desc *ann_settings_desc(enum ann_setting_id id);
const struct ann_setting_desc *ann_settings_find(const char *key);
const char *ann_group_name(enum ann_setting_group group);
bool ann_group_from_name(const char *name, enum ann_setting_group *out_group);

/* State initialization, reset, validation & mutation. */
void ann_settings_init_defaults(struct ann_settings_state *st);
void ann_settings_reset_group(struct ann_settings_state *st, enum ann_setting_group group);
bool ann_setting_value_valid(const struct ann_setting_desc *desc, int32_t val);
bool ann_settings_set_value(struct ann_settings_state *st, enum ann_setting_id id, int32_t val);

/* Dynamic Island geometry helpers & cross-field invariants. */
bool ann_island_rect_valid(const struct ann_island_rect *rect);
void ann_island_rect_normalize(struct ann_island_rect *rect);
void ann_settings_get_island(const struct ann_settings_state *st, struct ann_island_rect *out);
bool ann_settings_set_island(struct ann_settings_state *st, const struct ann_island_rect *rect);
int  ann_island_format_rect(const struct ann_island_rect *rect, char *buf, size_t cap);
bool ann_island_parse_rect(const char *text, struct ann_island_rect *out);

/* Touch ID FOD 64-bit notifyd ABI. */
void ann_settings_get_fod(const struct ann_settings_state *st, struct ann_fod_config *out);
bool ann_settings_set_fod(struct ann_settings_state *st, const struct ann_fod_config *cfg);
uint64_t ann_fod_pack(const struct ann_fod_config *cfg);
void ann_fod_unpack(uint64_t packed, struct ann_fod_config *out);

/* Strict allowlisted NVRAM boot-arg builder & validator. */
bool ann_bootarg_key_forbidden(const char *key);
bool ann_bootarg_token_allowed(const char *key, int32_t value);
int  ann_settings_build_bootargs(const struct ann_settings_state *st, char *buf, size_t cap);
int  ann_bootargs_sanitize(const char *raw, char *out, size_t cap);

/* Pure-C Apple XML 1.0 plist serialization & atomic persistence. */
int  ann_settings_serialize_plist(const struct ann_settings_state *st, char *buf, size_t cap);
bool ann_settings_parse_plist(const char *xml, size_t len, struct ann_settings_state *st);
int  ann_settings_save_plist(const char *path, const struct ann_settings_state *st);
int  ann_settings_load_plist(const char *path, struct ann_settings_state *st);

/* Strict base-10 int parser (rejects whitespace-only, trailing junk, overflow). */
bool ann_parse_int32(const char *s, int32_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ANNIBALE_SETTINGS_CORE_H */
