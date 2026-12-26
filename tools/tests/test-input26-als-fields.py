#!/usr/bin/env python3
"""Read back input26 light events with the host's IOKit field accessors."""
from pathlib import Path
import subprocess
import sys
import tempfile

if sys.platform != "darwin":
    print("SKIP: requires Darwin IOKit")
    sys.exit(77)

services = Path(__file__).resolve().parents[2] / "userland/src/services"
check = r'''
#define main input26_main
#include "input26_service.c"
#undef main
#include <assert.h>
#include <math.h>

extern CFIndex IOHIDEventGetIntegerValue(IOHIDEventRef, uint32_t);
extern double IOHIDEventGetFloatValue(IOHIDEventRef, uint32_t);
extern uint64_t IOHIDEventGetTimeStamp(IOHIDEventRef);

int main(void)
{
    const uint32_t readings[] = { 0, 1, 123, 100000 };
    for (size_t i = 0; i < sizeof(readings) / sizeof(readings[0]); i++) {
        uint32_t lux = readings[i];
        IOHIDEventRef event = create_als_color_event(71, lux, 456, 17, 0);
        assert(event && IOHIDEventGetTimeStamp(event) == 71);
        assert(IOHIDEventGetIntegerValue(event, 0xc0000) == lux);
        assert(IOHIDEventGetIntegerValue(event, 0xc0001) == 456);
        assert(IOHIDEventGetIntegerValue(event, 0xc0002) == 17);
        assert(IOHIDEventGetIntegerValue(event, 0xc0006) == 1);
        assert(IOHIDEventGetFloatValue(event, 0xc000b) == lux);
        assert(IOHIDEventGetFloatValue(event, 0xc000a) == 0);
        double X = IOHIDEventGetFloatValue(event, 0xc0007);
        double Y = IOHIDEventGetFloatValue(event, 0xc0008);
        double Z = IOHIDEventGetFloatValue(event, 0xc0009);
        assert(fabs(Y - (double)lux) < 1e-3);
        if (lux == 0) {
            assert(X == 0.0 && Y == 0.0 && Z == 0.0);
        } else {
            double sum = X + Y + Z;
            assert(sum > 0.0);
            assert(fabs(X / sum - INPUT26_CIE_D65_X) < 1e-3);
            assert(fabs(Y / sum - INPUT26_CIE_D65_Y) < 1e-3);
        }
        CFRelease(event);
    }
    /* Verify warm (2856 K Illuminant A) vs cool (10000 K) CIE XYZ round-trip via Darwin IOKit */
    IOHIDEventRef warm = create_als_color_event(88, 300, 1200, 100, 2856);
    IOHIDEventRef cool = create_als_color_event(89, 300, 1200, 100, 10000);
    assert(warm && cool);
    assert(IOHIDEventGetIntegerValue(warm, 0xc0006) == 1);
    assert(IOHIDEventGetIntegerValue(cool, 0xc0006) == 1);
    double wx = IOHIDEventGetFloatValue(warm, 0xc0007), wy = IOHIDEventGetFloatValue(warm, 0xc0008), wz = IOHIDEventGetFloatValue(warm, 0xc0009);
    double cx = IOHIDEventGetFloatValue(cool, 0xc0007), cy = IOHIDEventGetFloatValue(cool, 0xc0008), cz = IOHIDEventGetFloatValue(cool, 0xc0009);
    assert(fabs(wy - 300.0) < 1e-3 && fabs(cy - 300.0) < 1e-3);
    assert(wx > cx && wz < cz);
    assert(fabs(wx / (wx + wy + wz) - 0.44758) < 2e-3);
    assert(fabs(wy / (wx + wy + wz) - 0.40745) < 2e-3);
    CFRelease(warm);
    CFRelease(cool);
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="input26-als-fields-") as tmp:
    src = Path(tmp) / "fields.c"
    exe = src.with_suffix("")
    src.write_text(check)
    subprocess.run(["cc", "-Os", "-fblocks", "-I", str(services), "-Wl,-dead_strip",
                    "-Wl,-undefined,dynamic_lookup", "-framework", "CoreFoundation", "-framework",
                    "IOKit", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: IOKit light event timestamp, level, raw channels and illuminance in lux")
