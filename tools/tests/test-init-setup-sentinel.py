#!/usr/bin/env python3
"""Host ASan+UBSan tests for GH #28 purplebuddy.sentinel pre-creation in userland/src/boot/init.c."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INIT_PATH = ROOT / "userland/src/boot/init.c"
MINI_H_PATH = ROOT / "userland/libmini/mini.h"
MINI_C_PATH = ROOT / "userland/libmini/mini.c"


def extract_function(text, name):
    marker = "\n" + name + "("
    pos = text.index(marker)
    start = text.rfind("\nstatic ", 0, pos) + 1
    begin = text.index("{", pos)
    depth = 1
    end = begin + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end] + "\n"


def main():
    init_src = INIT_PATH.read_text()
    mini_h = MINI_H_PATH.read_text()
    mini_c = MINI_C_PATH.read_text()

    # Contract checks on libmini syscall numbers and init.c boot ordering.
    assert "SYS_sem_open = 268" in mini_h and "SYS_sem_close = 269" in mini_h
    assert "O_CREAT         0x200" in mini_h
    assert "#define SEM_FAILED      ((sem_t *)-1)" in mini_h
    assert "SC(SYS_sem_open, name, oflag, mode, value, 0, 0)" in mini_c
    assert "SC(SYS_sem_close, sem, 0, 0, 0, 0, 0)" in mini_c

    main_pos = init_src.index("\nmain(")
    main_body = init_src[main_pos:]
    assert main_body.index("restore_var();") < main_body.index("configure_setup_sentinel();")
    assert main_body.index("configure_setup_sentinel();") < main_body.index('run_rc(in_image("/etc/rc"));')

    fn = extract_function(init_src, "configure_setup_sentinel")

    harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int sem_t;
#define SEM_FAILED ((sem_t *)-1)
#define O_CREAT 0x200
#define printf(...) ((void)0)

struct stat { int dummy; };

static int mock_stat_rc;
static char last_stat_path[128];
static unsigned open_calls, close_calls;
static char last_sem_name[64];
static int last_oflag, last_mode;
static unsigned last_value;
static sem_t *mock_sem_ret;
static sem_t *last_closed;

static int stat(const char *path, struct stat *st) {
    (void)st;
    snprintf(last_stat_path, sizeof(last_stat_path), "%s", path);
    return mock_stat_rc;
}

static sem_t *sem_open(const char *name, int oflag, int mode, unsigned value) {
    open_calls++;
    snprintf(last_sem_name, sizeof(last_sem_name), "%s", name);
    last_oflag = oflag;
    last_mode = mode;
    last_value = value;
    if (mock_sem_ret == SEM_FAILED) errno = EACCES;
    return mock_sem_ret;
}

static int sem_close(sem_t *sem) {
    close_calls++;
    last_closed = sem;
    return 0;
}

''' + fn + r'''

int main(void) {
    /* 1. Missing purplebuddy plist: sentinel must NOT be created */
    mock_stat_rc = -1;
    open_calls = close_calls = 0;
    configure_setup_sentinel();
    assert(strcmp(last_stat_path, "/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist") == 0);
    assert(open_calls == 0 && close_calls == 0);

    /* 2. Present plist + XNU sem_open returning fd index 0 (NULL pointer value, still valid!) */
    mock_stat_rc = 0;
    mock_sem_ret = (sem_t *)(uintptr_t)0;
    open_calls = close_calls = 0;
    last_closed = SEM_FAILED;
    configure_setup_sentinel();
    assert(open_calls == 1 && close_calls == 1);
    assert(strcmp(last_sem_name, "purplebuddy.sentinel") == 0);
    assert(last_oflag == O_CREAT && last_mode == 0444 && last_value == 1);
    assert(last_closed == (sem_t *)(uintptr_t)0);

    /* 3. Present plist + XNU sem_open returning fd index 3 */
    mock_sem_ret = (sem_t *)(uintptr_t)3;
    open_calls = close_calls = 0;
    last_closed = SEM_FAILED;
    configure_setup_sentinel();
    assert(open_calls == 1 && close_calls == 1 && last_closed == (sem_t *)(uintptr_t)3);

    /* 4. sem_open failure (SEM_FAILED): must NOT call sem_close */
    mock_sem_ret = SEM_FAILED;
    open_calls = close_calls = 0;
    configure_setup_sentinel();
    assert(open_calls == 1 && close_calls == 0);

    puts("init purplebuddy.sentinel pre-creation: ok");
    return 0;
}
'''

    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(harness)
        subprocess.run(
            ["clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
             "-fno-sanitize-recover=all", "-o", str(exe), str(src)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
