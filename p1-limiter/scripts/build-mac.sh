#!/usr/bin/env bash
# Build P1 LIMITER for macOS (universal: Apple Silicon + Intel) and run the
# tests. Needs the Xcode command line tools:  xcode-select --install
#
#   scripts/build-mac.sh            build + test -> build-mac/
#   scripts/build-mac.sh --install  also copy the plug-ins to
#                                   ~/Library/Audio/Plug-Ins/{VST,VST3}
#   WERROR=-Werror scripts/build-mac.sh   treat warnings as errors (CI)
#
# Results:
#   build-mac/P1Limiter.vst    VST2 (OBS Studio, VST2 hosts)
#   build-mac/P1Limiter.vst3   VST3 (DAWs)
#   build-mac/P1Limiter-macOS.zip
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${OUT:-build-mac}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

ARCHS=${ARCHS:-"-arch arm64 -arch x86_64"}
MIN="-mmacosx-version-min=10.13"
CXXFLAGS="-std=c++17 -O2 -Wall -Wextra -Wshadow ${WERROR:-} $MIN"
VERSION=$(sed -n 's/^#define P1_VERSION_STR "\(.*\)"/\1/p' src/p1_params.h)
FRAMEWORKS="-framework Cocoa -framework CoreGraphics -framework CoreText -framework CoreFoundation"
EDITOR="src/p1_view.cpp src/p1_canvas_cg.cpp src/p1_editor_mac.mm"

echo "== DSP unit tests"
clang++ $CXXFLAGS tests/test_dsp.cpp -o "$OUT/test_dsp"
"$OUT/test_dsp" | tail -1

# bundle <dir.vst|dir.vst3> <bundle id> <objc suffix> <sources...>
bundle() {
	local dir=$1 id=$2 suffix=$3
	shift 3
	rm -rf "$dir"
	mkdir -p "$dir/Contents/MacOS"
	sed -e "s/@P1_BUNDLE_ID@/$id/" -e "s/@P1_VERSION_STR@/$VERSION/" mac/Info.plist.in >"$dir/Contents/Info.plist"
	printf 'BNDL????' >"$dir/Contents/PkgInfo"
	clang++ $CXXFLAGS $ARCHS -fvisibility=hidden -fobjc-arc -DP1_OBJC_SUFFIX="$suffix" -bundle \
		"$@" $EDITOR $FRAMEWORKS -o "$dir/Contents/MacOS/P1Limiter"
	# ad-hoc signature: required on Apple Silicon, no developer account needed
	codesign --force --sign - "$dir"
}

echo "== VST2 (P1Limiter.vst)"
bundle "$OUT/P1Limiter.vst" com.pulse.p1limiter.vst2 VST2 src/p1_plugin.cpp
echo "== VST3 (P1Limiter.vst3)"
bundle "$OUT/P1Limiter.vst3" com.pulse.p1limiter.vst3 VST3 src/p1_vst3.cpp

echo "== host tests (native architecture)"
clang++ $CXXFLAGS tests/test_host.cpp -o "$OUT/test_host"
clang++ $CXXFLAGS -DP1_EXPECT_EDITOR tests/test_vst3.cpp -o "$OUT/test_vst3"
"$OUT/test_host" "$OUT/P1Limiter.vst/Contents/MacOS/P1Limiter" | tail -1
"$OUT/test_vst3" "$OUT/P1Limiter.vst3/Contents/MacOS/P1Limiter" | tail -1
if arch -x86_64 /usr/bin/true 2>/dev/null && [ "$(uname -m)" = arm64 ]; then
	echo "== host tests (Intel slice under Rosetta)"
	clang++ $CXXFLAGS -arch x86_64 tests/test_vst3.cpp -DP1_EXPECT_EDITOR -o "$OUT/test_vst3_x86"
	arch -x86_64 "$OUT/test_vst3_x86" "$OUT/P1Limiter.vst3/Contents/MacOS/P1Limiter" | tail -1
fi

lipo -info "$OUT/P1Limiter.vst3/Contents/MacOS/P1Limiter"
(cd "$OUT" && rm -f P1Limiter-macOS.zip && zip -qr P1Limiter-macOS.zip P1Limiter.vst P1Limiter.vst3)

if [ "${1:-}" = "--install" ]; then
	echo "== install"
	mkdir -p ~/Library/Audio/Plug-Ins/VST ~/Library/Audio/Plug-Ins/VST3
	rm -rf ~/Library/Audio/Plug-Ins/VST/P1Limiter.vst ~/Library/Audio/Plug-Ins/VST3/P1Limiter.vst3
	cp -R "$OUT/P1Limiter.vst" ~/Library/Audio/Plug-Ins/VST/
	cp -R "$OUT/P1Limiter.vst3" ~/Library/Audio/Plug-Ins/VST3/
	echo "installed to ~/Library/Audio/Plug-Ins/VST and VST3"
fi
echo "== done: $OUT"
