/*
 * Clean-room iOS 26.6.2 (23G90) IOHIDVirtualServiceClient property dictionary
 * builders and GameControllerIO output mapping helpers for external peripherals.
 *
 * All property keys and matching rules align with 23G90 IOKit disassembly:
 *   - IOHIDServiceClientConformsTo / _IOHIDServiceConformsTo match strictly
 *     against DeviceUsagePairs (never falling back to PrimaryUsagePage/Usage).
 *   - Built-In is explicitly kCFBooleanFalse for external USB/Bluetooth devices.
 *   - Keyboards and gamepads emitting Consumer keys (Globe/Home/Menu/Options/
 *     Share/Media) advertise both their primary pair and {0x0c, 0x01}.
 *   - Pointer services publish HIDPointerButtonCount plus RelativePointer and
 *     Scroll Elements dictionaries matching the reported button and wheel counts.
 *   - Gamepad services publish GameControllerCategory and optional BatteryLevel /
 *     JoyConControllerType for GameController.framework and GameControllerIO
 *     (Mach service com.apple.GameController.gamecontrollerd.driver).
 */

#ifndef ANNIBALE_EXT_HID_IOS_H
#define ANNIBALE_EXT_HID_IOS_H

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stdint.h>
#include "annibale_ext_hid.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ANNIBALE_GC_DRIVER_MACH_SERVICE "com.apple.GameController.gamecontrollerd.driver"

static inline CFNumberRef
annibale_ext_hid_cf_int(int value)
{
	return CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value);
}

static inline bool
annibale_ext_hid_cf_set_int(CFMutableDictionaryRef dict, CFStringRef key, int value)
{
	CFNumberRef num = annibale_ext_hid_cf_int(value);
	if (num == NULL) {
		return false;
	}
	CFDictionarySetValue(dict, key, num);
	CFRelease(num);
	return true;
}

static inline bool
annibale_ext_hid_cf_set_cstr(CFMutableDictionaryRef dict, CFStringRef key, const char *str)
{
	if (str == NULL) {
		return false;
	}
	CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, str, kCFStringEncodingUTF8);
	if (s == NULL) {
		return false;
	}
	CFDictionarySetValue(dict, key, s);
	CFRelease(s);
	return true;
}

