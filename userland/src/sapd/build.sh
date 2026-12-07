#!/bin/sh
# Build sapd (see README.md) on a macOS host.
#
#   build.sh OUT_DIR          iOS arm64 sapd plus the sapd-home asset tree
#   build.sh --host OUT_DIR   macOS sapd plus sapd-home, for checks on the host
#
# Needs Go, Xcode with the iPhoneOS SDK, and for the iOS build cmake and ninja.
# Environment:
#   SAPD_ASSETS      directory holding CommerceKit, CommerceCore, CoreFP and
#                    CoreFP.icxs to stage instead of downloading them
#                    (default: ipatool's cache under ~/Library/Caches, if any)
#   UNICORN_TARBALL  local copy of the Unicorn 2.1.4 source tarball
#   IOS_MIN          iOS deployment target (default 15.0)
#   JOBS             parallel jobs for the Unicorn build
#   GOTOOLCHAIN      Go toolchain (default go1.25.5). Go 1.26's arm64 runtime spins
#                    with CNTFRQ_EL0/CNTVCT_EL0 reads (runtime.procyieldAsm); the K90
#                    kernel traps those at EL0 and sapd died with SIGILL on
#                    2026-12-08. Go 1.25 spins with YIELD only.
set -eu
export GOTOOLCHAIN="${GOTOOLCHAIN:-go1.25.5}"

host=0
if [ "${1:-}" = --host ]; then
	host=1
	shift
fi
[ $# -eq 1 ] || { echo "usage: $0 [--host] OUT_DIR" >&2; exit 2; }

here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$1"
out=$(CDPATH='' cd -- "$1" && pwd)

ipatool=github.com/majd/ipatool/v2@v2.7.0
unicorn_url=https://github.com/unicorn-engine/unicorn/archive/refs/tags/2.1.4.tar.gz
unicorn_sha256=ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4
ios_min=${IOS_MIN:-15.0}

work=$(mktemp -d "${TMPDIR:-/tmp}/sapd-build.XXXXXX")
trap 'rm -rf "$work"' EXIT INT TERM
export TMPDIR="$work"

# internal/sap can only be imported from inside the ipatool module, so main.go
# is built as cmd/sapd in a writable copy of the verified module.
go mod download "$ipatool"
cp -R "$(go env GOMODCACHE)/$ipatool" "$work/ipatool"
chmod -R u+w "$work/ipatool"
mkdir "$work/ipatool/cmd/sapd"
cp "$here/main.go" "$work/ipatool/cmd/sapd/"

gobuild() {
	(cd "$work/ipatool" && go build -trimpath -buildvcs=false -ldflags='-s -w' "$@" ./cmd/sapd)
}

# The host binary is the --host deliverable and, in both modes, the tool that
# stages the Apple assets: -prefetch checks each file's size and SHA-256 and
# downloads the set from Apple's software update server when any is missing.
(unset GOOS GOARCH && gobuild -o "$work/sapd-host")

assets=$out/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2
staged=${SAPD_ASSETS:-$HOME/Library/Caches/ipatool/sap/apple-assets-v2}
mkdir -p "$assets"
for f in CommerceKit CommerceCore CoreFP CoreFP.icxs; do
	if [ -f "$staged/$f" ] && [ ! "$staged/$f" -ef "$assets/$f" ]; then
		cp "$staged/$f" "$assets/$f"
	fi
done
"$work/sapd-host" -home "$out/sapd-home" -prefetch
chmod -R u=rwX,go=rX "$out/sapd-home"

if [ "$host" = 1 ]; then
	cp "$work/sapd-host" "$out/sapd"
else
	for tool in cmake ninja; do
		command -v "$tool" >/dev/null || { echo "$tool is required" >&2; exit 1; }
	done

	SDKROOT=$(xcrun --sdk iphoneos --show-sdk-path)
	CC=$(xcrun --sdk iphoneos --find clang)
	IPHONEOS_DEPLOYMENT_TARGET=$ios_min
	export SDKROOT CC IPHONEOS_DEPLOYMENT_TARGET

	tarball=${UNICORN_TARBALL:-$work/unicorn.tar.gz}
	[ -n "${UNICORN_TARBALL:-}" ] || curl -fL --retry 3 -o "$tarball" "$unicorn_url"
	echo "$unicorn_sha256  $tarball" | shasum -a 256 -c -
	tar -xzf "$tarball" -C "$work"
	# ipatool's patch: iOS processes outside an app sandbox cannot use MAP_JIT,
	# so the translation buffer is switched between RW and RX with mprotect.
	patch -d "$work/unicorn-2.1.4" -p1 <"$work/ipatool/tools/patches/unicorn-ios.patch"

	# Unicorn's CMakeLists builds a macOS universal library unless ARCHFLAGS
	# names a single architecture.
	ARCHFLAGS='-arch arm64' cmake -S "$work/unicorn-2.1.4" -B "$work/unicorn-build" -G Ninja \
		-DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT="$SDKROOT" \
		-DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET="$ios_min" \
		-DCMAKE_C_FLAGS="-target arm64-apple-ios$ios_min" -DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF -DUNICORN_ARCH=x86 -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF
	cmake --build "$work/unicorn-build" --parallel "${JOBS:-$(sysctl -n hw.ncpu)}"

	# ipatool resolves the Unicorn API with dlsym(RTLD_DEFAULT), so the static
	# library is force-loaded and its symbols exported.
	CGO_ENABLED=1 GOOS=ios GOARCH=arm64 \
		CGO_LDFLAGS="-Wl,-force_load,$work/unicorn-build/libunicorn.a -Wl,-export_dynamic" \
		gobuild -o "$out/sapd"
	codesign --force --sign - --identifier sapd --entitlements "$here/sapd.entitlements" "$out/sapd"
fi

file "$out/sapd"
shasum -a 256 "$out/sapd"
find "$out/sapd-home" -type f -exec ls -l {} +
