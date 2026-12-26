#!/usr/bin/env python3
"""Host CoreFoundation ASan+UBSan and iphoneos arm64e syntax checks for annibale_ext_hid_ios.h."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

USERLAND_ROOT = Path(__file__).resolve().parents[2]
SERVICES_DIR = USERLAND_ROOT / "userland/src/services"
KERNEL_HDR = USERLAND_ROOT.parent / "hackios-xnu-kernel/xnu/files/bsd/sys/annibale_ext_hid.h"
USERLAND_HDR = SERVICES_DIR / "annibale_ext_hid.h"

CHECK_SRC = r"""
#include <CoreFoundation/CoreFoundation.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "annibale_ext_hid_ios.h"

#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #expr); \
		return 1; \
	} \
} while (0)

static int check_int(CFDictionaryRef dict, CFStringRef key, int expected)
{
	CFTypeRef v = CFDictionaryGetValue(dict, key);
	int got = -999999;
	if (v == NULL || CFGetTypeID(v) != CFNumberGetTypeID()) {
		return 0;
	}
	return CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &got) && got == expected;
}

static int check_str(CFDictionaryRef dict, CFStringRef key, const char *expected)
{
	CFTypeRef v = CFDictionaryGetValue(dict, key);
	char buf[160];
	if (v == NULL || CFGetTypeID(v) != CFStringGetTypeID()) {
		return 0;
	}
	return CFStringGetCString((CFStringRef)v, buf, sizeof(buf), kCFStringEncodingUTF8) &&
	    strcmp(buf, expected) == 0;
}

static int check_bool(CFDictionaryRef dict, CFStringRef key, bool expected)
{
	CFTypeRef v = CFDictionaryGetValue(dict, key);
	return v != NULL && CFEqual(v, expected ? kCFBooleanTrue : kCFBooleanFalse);
}

static int check_usage_pair(CFDictionaryRef dict, CFIndex index, int page, int usage)
{
	CFArrayRef pairs = (CFArrayRef)CFDictionaryGetValue(dict, CFSTR("DeviceUsagePairs"));
	if (pairs == NULL || CFGetTypeID(pairs) != CFArrayGetTypeID() || index >= CFArrayGetCount(pairs)) {
		return 0;
	}
	CFDictionaryRef pair = (CFDictionaryRef)CFArrayGetValueAtIndex(pairs, index);
	return pair != NULL && check_int(pair, CFSTR("DeviceUsagePage"), page) &&
	    check_int(pair, CFSTR("DeviceUsage"), usage);
}

static int test_keyboard_props(void)
{
	struct annibale_ext_hid_device_desc d;
	memset(&d, 0, sizeof(d));
	d.abi_version = ANNIBALE_EXT_HID_ABI_VERSION;
	d.kind = ANNIBALE_EXT_HID_KIND_KEYBOARD;
	d.transport = ANNIBALE_EXT_HID_TRANSPORT_USB;
	d.present = 1u;
	d.vendor_id = 0x1234u;
	d.product_id = 0x5678u;
	d.caps = ANNIBALE_EXT_HID_CAP_GLOBE_KEY | ANNIBALE_EXT_HID_CAP_CONSUMER_KEYS;
	d.battery_pct = ANNIBALE_EXT_HID_BATTERY_UNKNOWN;
	d.supported_modifiers = 0x92000au;
	snprintf(d.unique_id, sizeof(d.unique_id), "00000000-0000-0000-0000-000000000001");
	snprintf(d.product_name, sizeof(d.product_name), "External USB Keyboard");

	CFMutableDictionaryRef p = annibale_ext_hid_copy_service_properties(&d);
	CHECK(p != NULL);
	CHECK(check_int(p, CFSTR("PrimaryUsagePage"), 0x01));
	CHECK(check_int(p, CFSTR("PrimaryUsage"), 0x06));
	CHECK(check_usage_pair(p, 0, 0x01, 0x06));
	CHECK(check_usage_pair(p, 1, 0x0c, 0x01));
	CHECK(check_bool(p, CFSTR("Built-In"), false));
	CHECK(check_bool(p, CFSTR("KeyboardEnabled"), true));
	CHECK(check_bool(p, CFSTR("SupportsGlobeKey"), true));
	CHECK(check_int(p, CFSTR("HIDKeyboardSupportedModifiers"), 0x92000a));
	CHECK(check_str(p, CFSTR("Transport"), "USB"));
	CHECK(check_str(p, CFSTR("Product"), "External USB Keyboard"));
	CHECK(check_str(p, CFSTR("PhysicalDeviceUniqueID"), "00000000-0000-0000-0000-000000000001"));
	CFRelease(p);
	return 0;
}

