#!/usr/bin/env python3
"""Run libannibale-oslog's forwarding (userland/src/inject/oslogwatch.c) on the host.

The kernel's say sysctl, the shared cache range and libtrace's hook and message copies are replaced
by recording stubs, so the constructor runs as it does in a process on the phone: a message is
matched against OSLOG_MATCH with its "[SUBSYSTEM:CATEGORY]" in front, forwarded that way, and the
OSLOG_LINES budget ends the forwarding.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'userland/src/inject/oslogwatch.c'
PRELUDE = r"""
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static char lines[16][256];
static int says;
int fake_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    assert(!strcmp(name, "kern.annibale.say") && !oldp && !oldlenp && newlen == strlen(newp) + 1 && says < 16);
    snprintf(lines[says++], sizeof(lines[0]), "%s", (const char *)newp);
    return 0;
}
#ifndef OSLOG_MASK_PRIVATE
const void *fake_cache_range(size_t *length) { *length = 0; return NULL; }
#endif
#define sysctlbyname fake_sysctlbyname
#define _dyld_get_shared_cache_range fake_cache_range
#define os_log_set_hook fake_set_hook
#define os_log_copy_message_string fake_copy_message
#define os_log_copy_decorated_message fake_copy_decorated
#define OSLOG_LINES 4
#define OSLOG_MATCH "bbu|boot.ctrl|Sahara"
"""
TAIL = r"""
/* a message is "[SUBSYSTEM:CATEGORY]\tTEXT", or TEXT when it has neither */
static os_log_hook_t hook;
os_log_hook_t fake_set_hook(os_log_type_t level, os_log_hook_t h) {
    assert(level == OS_LOG_TYPE_DEFAULT && hook == NULL); hook = h; return NULL;
}
char *fake_copy_message(os_log_message_t message) {
    const char *tab = strchr((const char *)message, '\t');
    return strdup(tab ? tab + 1 : (const char *)message);
}
char *fake_copy_decorated(os_log_type_t type, os_log_message_t message) {
    const char *m = (const char *)message, *tab = strchr(m, '\t');
    char *d;
    (void)type;
    if (tab) assert(asprintf(&d, "2026-11-30 Df CommCenter[67:1a]%.*s %s\n", (int)(tab - m), m, tab + 1) > 0);
    else assert(asprintf(&d, " CommCenter[67:1a] %s\n", m) > 0);
    return d;
}
int main(void) {
#ifdef OSLOG_MASK_PRIVATE
    assert(says == 1 && hook != NULL);
    assert(!strcmp(lines[0], "oslog: forwarding this process's os_log messages"));
    hook(OS_LOG_TYPE_ERROR, (os_log_message_t)"[com.apple.telephony:boot.ctrl]\t<private>");
    assert(says == 2 && !strcmp(lines[1], "oslog error: [com.apple.telephony:boot.ctrl] <private>"));
#else
    assert(says == 2 && hook != NULL);
    assert(!strcmp(lines[0], "oslog: no shared cache range found; private payloads stay masked"));
    assert(!strcmp(lines[1], "oslog: forwarding this process's os_log messages"));
    hook(OS_LOG_TYPE_DEFAULT, (os_log_message_t)"[com.apple.telephony:boot.mod]\tunrelated");
    hook(OS_LOG_TYPE_DEFAULT, (os_log_message_t)"unrelated either");
    assert(says == 2);
    hook(OS_LOG_TYPE_DEFAULT, (os_log_message_t)"[com.apple.telephony.abm:bbu]\t8192:Waiting for Hello\n");
    assert(!strcmp(lines[2], "oslog default: [com.apple.telephony.abm:bbu] 8192:Waiting for Hello "));
    hook(OS_LOG_TYPE_DEFAULT, (os_log_message_t)"[com.apple.telephony:boot.ctrl]\t{ChipID=0x1f30e1}");
    assert(!strcmp(lines[3], "oslog default: [com.apple.telephony:boot.ctrl] {ChipID=0x1f30e1}"));
    hook(OS_LOG_TYPE_ERROR, (os_log_message_t)"Sahara\nfailed");
    assert(!strcmp(lines[4], "oslog error: Sahara failed"));
    hook(OS_LOG_TYPE_DEFAULT, (os_log_message_t)"[com.apple.telephony.abm:bbu]\t3:done");
    hook(OS_LOG_TYPE_DEFAULT, (os_log_message_t)"[com.apple.telephony.abm:bbu]\t3:more");
    hook(OS_LOG_TYPE_DEFAULT, (os_log_message_t)"[com.apple.telephony.abm:bbu]\t3:and more");
    assert(says == 7 && !strcmp(lines[5], "oslog default: [com.apple.telephony.abm:bbu] 3:done"));
    assert(!strcmp(lines[6], "oslog: line limit reached, later messages are not forwarded"));
#endif
    for (int i = 0; i < says; i++) puts(lines[i]);
    return 0;
}
"""


def main():
    compiler = shlex.split(os.environ.get('CC', 'clang'))
    source = PRELUDE + SOURCE.read_text() + TAIL
    with tempfile.TemporaryDirectory(prefix='oslogwatch-') as temporary:
        cfile, binary = Path(temporary) / 'test.c', Path(temporary) / 'test'
        cfile.write_text(source)
        for flags in ([], ['-DOSLOG_MASK_PRIVATE']):
            subprocess.run(compiler + flags + ['-fblocks', '-Wall', '-Wextra', '-Werror',
                                               str(cfile), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
