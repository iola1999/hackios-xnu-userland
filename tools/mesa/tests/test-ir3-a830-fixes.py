#!/usr/bin/env python3
"""Build and run the Mesa 26.2.5 ir3/A830 fixes regression (0041-0049) without a GPU."""

import argparse
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile


VERSION = "26.2.5"
ARCHIVE_SHA256 = "794b3d1729075dae7ebd47c7283b7ca0cdb5dec668f7f11cc0a5d82f6138a0a5"

IR3_TARGET = "src/freedreno/ir3/ir3_a830_fixes_test"
FD6_TARGET = "src/gallium/drivers/freedreno/fd6_a830_fixes_test"
COMPILE_CHECK_TARGETS = [
    "src/gallium/drivers/freedreno/libfreedreno.a",
    "src/freedreno/vulkan/libvulkan_freedreno.dylib.p/tu_shader.cc.o",
    "src/freedreno/vulkan/libvulkan_freedreno.dylib.p/tu_pipeline.cc.o",
]

NEW_PATCHES = (
    "0041-ir3-legalize-gpr-last-use.patch",
    "0042-ir3-fail-compile-without-abort.patch",
    "0043-ir3-compute-samgq-per-thread.patch",
    "0044-ir3-ubo-64bit-global-base-offset.patch",
    "0045-ir3-no-64bit-phis-from-opt-if.patch",
    "0046-ir3-subgroup-invocation-from-fiber-id.patch",
    "0047-ir3-legalize-loop-exit-jp.patch",
    "0048-a830-degenerate-prims-quirk.patch",
    "0049-fd-linear-import-unpadded-sysmem.patch",
)

IR3_REG_BASE = """
executable('ir3_a830_fixes_test', 'tests/a830_fixes.c',
  link_with: libfreedreno_ir3,
  dependencies: [idep_mesautil, idep_nir],
  include_directories: [inc_freedreno, inc_include, inc_src])
"""

IR3_REG_FIXED = """
executable('ir3_a830_fixes_test', 'tests/a830_fixes.c',
  c_args: ['-DIR3_A830_FIXES_QUIRK'],
  link_with: libfreedreno_ir3,
  dependencies: [idep_mesautil, idep_nir],
  include_directories: [inc_freedreno, inc_include, inc_src])
"""

FD6_REG = """
executable(
  'fd6_a830_fixes_test',
  [
    'fd6_a830_fixes_test.cc',
    'a6xx/fd6_rasterizer.cc',
    'a6xx/fd6_resource.cc',
    freedreno_tracepoints[1],
    freedreno_xml_header_files,
  ],
  include_directories : freedreno_includes,
  cpp_args : [freedreno_cpp_args],
  dependencies : [
    idep_mesautil,
    idep_nir_headers,
  ],
  link_with : [
    libfreedreno_common,
    libfreedreno_layout,
  ],
  build_by_default : false,
  install : false,
)
"""

# (binary, case, baseline needle, fixed needle)
IR3_CASES = [
    ("ir3", "last-use", "with (last)=2", "with (last)=0"),
    ("ir3", "fail-compile", "Unhandled intrinsic type: load_ray_launch_id",
     "fail-compile: process still running"),
    ("ir3", "fail-infinite-loop", "", "fail-infinite-loop: process still running"),
    ("ir3", "fail-max-waves", "impossible to have enough concurrent waves",
     "fail-max-waves: variable="),
    ("ir3", "samgq", "samgq=1 samgp0-3=0", "samgq=0 samgp0-3=4"),
    ("ir3", "ubo64", "src_bit_size == bit_size", "ubo64: ldg.k=1"),
    ("ir3", "phi64", "64-bit phis handed to the backend=1",
     "64-bit phis handed to the backend=0"),
    ("ir3", "fiber", "fiber: getfiberid=0", "fiber: getfiberid=1"),
    ("ir3", "loop-exit-jp", "without (jp) behind=1", "without (jp) behind=0"),
]

FD6_CASES = [
    ("fd6", "rasterizer-quirk", "a830-fill: vpc=3 pc=3 gras=3",
     "a830-fill: vpc=3 pc=2 gras=3"),
    ("fd6", "linear-import-sysmem", "odd-height-in-large-bo: ok=1 sysmem_only=0",
     "odd-height-in-large-bo: ok=1 sysmem_only=1"),
]


def run(command, work, env, log_name, expected=0, stdin=None):
    log = work / log_name
    print(f"Running {command[0]} -> {log.name}", flush=True)
    with log.open("w") as output:
        result = subprocess.run(command, cwd=work, env=env, stdin=stdin,
                                stdout=output, stderr=subprocess.STDOUT)
    if result.returncode != expected:
        raise RuntimeError(f"{log}: exit {result.returncode}, expected {expected}")


def apply_patch(patch_path, mesa, work, env, log_name):
    if not patch_path.is_file():
        raise RuntimeError(f"missing {patch_path}")
    with patch_path.open() as source:
        run(["patch", "-t", "-N", "-F", "0", "-p1", "-d", str(mesa)],
            work, env, log_name, stdin=source)


