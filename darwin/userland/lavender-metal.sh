#!/bin/bash
# Build LavenderMetal.bundle's arm64e Mach-O binary ($OBJ/LavenderMetal) for Adreno 512 on iOS 27.
#
# Uses components/metal/plugin/tools/mesa (Mesa 25.0.7 + HakiOS AIR front end) cross-compiled for
# arm64e iOS, linked with components/lavender-metal/ (A5xx PM4 + ir3 compiler targeting gpu_id=512),
# then stripped, pacstrip'd, and ad-hoc signed with ldid so iOS 27 backboardd/SpringBoard can load it.
set -euo pipefail
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"

LM=$IOS_REPO/components/lavender-metal
MESA_PATCHES=$IOS_REPO/components/metal/plugin/tools/mesa
IOS_ARCH=${IOS_ARCH:-arm64e}
VERSION=25.0.7
SHA256=592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6

MESA_WORK=${MESA_WORK:-$XNUDEPS/build/mesa-lavender}
mkdir -p "$MESA_WORK" "$OBJ/lavmetal-obj"

if [ "$(uname -s)" = Darwin ]; then
	for bp in /opt/homebrew/opt/bison/bin /usr/local/opt/bison/bin; do
		[ -d "$bp" ] && export PATH="$bp:$PATH"
	done
	BISON_VER=$(bison --version 2>/dev/null | head -n 1 | grep -oE '[0-9]+\.[0-9]+' | head -n 1 || echo "0.0")
	if [ "${BISON_VER%%.*}" -lt 3 ] 2>/dev/null; then
		if [ ! -x "$MESA_WORK/tools/bin/bison" ]; then
			mkdir -p "$MESA_WORK"
			(cd "$MESA_WORK" && [ -f bison-3.8.2.tar.xz ] || curl -sL --fail -o bison-3.8.2.tar.xz https://ftp.gnu.org/gnu/bison/bison-3.8.2.tar.xz)
			(cd "$MESA_WORK" && rm -rf bison-3.8.2 && tar xJf bison-3.8.2.tar.xz && cd bison-3.8.2 && ./configure --prefix="$MESA_WORK/tools" >/dev/null && make -j"$(sysctl -n hw.ncpu)" >/dev/null && make install >/dev/null)
		fi
		export PATH="$MESA_WORK/tools/bin:$PATH"
	fi
	MESA_CC=$(xcrun -sdk iphoneos -find clang)
	MESA_CXX=$(xcrun -sdk iphoneos -find clang++)
	MESA_AR=/usr/bin/ar
	MESA_RANLIB=/usr/bin/ranlib
	MESA_STRIP=/usr/bin/strip
	hash256() { shasum -a 256 "$@"; }
	check_hash256() { shasum -a 256 -c -s; }
	NCPU=$(sysctl -n hw.ncpu)
else
	MESA_CC=$XNUDEPS/host/bin/xnu-clang
	MESA_CXX=$XNUDEPS/host/bin/xnu-clang++
	MESA_AR=llvm-ar
	MESA_RANLIB=llvm-ranlib
	MESA_STRIP=llvm-strip
	hash256() { sha256sum "$@"; }
	check_hash256() { sha256sum -c --quiet; }
	NCPU=$(nproc)
fi

cd "$MESA_WORK"
if [ ! -x venv/bin/python3 ]; then
	python3 -m venv venv
	venv/bin/pip -q install meson ninja mako pyyaml packaging setuptools
fi
export PATH="$MESA_WORK/venv/bin:$PATH"

PATCHES=(air-frontend.patch air-ir3.patch freedreno-darwin.patch darwin-sdk.patch
	ir3-round-default.patch ir3-shift-split.patch ir3-ssbo-subdword.patch)
STAMP=$(cd "$MESA_PATCHES" && cat "${PATCHES[@]}" air/* | hash256 | cut -d' ' -f1)
ARCHIVES=(
	src/compiler/air/libair.a
	src/freedreno/ir3/libfreedreno_ir3.a
	src/freedreno/isa/libir3encode.a
	src/freedreno/isa/libir3decode.a
	src/compiler/isaspec/libisaspec.a
	src/compiler/nir/libnir.a
	src/compiler/libcompiler.a
	src/freedreno/fdl/libfreedreno_layout.a
	src/freedreno/common/libfreedreno_common.a
	src/util/libmesa_util.a
	src/util/libmesa_util_sse41.a
	src/util/blake3/libblake3.a
	src/c11/impl/libmesa_util_c11.a
)

BUILD="build-$IOS_ARCH"
HAVE_CACHED_ARCHIVES=1
if [ ! -f "$BUILD/build.ninja" ] || [ "$(cat "mesa-$VERSION/.hakios-patches" 2>/dev/null)" != "$STAMP" ]; then
	HAVE_CACHED_ARCHIVES=0
else
	for a in "${ARCHIVES[@]}"; do
		[ -s "$BUILD/$a" ] || { HAVE_CACHED_ARCHIVES=0; break; }
	done
fi

if [ "$HAVE_CACHED_ARCHIVES" = 1 ]; then
	echo "  lavender-metal: reusing cached Mesa $VERSION ($IOS_ARCH) archives (${#ARCHIVES[@]} archives)"
else
	if [ ! -f "mesa-$VERSION/meson.build" ] || [ "$(cat "mesa-$VERSION/.hakios-patches" 2>/dev/null)" != "$STAMP" ]; then
		[ -f "mesa-$VERSION.tar.xz" ] || curl -sL --fail -o "mesa-$VERSION.tar.xz" "https://archive.mesa3d.org/mesa-$VERSION.tar.xz"
		echo "$SHA256  mesa-$VERSION.tar.xz" | check_hash256
		rm -rf "mesa-$VERSION" "$BUILD"
		tar xJf "mesa-$VERSION.tar.xz"
		for p in "${PATCHES[@]}"; do
			patch -s --no-backup-if-mismatch -d "mesa-$VERSION" -p1 < "$MESA_PATCHES/$p"
		done
		echo "$STAMP" > "mesa-$VERSION/.hakios-patches"
	fi

	# Always refresh our AIR front end and hakios-drm shim when building Mesa
	rm -rf "mesa-$VERSION/src/compiler/air" "mesa-$VERSION/src/hakios-drm"
	cp -r "$MESA_PATCHES/air" "mesa-$VERSION/src/compiler/air"
	cp -r "$MESA_PATCHES/hakios-drm" "mesa-$VERSION/src/hakios-drm"

	cat > "cross-$IOS_ARCH.ini" <<INI
[binaries]
c = ['$MESA_CC', '-arch', '$IOS_ARCH', '-isysroot', '$SDK', '-mios-version-min=16.0', '-D_DARWIN_C_SOURCE']
cpp = ['$MESA_CXX', '-arch', '$IOS_ARCH', '-isysroot', '$SDK', '-mios-version-min=16.0', '-D_DARWIN_C_SOURCE', '-fuse-cxa-atexit']
objc = ['$MESA_CC', '-arch', '$IOS_ARCH', '-isysroot', '$SDK', '-mios-version-min=16.0', '-D_DARWIN_C_SOURCE']
ar = '$MESA_AR'
ranlib = '$MESA_RANLIB'
strip = '$MESA_STRIP'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = '$IOS_ARCH'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI

	if [ ! -f "$BUILD/build.ninja" ]; then
		if ! meson setup "$BUILD" "mesa-$VERSION" --cross-file "cross-$IOS_ARCH.ini" --wrap-mode=nofallback \
			--prefix=/hakios --libdir=lib --buildtype=release -Db_ndebug=true \
			-Dplatforms= -Dgallium-drivers=softpipe,freedreno -Dfreedreno-kmds=msm -Dvulkan-drivers= -Dglx=disabled \
			-Degl=disabled -Dgbm=disabled -Dosmesa=true -Dllvm=disabled -Dshared-glapi=enabled -Dgles1=disabled \
			-Dgles2=enabled -Dopengl=true -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled \
			-Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dgallium-vdpau=disabled \
			-Dgallium-va=disabled -Dgallium-xa=disabled -Dlmsensors=disabled -Dbuild-tests=false > "meson-setup-$IOS_ARCH.log" 2>&1; then
			echo "lavender-metal.sh: meson setup failed:" >&2
			tail -n 60 "meson-setup-$IOS_ARCH.log" >&2
			exit 1
		fi
	fi

	if ! ninja -C "$BUILD" -j"$NCPU" "${ARCHIVES[@]}" > "ninja-$IOS_ARCH.log" 2>&1; then
		echo "lavender-metal.sh: ninja build failed:" >&2
		tail -n 60 "ninja-$IOS_ARCH.log" >&2
		exit 1
	fi
	for a in "${ARCHIVES[@]}"; do
		[ -s "$BUILD/$a" ] || { echo "lavender-metal.sh: missing $BUILD/$a" >&2; exit 1; }
	done
	echo "  lavender-metal: Mesa $VERSION ($IOS_ARCH) built (${#ARCHIVES[@]} archives)"
fi

# Extract Mesa's exact -D macro flags from build.ninja so C++ headers match libnir/libfreedreno_ir3 ABI
S="$MESA_WORK/mesa-$VERSION"
D="$MESA_WORK/$BUILD"
MESA_DEFS=$(grep -m1 -A4 '^build src/freedreno/ir3/libfreedreno_ir3.a.p/ir3.c.o:' "$D/build.ninja" \
	| grep -m1 ' ARGS = ' | tr ' ' '\n' | grep '^-D' | tr '\n' ' ')
MESA_INC="-isystem $S/src -isystem $S/include -isystem $S/src/freedreno -isystem $S/src/freedreno/common \
	-isystem $S/src/compiler -isystem $S/src/compiler/nir -isystem $S/src/compiler/air \
	-isystem $S/src/gallium/include \
	-isystem $D/src -isystem $D/src/compiler -isystem $D/src/compiler/nir \
	-isystem $D/src/freedreno -isystem $D/src/freedreno/common -isystem $D/src/freedreno/isa"

O="$OBJ/lavmetal-obj"
CC_FLAGS="-arch $IOS_ARCH -isysroot $SDK -mios-version-min=16.0 -O2"
CXX_FLAGS="$CC_FLAGS -std=c++17 -w $MESA_DEFS $MESA_INC"

# Compile LavenderMetal's embedded hakios-metal compiler targeting Adreno 512 (gpu_id=512)
for f in compiler metallib render texture compute pm4 command gpu link; do
	extra=""
	[ "$f" = compiler ] && extra="-DHAKIOS_METAL_MESA -DLAVENDER_GPU_ID=512"
	# shellcheck disable=SC2086
	"$MESA_CXX" $CXX_FLAGS $extra -I"$LM/hk/include" -c "$LM/hk/src/$f.cpp" -o "$O/hk_$f.o"
done

# Compile A5xx PM4 emitters, compiler bridge, and ObjC Metal plugin
# shellcheck disable=SC2086
"$MESA_CC" $CC_FLAGS -std=gnu11 -Wall -I"$LM" -c "$LM/lava5.c" -o "$O/lava5.o"
# shellcheck disable=SC2086
"$MESA_CC" $CC_FLAGS -std=gnu11 -Wall -I"$LM" -c "$LM/lava5r.c" -o "$O/lava5r.o"
# shellcheck disable=SC2086
"$MESA_CXX" $CXX_FLAGS -I"$LM" -I"$LM/hk/include" -c "$LM/lavcc.cpp" -o "$O/lavcc.o"
# shellcheck disable=SC2086
"$MESA_CC" $CC_FLAGS -fno-objc-arc -Wall -I"$LM" -c "$LM/LavenderMetal.m" -o "$O/LavenderMetal.o"

MESA_LIBS=()
for a in "${ARCHIVES[@]}"; do
	MESA_LIBS+=("$D/$a")
done

LINK_EXTRA=()
[ -x "${DARWIN_LD:-}" ] && LINK_EXTRA+=("--ld-path=$DARWIN_LD")

# shellcheck disable=SC2086
"$MESA_CXX" $CC_FLAGS "${LINK_EXTRA[@]}" -bundle -o "$OBJ/LavenderMetal" \
	"$O/LavenderMetal.o" "$O/lava5.o" "$O/lava5r.o" "$O/lavcc.o" "$O"/hk_*.o \
	"${MESA_LIBS[@]}" -framework Foundation -framework IOKit -framework IOSurface -lc++ -lz -lm

"$MESA_STRIP" -S -x "$OBJ/LavenderMetal" 2>/dev/null || "$MESA_STRIP" -x "$OBJ/LavenderMetal" 2>/dev/null || true
pac_strip "$OBJ/LavenderMetal"
"$LDID" -Cadhoc -S "$OBJ/LavenderMetal"

if [ "$(uname -s)" = Darwin ]; then
	SIZE=$(stat -f %z "$OBJ/LavenderMetal")
else
	SIZE=$(stat -c %s "$OBJ/LavenderMetal")
fi
echo "  LavenderMetal: $(file -b "$OBJ/LavenderMetal" | cut -c1-60), $SIZE bytes"
if [ "$SIZE" -ge 8260000 ]; then
	echo "lavender-metal.sh: LavenderMetal binary ($SIZE bytes) exceeds 8.26 MB loader limit" >&2
	exit 1
fi
