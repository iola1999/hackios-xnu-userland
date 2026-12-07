#!/usr/bin/env python3
"""Check annsh's formatter against the Darwin sysctl OID format contract."""
from pathlib import Path
import subprocess
import sys
import tempfile


if sys.platform != "darwin":
    print("annsh: sysctl OID format test requires Darwin headers")
    sys.exit(77)


SOURCE = Path(__file__).resolve().parents[2] / "userland/src/apps/annsh.c"
HARNESS = r"""
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

#define out(...) do { printf(__VA_ARGS__); putchar('\n'); } while (0)

static int mock_sysctl(int *mib, unsigned count, void *outbuf, size_t *size, void *in, size_t inlen)
{
    static const unsigned kinds[] = {0, CTLTYPE_INT, CTLTYPE_INT, CTLTYPE_STRING, CTLTYPE_OPAQUE};
    static const char *const formats[] = {"", "I", "IU", "A", "S,test"};
    assert(count == 3 && mib[0] == 0 && mib[1] == 4 && in == NULL && inlen == 0);
    unsigned oid = (unsigned)mib[2];
    if (oid == 0)
        return -1;
    assert(oid < sizeof kinds / sizeof *kinds);
    size_t len = strlen(formats[oid]) + 1;
    assert(*size >= sizeof(unsigned) + len);
    memcpy(outbuf, &kinds[oid], sizeof(unsigned));
    memcpy((char *)outbuf + sizeof(unsigned), formats[oid], len);
    *size = sizeof(unsigned) + len;
    return 0;
}
#define sysctl mock_sysctl
"""
CASES = r"""
int main(void)
{
    int oid = 1;
    uint32_t current = (uint32_t)(int32_t)-151;
    out_sysctl_value("battery_current_ma", (unsigned char *)&current, sizeof(current), &oid, 1);
    oid = 2;
    current = UINT32_MAX;
    out_sysctl_value("unsigned", (unsigned char *)&current, sizeof(current), &oid, 1);
    oid = 3;
    unsigned char status[] = "ABC";
    out_sysctl_value("status", status, sizeof(status), &oid, 1);
    oid = 4;
    out_sysctl_value("opaque", status, sizeof(status), &oid, 1);
    oid = 0;
    out_sysctl_value("missing_format", status, sizeof(status), &oid, 1);
    return 0;
}
"""

text = SOURCE.read_text()
formatter = "static void\nout_sysctl_value(" + text.split("static void\nout_sysctl_value(", 1)[1].split("\n}\n", 1)[0] + "\n}\n"
with tempfile.TemporaryDirectory() as directory:
    src = Path(directory) / "formatter.c"
    src.write_text(HARNESS + formatter + CASES)
    binary = src.with_suffix("")
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(binary)], check=True)
    result = subprocess.check_output([binary], text=True)
    assert result.splitlines() == [
        "battery_current_ma = -151",
        "unsigned = 4294967295",
        "status = ABC",
        "opaque: 4 bytes",
        "missing_format: 4 bytes",
    ], result
print("annsh: sysctl numbers, strings and opaque values use the OID format")
