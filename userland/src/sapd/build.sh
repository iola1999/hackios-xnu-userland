#!/bin/sh
# Build sapd (see README.md) on a macOS host.
#
#   build.sh [--no-assets] OUT_DIR           iOS arm64 sapd (plus sapd-home unless --no-assets)
#   build.sh --host [--no-assets] OUT_DIR    macOS sapd (plus sapd-home unless --no-assets)
#   build.sh --source-archive FILE.tar.gz    complete corresponding open-source archive for sapd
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
no_assets=0
source_archive=""
while [ $# -gt 0 ]; do
	case "$1" in
	--host)
		host=1
		shift
		;;
	--no-assets)
		no_assets=1
		shift
		;;
	--source-archive)
		[ $# -ge 2 ] || { echo "usage: $0 --source-archive FILE.tar.gz" >&2; exit 2; }
		source_archive=$2
		shift 2
		;;
	*)
		break
		;;
	esac
done

here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
deps_cache="$here/../../../xnu-deps/build/sapd"

ipatool=github.com/majd/ipatool/v2@v2.7.0
unicorn_url=https://github.com/unicorn-engine/unicorn/archive/refs/tags/2.1.4.tar.gz
unicorn_sha256=ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4
ios_min=${IOS_MIN:-15.0}

ensure_unicorn_tarball() {
	if [ -n "${UNICORN_TARBALL:-}" ]; then
		tarball=$UNICORN_TARBALL
	elif [ -f "$deps_cache/unicorn-2.1.4.tar.gz" ]; then
		tarball="$deps_cache/unicorn-2.1.4.tar.gz"
	else
		mkdir -p "$deps_cache"
		tarball="$deps_cache/unicorn-2.1.4.tar.gz"
		curl -fL --retry 3 -o "$tarball.part" "$unicorn_url"
		mv "$tarball.part" "$tarball"
	fi
	echo "$unicorn_sha256  $tarball" | shasum -a 256 -c - >/dev/null
}

# /tmp keeps CMake/compiler scratch paths outside $HOME even when caller overrides TMPDIR.
work=$(mktemp -d /tmp/sapd-build.XXXXXX)
trap 'rm -rf "$work"' EXIT INT TERM
export TMPDIR="$work"