static int test_pointer_props(void)
{
	struct annibale_ext_hid_device_desc d;
	memset(&d, 0, sizeof(d));
	d.abi_version = ANNIBALE_EXT_HID_ABI_VERSION;
	d.kind = ANNIBALE_EXT_HID_KIND_POINTER;
	d.transport = ANNIBALE_EXT_HID_TRANSPORT_BLUETOOTH;
	d.present = 1u;
	d.vendor_id = 0x046du;
	d.product_id = 0xb023u;
	d.button_count = 5u;
	d.scroll_axes = 2u;
	d.battery_pct = ANNIBALE_EXT_HID_BATTERY_UNKNOWN;
	snprintf(d.unique_id, sizeof(d.unique_id), "00000000-0000-0000-0000-000000000002");
	snprintf(d.product_name, sizeof(d.product_name), "Bluetooth Mouse");

	CFMutableDictionaryRef p = annibale_ext_hid_copy_service_properties(&d);
	CHECK(p != NULL);
	CHECK(check_int(p, CFSTR("PrimaryUsagePage"), 0x01));
	CHECK(check_int(p, CFSTR("PrimaryUsage"), 0x02));
	CHECK(check_usage_pair(p, 0, 0x01, 0x02));
	CHECK(check_bool(p, CFSTR("Built-In"), false));
	CHECK(check_str(p, CFSTR("Transport"), "Bluetooth"));
	CHECK(check_int(p, CFSTR("HIDPointerButtonCount"), 5));

	CFDictionaryRef rel = (CFDictionaryRef)CFDictionaryGetValue(p, CFSTR("RelativePointer"));
	CFDictionaryRef scr = (CFDictionaryRef)CFDictionaryGetValue(p, CFSTR("Scroll"));
	CHECK(rel != NULL && scr != NULL);
	CFArrayRef rel_elems = (CFArrayRef)CFDictionaryGetValue(rel, CFSTR("Elements"));
	CFArrayRef scr_elems = (CFArrayRef)CFDictionaryGetValue(scr, CFSTR("Elements"));
	CHECK(rel_elems != NULL && CFArrayGetCount(rel_elems) == 7); /* X, Y + 5 buttons */
	CHECK(scr_elems != NULL && CFArrayGetCount(scr_elems) == 2); /* vertical + horizontal */
	CFRelease(p);
	return 0;
}