static inline CFDictionaryRef
annibale_ext_hid_cf_usage_pair(int page, int usage)
{
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(kCFAllocatorDefault, 2,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (pair == NULL) {
		return NULL;
	}
	if (!annibale_ext_hid_cf_set_int(pair, CFSTR("DeviceUsagePage"), page) ||
	    !annibale_ext_hid_cf_set_int(pair, CFSTR("DeviceUsage"), usage)) {
		CFRelease(pair);
		return NULL;
	}
	return pair;
}

static inline CFDictionaryRef
annibale_ext_hid_cf_element(int page, int usage)
{
	CFMutableDictionaryRef elem = CFDictionaryCreateMutable(kCFAllocatorDefault, 2,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (elem == NULL) {
		return NULL;
	}
	if (!annibale_ext_hid_cf_set_int(elem, CFSTR("UsagePage"), page) ||
	    !annibale_ext_hid_cf_set_int(elem, CFSTR("Usage"), usage)) {
		CFRelease(elem);
		return NULL;
	}
	return elem;
}

static inline CFDictionaryRef
annibale_ext_hid_cf_pointer_group(uint8_t button_count)
{
	CFMutableArrayRef elems = CFArrayCreateMutable(kCFAllocatorDefault,
	    (CFIndex)button_count + 2, &kCFTypeArrayCallBacks);
	CFMutableDictionaryRef group = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (elems == NULL || group == NULL) {
		if (elems != NULL) CFRelease(elems);
		if (group != NULL) CFRelease(group);
		return NULL;
	}
	/* X (0x30) and Y (0x31) relative axes plus 1..button_count Button Page usages. */
	const int axes[2] = { 0x30, 0x31 };
	for (int i = 0; i < 2; i++) {
		CFDictionaryRef e = annibale_ext_hid_cf_element(
		    (int)ANNIBALE_HID_PAGE_GENERIC_DESKTOP, axes[i]);
		if (e == NULL) {
			CFRelease(elems);
			CFRelease(group);
			return NULL;
		}
		CFArrayAppendValue(elems, e);
		CFRelease(e);
	}
	for (uint8_t b = 1u; b <= button_count; b++) {
		CFDictionaryRef e = annibale_ext_hid_cf_element(
		    (int)ANNIBALE_HID_PAGE_BUTTON, (int)b);
		if (e == NULL) {
			CFRelease(elems);
			CFRelease(group);
			return NULL;
		}
		CFArrayAppendValue(elems, e);
		CFRelease(e);
	}
	CFDictionarySetValue(group, CFSTR("Elements"), elems);
	CFRelease(elems);
	return group;
}

static inline CFDictionaryRef
annibale_ext_hid_cf_scroll_group(uint8_t scroll_axes)
{
	CFMutableArrayRef elems = CFArrayCreateMutable(kCFAllocatorDefault,
	    (CFIndex)scroll_axes, &kCFTypeArrayCallBacks);
	CFMutableDictionaryRef group = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (elems == NULL || group == NULL) {
		if (elems != NULL) CFRelease(elems);
		if (group != NULL) CFRelease(group);
		return NULL;
	}
	if (scroll_axes >= 1u) {
		/* Vertical Wheel: Generic Desktop 0x38. */
		CFDictionaryRef v = annibale_ext_hid_cf_element(
		    (int)ANNIBALE_HID_PAGE_GENERIC_DESKTOP, 0x38);
		if (v == NULL) {
			CFRelease(elems);
			CFRelease(group);
			return NULL;
		}
		CFArrayAppendValue(elems, v);
		CFRelease(v);
	}
	if (scroll_axes >= 2u) {
		/* Horizontal AC Pan: Consumer 0x0238. */
		CFDictionaryRef h = annibale_ext_hid_cf_element(
		    (int)ANNIBALE_HID_PAGE_CONSUMER, 0x0238);
		if (h == NULL) {
			CFRelease(elems);
			CFRelease(group);
			return NULL;
		}
		CFArrayAppendValue(elems, h);
		CFRelease(h);
	}
	CFDictionarySetValue(group, CFSTR("Elements"), elems);
	CFRelease(elems);
	return group;
}

/*
 * Build the IOHIDVirtualServiceClient registration property dictionary for a
 * validated external peripheral descriptor. Caller owns the returned dictionary.
 */
static inline CFMutableDictionaryRef
annibale_ext_hid_copy_service_properties(const struct annibale_ext_hid_device_desc *d)
{
	if (!annibale_ext_hid_desc_valid(d) || !d->present) {
		return NULL;
	}
	int primary_page = 0;
	int primary_usage = 0;
	bool add_consumer_pair = false;

	switch (d->kind) {
	case ANNIBALE_EXT_HID_KIND_KEYBOARD:
		primary_page = (int)ANNIBALE_HID_PAGE_GENERIC_DESKTOP;
		primary_usage = (int)ANNIBALE_HID_USAGE_GD_KEYBOARD;
		add_consumer_pair = (d->caps & ANNIBALE_EXT_HID_CAP_CONSUMER_KEYS) != 0u;
		break;
	case ANNIBALE_EXT_HID_KIND_POINTER:
		primary_page = (int)ANNIBALE_HID_PAGE_GENERIC_DESKTOP;
		primary_usage = (int)ANNIBALE_HID_USAGE_GD_MOUSE;
		break;
	case ANNIBALE_EXT_HID_KIND_GAMEPAD:
		primary_page = (int)ANNIBALE_HID_PAGE_GENERIC_DESKTOP;
		primary_usage = (int)ANNIBALE_HID_USAGE_GD_GAMEPAD;
		add_consumer_pair = true;
		break;
	case ANNIBALE_EXT_HID_KIND_STYLUS:
		primary_page = (int)ANNIBALE_HID_PAGE_DIGITIZER;
		primary_usage = (int)ANNIBALE_HID_USAGE_DIG_PEN;
		break;
	default:
		return NULL;
	}

	CFMutableDictionaryRef props = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFMutableArrayRef pairs = CFArrayCreateMutable(kCFAllocatorDefault, 2,
	    &kCFTypeArrayCallBacks);
	if (props == NULL || pairs == NULL) {
		if (props != NULL) CFRelease(props);
		if (pairs != NULL) CFRelease(pairs);
		return NULL;
	}

	CFDictionaryRef pri_pair = annibale_ext_hid_cf_usage_pair(primary_page, primary_usage);
	if (pri_pair == NULL) {
		CFRelease(pairs);
		CFRelease(props);
		return NULL;
	}
	CFArrayAppendValue(pairs, pri_pair);
	CFRelease(pri_pair);

	if (add_consumer_pair) {
		CFDictionaryRef cons_pair = annibale_ext_hid_cf_usage_pair(
		    (int)ANNIBALE_HID_PAGE_CONSUMER, (int)ANNIBALE_HID_USAGE_CONS_CONTROL);
		if (cons_pair == NULL) {
			CFRelease(pairs);
			CFRelease(props);
			return NULL;
		}
		CFArrayAppendValue(pairs, cons_pair);
		CFRelease(cons_pair);
	}

	bool ok = annibale_ext_hid_cf_set_int(props, CFSTR("PrimaryUsagePage"), primary_page) &&
	    annibale_ext_hid_cf_set_int(props, CFSTR("PrimaryUsage"), primary_usage) &&
	    annibale_ext_hid_cf_set_int(props, CFSTR("DeviceUsagePage"), primary_page) &&
	    annibale_ext_hid_cf_set_int(props, CFSTR("DeviceUsage"), primary_usage) &&
	    annibale_ext_hid_cf_set_int(props, CFSTR("VendorID"), (int)d->vendor_id) &&
	    annibale_ext_hid_cf_set_int(props, CFSTR("ProductID"), (int)d->product_id) &&
	    annibale_ext_hid_cf_set_cstr(props, CFSTR("Transport"),
	        annibale_ext_hid_transport_name(d->transport)) &&
	    annibale_ext_hid_cf_set_cstr(props, CFSTR("Product"),
	        d->product_name[0] != '\0' ? d->product_name : "External HID Device") &&
	    annibale_ext_hid_cf_set_cstr(props, CFSTR("PhysicalDeviceUniqueID"), d->unique_id);
	CFDictionarySetValue(props, CFSTR("DeviceUsagePairs"), pairs);
	CFRelease(pairs);
	CFDictionarySetValue(props, CFSTR("Built-In"), kCFBooleanFalse);

	if (ok && d->kind == ANNIBALE_EXT_HID_KIND_KEYBOARD) {
		CFDictionarySetValue(props, CFSTR("KeyboardEnabled"), kCFBooleanTrue);
		CFDictionarySetValue(props, CFSTR("SupportsGlobeKey"),
		    (d->caps & ANNIBALE_EXT_HID_CAP_GLOBE_KEY) != 0u ? kCFBooleanTrue : kCFBooleanFalse);
		if (d->supported_modifiers != 0u) {
			ok = annibale_ext_hid_cf_set_int(props, CFSTR("HIDKeyboardSupportedModifiers"),
			    (int)d->supported_modifiers);
		}
	} else if (ok && d->kind == ANNIBALE_EXT_HID_KIND_POINTER) {
		CFDictionaryRef rel = annibale_ext_hid_cf_pointer_group(d->button_count);
		CFDictionaryRef scr = annibale_ext_hid_cf_scroll_group(d->scroll_axes);
		ok = annibale_ext_hid_cf_set_int(props, CFSTR("HIDPointerButtonCount"),
		    (int)d->button_count) && rel != NULL && scr != NULL;
		if (rel != NULL) {
			CFDictionarySetValue(props, CFSTR("RelativePointer"), rel);
			CFRelease(rel);
		}
		if (scr != NULL) {
			CFDictionarySetValue(props, CFSTR("Scroll"), scr);
			CFRelease(scr);
		}
	} else if (ok && d->kind == ANNIBALE_EXT_HID_KIND_GAMEPAD) {
		ok = annibale_ext_hid_cf_set_cstr(props, CFSTR("GameControllerCategory"),
		    annibale_ext_hid_gamepad_category(d->gamepad_profile));
		if (ok && d->battery_pct != ANNIBALE_EXT_HID_BATTERY_UNKNOWN) {
			ok = annibale_ext_hid_cf_set_int(props, CFSTR("BatteryLevel"), (int)d->battery_pct);
		}
		if (ok && d->gamepad_profile == ANNIBALE_EXT_HID_PAD_SWITCH &&
		    (d->caps & ANNIBALE_EXT_HID_CAP_PAD_SWITCH_PAIR) != 0u) {
			ok = annibale_ext_hid_cf_set_cstr(props, CFSTR("JoyConControllerType"),
			    "Pro Controller");
		}
	} else if (ok && d->kind == ANNIBALE_EXT_HID_KIND_STYLUS) {
		CFDictionarySetValue(props, CFSTR("DisplayIntegrated"), kCFBooleanFalse);
	}

	if (!ok) {
		CFRelease(props);
		return NULL;
	}
	return props;
}

#ifdef __cplusplus
}
#endif

#endif /* ANNIBALE_EXT_HID_IOS_H */
