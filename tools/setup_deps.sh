#!/bin/sh
# Builds and installs the loader's dependencies into $VITASDK, at the versions
# listed in the README. Needs the softfp VitaSDK snapshot, git, curl, cmake
# and patch.
#
#   export VITASDK=/path/to/vitasdk
#   export PATH=$VITASDK/bin:$PATH
#   tools/setup_deps.sh [work folder]

set -e

if [ -z "$VITASDK" ] || [ ! -x "$VITASDK/bin/arm-vita-eabi-gcc" ]; then
	echo "Set VITASDK to the softfp VitaSDK first." >&2
	exit 1
fi

REPO=$(cd "$(dirname "$0")/.." && pwd)
WORK=${1:-$REPO/build-deps}
PREFIX=$VITASDK/arm-vita-eabi
TOOLCHAIN=$VITASDK/share/vita.toolchain.cmake
JOBS=$(nproc 2>/dev/null || echo 4)
LOG=$WORK/build.log

CFLAGS_OLD="-std=gnu11 -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types"
CXXFLAGS_OLD="-std=gnu++11 -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types"
VITAGL_FLAGS="NO_SPLASHSCREEN=1 SOFTFP_ABI=1 HAVE_SHARK_LOG=1 LOG_ERRORS=1 HAVE_SHADER_CACHE=1"

mkdir -p "$WORK"
: > "$LOG"

step() {
	echo "== $1"
	echo "== $1" >> "$LOG"
}

run() {
	if ! "$@" >> "$LOG" 2>&1; then
		echo "Failed: $*" >&2
		echo "See $LOG" >&2
		exit 1
	fi
}

fetch() {
	url=$1 file=$2 sum=$3
	[ -f "$WORK/$file" ] || run curl -fL -o "$WORK/$file" "$url"
	echo "$sum  $WORK/$file" | sha256sum -c - > /dev/null || {
		echo "Checksum mismatch: $file" >&2
		exit 1
	}
}

checkout() {
	url=$1 dir=$2 rev=$3
	[ -d "$WORK/$dir" ] || run git clone -q "$url" "$WORK/$dir"
	cd "$WORK/$dir"
	run git checkout -q -f "$rev"
	run git clean -qfdx
}

# Patches for zlib, kubridge and SDL2 come from the VitaSDK package recipes.
step "vitasdk/packages"
checkout https://github.com/vitasdk/packages packages ac2c3e5
PKG=$WORK/packages

step "taiHEN 0.11"
fetch https://github.com/yifanlu/taiHEN/releases/download/v0.11/taihen.tar.gz taihen.tar.gz \
	6a7d4592b983292e8b8c53c624fa800e33ff69fe06c9d267cafc33d0ded4d2a9
rm -rf "$WORK/taihen" && mkdir -p "$WORK/taihen"
tar xzf "$WORK/taihen.tar.gz" -C "$WORK/taihen"
cp -r "$WORK/taihen/include" "$WORK/taihen/lib" "$PREFIX/"

step "zlib 1.4"
fetch https://github.com/madler/zlib/releases/download/v1.4/zlib-1.4.tar.xz zlib-1.4.tar.xz \
	4f11c512053d7bab8d9e9b89bde3575add3e4c50a383b42ef6cb837035fc5a7c
rm -rf "$WORK/zlib-1.4"
tar xJf "$WORK/zlib-1.4.tar.xz" -C "$WORK"
cd "$WORK/zlib-1.4"
run patch -p1 -i "$PKG/zlib/zlib-no-pic.diff"
run env CHOST=arm-vita-eabi ./configure --prefix="$PREFIX" --static
run make -j"$JOBS" libz.a
run make install

step "kubridge 417ddde"
checkout https://github.com/bythos14/kubridge kubridge 417ddde
if grep -Eq 'ksceKernelSysrootGetCurrentAddressSpaceCB[[:space:]]*[(]' "$PREFIX/include/psp2kern/kernel/sysroot.h"; then
	run patch -p1 -i "$PKG/kubridge/vita-headers-889.diff"
fi
if grep -Eq '(^|[^[:alnum:]_])vbase[[:space:]]*;' "$PREFIX/include/psp2kern/kernel/sysmem.h"; then
	run patch -p1 -i "$PKG/kubridge/vita-headers-890.diff"
fi
mkdir -p build && cd build
run cmake .. -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_POLICY_VERSION_MINIMUM=3.5
run make -j"$JOBS"
run make install

step "math-neon 0faab81"
checkout https://github.com/Rinnegatamante/math-neon math-neon 0faab81
run make -j"$JOBS"
run make install

step "SceShaccCgExt v1.0.1"
checkout https://github.com/bythos14/SceShaccCgExt SceShaccCgExt v1.0.1
mkdir -p build && cd build
run cmake .. -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
	-DCMAKE_C_FLAGS="$CFLAGS_OLD" -DCMAKE_CXX_FLAGS="$CXXFLAGS_OLD"
run make -j"$JOBS"
run make install

step "vitaShaRK v.1.7"
checkout https://github.com/Rinnegatamante/vitaShaRK vitaShaRK v.1.7
run make -j"$JOBS"
run make install

step "vitaGL 464876a"
checkout https://github.com/Rinnegatamante/vitaGL vitaGL 464876a
run git apply "$REPO/vitagl/vitagl-je.patch"
run make -j"$JOBS" $VITAGL_FLAGS
run make install $VITAGL_FLAGS

step "SDL2 2.32.8"
fetch https://github.com/libsdl-org/SDL/releases/download/release-2.32.8/SDL2-2.32.8.tar.gz SDL2-2.32.8.tar.gz \
	0ca83e9c9b31e18288c7ec811108e58bac1f1bb5ec6577ad386830eac51c787e
rm -rf "$WORK/SDL2-2.32.8"
tar xzf "$WORK/SDL2-2.32.8.tar.gz" -C "$WORK"
cd "$WORK/SDL2-2.32.8"
run patch -p1 -i "$PKG/sdl2_vitagl/vitagl-backend.patch"
mkdir -p build && cd build
run cmake .. -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_BUILD_TYPE=Release \
	-DSDL_TEST=OFF -DVIDEO_VITA_VGL=ON -DCMAKE_C_FLAGS="$CFLAGS_OLD" -DCMAKE_CXX_FLAGS="$CXXFLAGS_OLD"
run make -j"$JOBS"
run make install

echo "Done. Build the loader with: cmake -S . -B build && cmake --build build"