static int test_gamepad_and_stylus_props(void)
{
	struct annibale_ext_hid_device_desc pad;
	memset(&pad, 0, sizeof(pad));
	pad.abi_version = ANNIBALE_EXT_HID_ABI_VERSION;
	pad.kind = ANNIBALE_EXT_HID_KIND_GAMEPAD;
	pad.transport = ANNIBALE_EXT_HID_TRANSPORT_BLUETOOTH;
	pad.present = 1u;
	pad.vendor_id = 0x057eu;
	pad.product_id = 0x200eu;
	pad.caps = ANNIBALE_EXT_HID_CAP_PAD_HAPTICS | ANNIBALE_EXT_HID_CAP_PAD_SWITCH_PAIR;
	pad.gamepad_profile = annibale_ext_hid_classify_gamepad(pad.vendor_id, pad.product_id);
	pad.battery_pct = 82u;
	snprintf(pad.unique_id, sizeof(pad.unique_id), "00000000-0000-0000-0000-000000000003");
	snprintf(pad.product_name, sizeof(pad.product_name), "Switch Pro Controller");

	CFMutableDictionaryRef p = annibale_ext_hid_copy_service_properties(&pad);
	CHECK(p != NULL);
	CHECK(check_int(p, CFSTR("PrimaryUsagePage"), 0x01));
	CHECK(check_int(p, CFSTR("PrimaryUsage"), 0x05));
	CHECK(check_usage_pair(p, 0, 0x01, 0x05));
	CHECK(check_usage_pair(p, 1, 0x0c, 0x01));
	CHECK(check_bool(p, CFSTR("Built-In"), false));
	CHECK(check_str(p, CFSTR("GameControllerCategory"), "switch"));
	CHECK(check_str(p, CFSTR("JoyConControllerType"), "Pro Controller"));
	CHECK(check_int(p, CFSTR("BatteryLevel"), 82));
	CFRelease(p);

	struct annibale_ext_hid_device_desc pen;
	memset(&pen, 0, sizeof(pen));
	pen.abi_version = ANNIBALE_EXT_HID_ABI_VERSION;
	pen.kind = ANNIBALE_EXT_HID_KIND_STYLUS;
	pen.transport = ANNIBALE_EXT_HID_TRANSPORT_BLUETOOTH;
	pen.present = 1u;
	pen.vendor_id = 0x05acu;
	pen.product_id = 0x0311u;
	pen.battery_pct = 95u;
	snprintf(pen.unique_id, sizeof(pen.unique_id), "00000000-0000-0000-0000-000000000004");
	snprintf(pen.product_name, sizeof(pen.product_name), "Active Stylus");

	p = annibale_ext_hid_copy_service_properties(&pen);
	CHECK(p != NULL);
	CHECK(check_int(p, CFSTR("PrimaryUsagePage"), 0x0d));
	CHECK(check_int(p, CFSTR("PrimaryUsage"), 0x02));
	CHECK(check_usage_pair(p, 0, 0x0d, 0x02));
	CHECK(check_bool(p, CFSTR("Built-In"), false));
	CHECK(check_bool(p, CFSTR("DisplayIntegrated"), false));
	CFRelease(p);

	/* Detached descriptor must return NULL. */
	pen.present = 0u;
	CHECK(annibale_ext_hid_copy_service_properties(&pen) == NULL);
	return 0;
}

int main(void)
{
	int rc = 0;
	rc |= test_keyboard_props();
	rc |= test_pointer_props();
	rc |= test_gamepad_and_stylus_props();
	if (rc == 0) {
		printf("test-annibale-ext-hid-ios: all checks passed\n");
	}
	return rc;
}
"""


def main() -> int:
    if KERNEL_HDR.is_file():
        assert USERLAND_HDR.read_bytes() == KERNEL_HDR.read_bytes(), (
            "kernel and userland annibale_ext_hid.h differ"
        )

    if sys.platform != "darwin":
        print("SKIP: CoreFoundation checks require macOS")
        return 77

    with tempfile.TemporaryDirectory(prefix="annibale-ext-hid-ios-") as td:
        tmp = Path(td)
        src = tmp / "check.c"
        exe = tmp / "check"
        src.write_text(CHECK_SRC)
        subprocess.run([
            "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined",
            "-I", str(SERVICES_DIR), "-framework", "CoreFoundation",
            str(src), "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True, timeout=10)

        xcrun = shutil.which("xcrun")
        if xcrun:
            ios_src = tmp / "ios_check.c"
            ios_src.write_text(
                '#include "annibale_ext_hid_ios.h"\n'
                "CFMutableDictionaryRef make_test_props(const struct annibale_ext_hid_device_desc *d) {\n"
                "    return annibale_ext_hid_copy_service_properties(d);\n"
                "}\n"
            )
            subprocess.run([
                xcrun, "--sdk", "iphoneos", "clang", "-arch", "arm64e",
                "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-I", str(SERVICES_DIR), "-fsyntax-only", str(ios_src),
            ], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