if [ -n "$source_archive" ]; then
	[ $# -eq 0 ] || { echo "usage: $0 --source-archive FILE.tar.gz" >&2; exit 2; }
	go mod download "$ipatool"
	ensure_unicorn_tarball
	ipatool_dir="$(go env GOMODCACHE)/$ipatool"
	mkdir -p "$(dirname -- "$source_archive")"
	python3 - "$here" "$ipatool_dir" "$tarball" "$source_archive" <<-'PY'
	from pathlib import Path
	import sys
	import tarfile

	here, ipatool_dir, unicorn_tar, out_archive = (Path(a) for a in sys.argv[1:5])

	def clean(info: tarfile.TarInfo) -> tarfile.TarInfo:
	    info.uid = info.gid = 0
	    info.uname = info.gname = ""
	    info.mtime = 0
	    return info

	root = "sapd-sources"
	with tarfile.open(out_archive, "w:gz", format=tarfile.PAX_FORMAT) as tar:
	    for name in ("main.go", "build.sh", "sapd.entitlements", "README.md",
	                 "LICENSE.ipatool.txt", "LICENSE.unicorn.GPL-2.0.txt"):
	        p = here / name
	        if p.is_file():
	            tar.add(p, arcname=f"{root}/sapd/{name}", filter=clean)
	    for p in sorted(ipatool_dir.rglob("*")):
	        rel = p.relative_to(ipatool_dir).as_posix()
	        tar.add(p, arcname=f"{root}/ipatool-v2.7.0/{rel}", recursive=False, filter=clean)
	    tar.add(unicorn_tar, arcname=f"{root}/unicorn-2.1.4.tar.gz", filter=clean)
	PY
	shasum -a 256 "$source_archive"
	exit 0
fi

[ $# -eq 1 ] || { echo "usage: $0 [--host] [--no-assets] OUT_DIR" >&2; exit 2; }
mkdir -p "$1"
out=$(CDPATH='' cd -- "$1" && pwd)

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

if [ "$no_assets" = 0 ] || [ "$host" = 1 ]; then
	(unset GOOS GOARCH && gobuild -o "$work/sapd-host")
fi

if [ "$no_assets" = 0 ]; then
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
fi

if [ "$host" = 1 ]; then
	cp "$work/sapd-host" "$out/sapd"
else
	for tool in cmake ninja; do
		command -v "$tool" >/dev/null || { echo "$tool is required" >&2; exit 1; }
	done

	SDKROOT=$(/usr/bin/xcrun --sdk iphoneos --show-sdk-path)
	CC=$(/usr/bin/xcrun --sdk iphoneos --find clang)
	AR=$(/usr/bin/xcrun --sdk iphoneos --find ar)
	RANLIB=$(/usr/bin/xcrun --sdk iphoneos --find ranlib)
	IPHONEOS_DEPLOYMENT_TARGET=$ios_min
	export SDKROOT CC AR RANLIB IPHONEOS_DEPLOYMENT_TARGET

	ensure_unicorn_tarball
	tar -xzf "$tarball" -C "$work"
	# ipatool's patch: iOS processes outside an app sandbox cannot use MAP_JIT,
	# so the translation buffer is switched between RW and RX with mprotect.
	patch -d "$work/unicorn-2.1.4" -p1 <"$work/ipatool/tools/patches/unicorn-ios.patch"

	# Unicorn's CMakeLists builds a macOS universal library unless ARCHFLAGS
	# names a single architecture; -ffile-prefix-map strips temporary build paths.
	PATH="/usr/bin:/bin:/usr/sbin:/sbin:$PATH" ARCHFLAGS='-arch arm64' cmake -S "$work/unicorn-2.1.4" -B "$work/unicorn-build" -G Ninja \
		-DCMAKE_C_COMPILER="$CC" -DCMAKE_AR="$AR" -DCMAKE_RANLIB="$RANLIB" \
		-DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT="$SDKROOT" \
		-DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET="$ios_min" \
		-DCMAKE_C_FLAGS="-target arm64-apple-ios$ios_min -ffile-prefix-map=$work=." \
		-DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF -DUNICORN_ARCH=x86 -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF
	PATH="/usr/bin:/bin:/usr/sbin:/sbin:$PATH" cmake --build "$work/unicorn-build" --parallel "${JOBS:-$(sysctl -n hw.ncpu)}"

	# ipatool resolves the Unicorn API with dlsym(RTLD_DEFAULT), so the static
	# library is force-loaded and its symbols exported.
	PATH="/usr/bin:/bin:/usr/sbin:/sbin:$PATH" CGO_ENABLED=1 GOOS=ios GOARCH=arm64 \
		CGO_CFLAGS="-ffile-prefix-map=$work=." \
		CGO_LDFLAGS="-Wl,-force_load,$work/unicorn-build/libunicorn.a -Wl,-export_dynamic" \
		gobuild -o "$out/sapd"
	/usr/bin/codesign --force --sign - --identifier sapd --entitlements "$here/sapd.entitlements" "$out/sapd"
fi

python3 - "$out/sapd" <<-'PY'
from pathlib import Path
import sys

sapd = Path(sys.argv[1]).read_bytes()
home = str(Path.home()).encode()
if home in sapd:
    raise SystemExit(f"{sys.argv[1]}: carries host home directory path")
PY

file "$out/sapd"
shasum -a 256 "$out/sapd"
if [ "$no_assets" = 0 ] && [ -d "$out/sapd-home" ]; then
	find "$out/sapd-home" -type f -exec ls -l {} +
fi