def run_case(executable, case, work, env, log_name):
    log = work / log_name
    with log.open("w") as output:
        result = subprocess.run([executable, case], cwd=work, env=env,
                                stdout=output, stderr=subprocess.STDOUT)
    return result.returncode, log.read_text(errors="replace")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", required=True, type=Path,
                        help="local mesa-26.2.5.tar.xz (hash checked)")
    parser.add_argument("--work-dir", required=True, type=Path,
                        help="new directory for isolated source, build and logs")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if sys.version_info < (3, 12):
        parser.error("Python 3.12 or later is required")

    for module in ("mako", "yaml", "packaging", "mesonbuild"):
        if importlib.util.find_spec(module) is None:
            parser.error(f"the current Python needs {module}")
    env = os.environ.copy()
    env["PATH"] = str(Path(sys.executable).parent) + os.pathsep + env["PATH"]
    for key in ("IR3_SHADER_DEBUG", "IR3_SHADER_OVERRIDE_PATH", "NIR_DEBUG"):
        env.pop(key, None)
    for program in ("ninja", "bison", "flex", "patch", "pkg-config"):
        if shutil.which(program, path=env["PATH"]) is None:
            parser.error(f"{program} must be available in PATH")

    archive = args.archive.resolve(strict=True)
    with archive.open("rb") as source:
        digest = hashlib.file_digest(source, "sha256").hexdigest()
    if digest != ARCHIVE_SHA256:
        parser.error("archive SHA-256 differs from the pinned Mesa 26.2.5 release")

    work = args.work_dir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    with tarfile.open(archive) as source:
        source.extractall(work, filter="data")
    mesa = work / f"mesa-{VERSION}"
    tests_dir = Path(__file__).resolve().parent
    mesa_tools = tests_dir.parent
    rebase_dir = mesa_tools / "rebase-26"

    # Apply the existing K90 base stack (common patches + rebase-26 up to 0040)
    # strictly with --fuzz=0 before building the baseline.
    new_set = set(NEW_PATCHES)
    base_patches = sorted(mesa_tools.glob("*.patch")) + [
        p for p in sorted(rebase_dir.glob("*.patch")) if p.name not in new_set
    ]
    base_log = work / "base-patches.log"
    with base_log.open("w") as output:
        for patch_path in base_patches:
            with patch_path.open() as source:
                result = subprocess.run(
                    ["patch", "-t", "-N", "-F", "0", "-p1", "-d", str(mesa)],
                    cwd=work, env=env, stdin=source,
                    stdout=output, stderr=subprocess.STDOUT)
            if result.returncode != 0:
                raise RuntimeError(f"base patch {patch_path.name} failed ({base_log})")

    shutil.copytree(mesa_tools / "annibale-drm", mesa / "src/annibale-drm", dirs_exist_ok=True)
    shutil.copytree(mesa_tools / "air", mesa / "src/compiler/air", dirs_exist_ok=True)

    shutil.copyfile(tests_dir / "ir3-a830-fixes.c", mesa / "src/freedreno/ir3/tests/a830_fixes.c")
    shutil.copyfile(tests_dir / "fd6-a830-fixes.cc",
                    mesa / "src/gallium/drivers/freedreno/fd6_a830_fixes_test.cc")
    ir3_meson = mesa / "src/freedreno/ir3/meson.build"
    ir3_meson_orig = ir3_meson.read_text()
    ir3_meson.write_text(ir3_meson_orig + IR3_REG_BASE)
    with (mesa / "src/gallium/drivers/freedreno/meson.build").open("a") as build_file:
        build_file.write(FD6_REG)

    setup = [sys.executable, "-m", "mesonbuild.mesonmain", "setup",
             "build", str(mesa), "--wrap-mode=nofallback",
             "-Dplatforms=", "-Dgallium-drivers=softpipe,freedreno",
             "-Dvulkan-drivers=freedreno", "-Dtools=freedreno",
             "-Dglx=disabled", "-Degl=disabled", "-Dllvm=disabled",
             "-Dlibunwind=disabled", "-Dbuild-tests=false",
             "-Dvideo-codecs=", "-Dgallium-va=disabled", "-Dglvnd=disabled"]
    run(setup, work, env, "setup.log")

    ninja_base = ["ninja", "-C", "build", "-j", str(args.jobs), IR3_TARGET, FD6_TARGET]
    run(ninja_base, work, env, "baseline-build.log")

    bins = {
        "ir3": str(work / "build" / IR3_TARGET),
        "fd6": str(work / "build" / FD6_TARGET),
    }

    for which, case, base_needle, _ in IR3_CASES + FD6_CASES:
        rc, text = run_case(bins[which], case, work, env, f"baseline-{case}.log")
        if rc == 0:
            raise RuntimeError(f"baseline unexpectedly passed {case}")
        if base_needle and base_needle not in text:
            raise RuntimeError(f"baseline {case} did not report {base_needle!r}")
        print(f"baseline {case}: reproduced failure (exit {rc})", flush=True)

    for name in NEW_PATCHES:
        apply_patch(rebase_dir / name, mesa, work, env, f"{name}.log")

    ir3_meson.write_text(ir3_meson_orig + IR3_REG_FIXED)
    ninja_fixed = ["ninja", "-C", "build", "-j", str(args.jobs),
                   IR3_TARGET, FD6_TARGET] + COMPILE_CHECK_TARGETS
    run(ninja_fixed, work, env, "fixed-build.log")

    fixed_cases = IR3_CASES + FD6_CASES + [
        ("ir3", "degenerate-quirk", "", "chip 0xffff44050000 quirk=1"),
    ]
    for which, case, _, fixed_needle in fixed_cases:
        rc, text = run_case(bins[which], case, work, env, f"fixed-{case}.log")
        if rc != 0:
            raise RuntimeError(f"fixed {case} exited {rc} (see fixed-{case}.log)")
        if fixed_needle not in text:
            raise RuntimeError(f"fixed {case} did not report {fixed_needle!r}")
        if f"{case} failures=0" not in text:
            raise RuntimeError(f"fixed {case} did not report failures=0")
        print(f"fixed {case}: PASS", flush=True)

    print(f"PASS: all {len(IR3_CASES) + len(FD6_CASES)} baseline regressions reproduced, "
          f"all {len(fixed_cases)} fixed checks and compile targets pass. Logs: {work}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, tarfile.TarError) as error:
        sys.exit(str(error))
