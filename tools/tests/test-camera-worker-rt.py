#!/usr/bin/env python3
"""Verify camera worker time-constraint policy clamping and Mach RT activation."""
from pathlib import Path
import subprocess
import sys
import tempfile

if sys.platform != "darwin":
    print("SKIP: requires Darwin Mach thread_policy_set")
    sys.exit(77)

SERVICES = Path(__file__).resolve().parents[2] / "userland/src/services"
WORKER_INC = (SERVICES / "camera_device_worker.inc").read_text()
START = WORKER_INC.index("static kern_return_t\nworker_set_realtime(")
END = WORKER_INC.index("\nstatic void *\nworker(", START)
FUNC = WORKER_INC[START:END]

CHECK = f'''
#include <assert.h>
#include <mach/mach_init.h>
#include <mach/mach_port.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

static int stub_mode;
static thread_time_constraint_policy_data_t last_policy;
static unsigned stub_calls;

static kern_return_t
checked_thread_policy_set(thread_t thread, thread_policy_flavor_t flavor,
    thread_policy_t policy_info, mach_msg_type_number_t count)
{{
    if (stub_mode) {{
        assert(flavor == THREAD_TIME_CONSTRAINT_POLICY);
        assert(count == THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        last_policy = *(const thread_time_constraint_policy_data_t *)policy_info;
        stub_calls++;
        return KERN_SUCCESS;
    }}
    return thread_policy_set(thread, flavor, policy_info, count);
}}

#define thread_policy_set checked_thread_policy_set
{FUNC}
#undef thread_policy_set

int
main(void)
{{
    mach_timebase_info_data_t tb24 = {{ .numer = 125, .denom = 3 }};
    assert(worker_set_realtime(NULL, 30000) == KERN_INVALID_ARGUMENT);
    mach_timebase_info_data_t bad = {{ 0, 1 }};
    assert(worker_set_realtime(&bad, 30000) == KERN_INVALID_ARGUMENT);

    stub_mode = 1;
    /* 30 fps at 24 MHz: period 799999 ticks (33.33 ms), computation 533332, constraint 719999 */
    assert(worker_set_realtime(&tb24, 30000) == KERN_SUCCESS);
    assert(last_policy.period == 799999u);
    assert(last_policy.computation == 533332u);
    assert(last_policy.constraint == 719999u);
    assert(last_policy.preemptible == TRUE);

    /* Low/zero fps: 0 defaults to 33.33 ms, 10 fps clamps to 50 ms max period */
    assert(worker_set_realtime(&tb24, 0) == KERN_SUCCESS);
    assert(last_policy.period == 799999u);
    assert(worker_set_realtime(&tb24, 10000) == KERN_SUCCESS);
    assert(last_policy.period == 1200000u);

    /* Very high fps clamps to 8 ms min period */
    assert(worker_set_realtime(&tb24, 240000) == KERN_SUCCESS);
    assert(last_policy.period == 192000u);
    assert(last_policy.computation < last_policy.constraint);
    assert(last_policy.constraint < last_policy.period);
    assert(stub_calls == 4u);

    /* Exercise real Darwin thread_policy_set on this thread */
    stub_mode = 0;
    mach_timebase_info_data_t host_tb = {{ 0, 0 }};
    mach_timebase_info(&host_tb);
    assert(worker_set_realtime(&host_tb, 30000) == KERN_SUCCESS);
    thread_extended_info_data_t info;
    mach_msg_type_number_t cnt = THREAD_EXTENDED_INFO_COUNT;
    assert(thread_info(mach_thread_self(), THREAD_EXTENDED_INFO, (thread_info_t)&info, &cnt) == KERN_SUCCESS);
    assert(info.pth_policy == POLICY_RR || info.pth_policy == 2);
    return 0;
}}
'''

with tempfile.TemporaryDirectory(prefix="camera-worker-rt-") as tmp:
    src = Path(tmp) / "check.c"
    exe = src.with_suffix("")
    src.write_text(CHECK)
    subprocess.run(["cc", "-Os", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=10)
print("PASS: camera worker_set_realtime bounds and Darwin RT activation verified")
