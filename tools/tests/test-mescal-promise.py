#!/usr/bin/env python3
"""Host test for the whole weather signing library (src/inject/inject_mescal.m).

Builds the library for macOS arm64e with only the sapd port changed and loads it
into a Swift program named Weather. The program defines a function under sign's
mangled name, so the constructor, entry rewrite, trampoline and Promise return
all run, with pointer authentication on and against the host's TeaFoundation.

The Swift calling convention is the same on the device, but the device runs the
23G90 TeaFoundation and the real WeatherDaemon function; this test does not cover
those. Exits 77 when the host cannot run it.
"""
import hashlib
import http.server
import platform
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
INJECT = ROOT / "userland/src/inject"
SOURCES = [str(INJECT / name) for name in ("inject_mescal.m", "mescal_patch.c", "mescal_sapd.c")]
TARGET = ["-target", "arm64e-apple-macos26.0"]
TEA = "/System/Library/PrivateFrameworks/TeaFoundation.framework"
ROUNDS = 400

PROGRAM = r'''
import Foundation

struct Refused: Error {}
var originalThrows = false

@_silgen_name("$s13WeatherDaemon18WDSJWTMescalSignerC4sign4data16bundleIdentifier13TeaFoundation7PromiseCy0J04DataVGAL_SStKF")
@inline(never) public func sign(_ data: Data, _ bundle: String) throws -> AnyObject {
    if originalThrows { throw Refused() }
    return "original \(bundle) \(data.map { String(format: "%02x", $0) }.joined())" as NSString
}

func resolved(_ value: Any) -> Data? {
    if let data = value as? Data { return data }
    for child in Mirror(reflecting: value).children {
        if let data = resolved(child.value) { return data }
    }
    return nil
}

func footprint() -> UInt64 {
    var info = task_vm_info_data_t()
    var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.size / MemoryLayout<natural_t>.size)
    let kr = withUnsafeMutablePointer(to: &info) {
        $0.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
            task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), $0, &count)
        }
    }
    precondition(kr == KERN_SUCCESS)
    return info.phys_footprint
}

let mode = CommandLine.arguments[2]
precondition(dlopen("''' + TEA + r'''/TeaFoundation", RTLD_NOW) != nil)
// macOS lets a thread write MAP_JIT memory only while this is off.
let jit = unsafeBitCast(dlsym(UnsafeMutableRawPointer(bitPattern: -2), "pthread_jit_write_protect_np"),
                        to: (@convention(c) (Int32) -> Void).self)
jit(0)
precondition(dlopen(CommandLine.arguments[1], RTLD_NOW) != nil)
jit(1)

let call: (Data, String) throws -> AnyObject = sign
let digest = Data(#"{"bundleId":"com.apple.weather.widget"}"#.utf8)
switch mode {
case "once":
    let result = try call(digest, "com.apple.weather")
    if let text = result as? String { print(text) } else {
        print("\(type(of: result)) \(resolved(result)!.map { String(format: "%02x", $0) }.joined())")
    }
case "throw":
    originalThrows = true
    do { _ = try call(digest, "com.apple.weather"); print("returned") } catch { print("threw \(error)") }
default:
    let size = 65536
    var freed = 0
    var before: UInt64 = 0
    for round in 0..<(''' + str(ROUNDS) + r''' + 50) {
        if round == 50 { before = footprint() }
        try autoreleasepool {
            let bytes = UnsafeMutableRawPointer.allocate(byteCount: size, alignment: 16)
            memset(bytes, 0x5a, size)
            let data = Data(bytesNoCopy: bytes, count: size, deallocator: .custom { p, _ in freed += 1; p.deallocate() })
            let result = try call(data, "com.apple.weather")
            precondition(resolved(result)!.count == 20 + 3)
            precondition(data.allSatisfy { $0 == 0x5a })
        }
    }
    print("freed \(freed) grew \((Int64(footprint()) - Int64(before)) / 1048576)")
}
'''


class Sapd(http.server.BaseHTTPRequestHandler):
    status = 200

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        reply = b"SIG" + body[::-1] if self.status == 200 else b""
        self.send_response(self.status)
        self.send_header("Content-Length", str(len(reply)))
        self.end_headers()
        self.wfile.write(reply)

    def log_message(self, *args):
        pass


def main():
    if sys.platform != "darwin" or platform.machine() != "arm64" or not Path(TEA).exists():
        print("SKIP: needs an Apple silicon Mac with TeaFoundation")
        return 77
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Sapd)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    xcrun = ["/usr/bin/xcrun", "-sdk", "macosx"]
    failures = []

    with tempfile.TemporaryDirectory(prefix="mescal-promise-") as temporary:
        work = Path(temporary)
        library = work / "libmescal.dylib"
        subprocess.run([*xcrun, "clang", *TARGET, "-O1", "-Wall", "-Wextra", "-Werror", "-fno-objc-arc",
                        "-framework", "Foundation", "-dynamiclib", f"-DMESCAL_SAPD_PORT={server.server_port}u",
                        *SOURCES, "-lobjc", "-o", str(library)], check=True)
        source = work / "program.swift"
        source.write_text(PROGRAM)
        weather = work / "Weather"
        subprocess.run([*xcrun, "swiftc", *TARGET, "-swift-version", "5", str(source),
                        "-Xlinker", "-export_dynamic", "-o", str(weather)], check=True)
        other = work / "Other"
        other.write_bytes(weather.read_bytes())
        other.chmod(0o755)

        def run(program, mode):
            return subprocess.run([str(program), str(library), mode], capture_output=True, text=True,
                                  timeout=120, env={"MallocScribble": "1"})

        def check(name, result, expected, logged=None):
            good = result.returncode == 0 and result.stdout.strip() == expected
            good = good and (logged is None or logged in result.stderr)
            print("PASS" if good else "FAIL", name)
            if not good:
                failures.append(name)
                print(f"  rc={result.returncode} stdout={result.stdout!r}\n  stderr={result.stderr[-1500:]!r}")

        if run(other, "once").returncode < 0:
            print("SKIP: this host does not run third-party arm64e programs")
            return 77
        payload = b'{"bundleId":"com.apple.weather.widget"}'
        sha1_digest = hashlib.sha1(payload).digest()
        original = "original com.apple.weather " + payload.hex()
        signed = "Promise<Data> " + (b"SIG" + sha1_digest[::-1]).hex()

        check("signature comes back in a resolved Promise<Data>", run(weather, "once"), signed, "entry hook installed")
        result = run(weather, "loop")
        fields = result.stdout.split()
        owned = (result.returncode == 0 and len(fields) == 4 and int(fields[1]) == ROUNDS + 50 and int(fields[3]) < 10)
        print("PASS" if owned else "FAIL", "arguments and results are neither leaked nor over-released")
        if not owned:
            failures.append("ownership")
            print(f"  rc={result.returncode} stdout={result.stdout!r} stderr={result.stderr[-600:]!r}")
        check("another process name is left alone", run(other, "once"), original)
        Sapd.status = 503
        check("503 runs the original with its arguments intact", run(weather, "once"), original, "entry hook installed")
        check("an error thrown by the original still reaches the caller", run(weather, "throw"), "threw Refused()")
        server.shutdown()
        server.server_close()
        check("no sapd runs the original", run(weather, "once"), original, "entry hook installed")

    print("mescal promise return:", "FAILED " + ", ".join(failures) if failures else "all checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
