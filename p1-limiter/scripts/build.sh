#!/usr/bin/env bash
# Build P1 LIMITER (VST2 + VST3) and run the tests.
#   Linux  : P1Limiter.so (VST2) and P1Limiter.vst3/ bundle (VST3), both
#            with the X11 + Cairo editor; tests with ASan + UBSan; editor
#            preview PNG rendered by the real view code
#   Windows: P1Limiter.dll (VST2) and P1Limiter.vst3/ bundle (VST3) with the
#            mingw-w64 cross compiler (GDI+ editor); the host tests run
#            under Wine when Wine works
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${OUT:-build}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
CXXFLAGS="-std=c++17 -O2 -Wall -Wextra -Wshadow -Werror"
CORE="src/p1_plugin.cpp src/p1_view.cpp"
CORE3="src/p1_vst3.cpp src/p1_view.cpp"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all"

echo "== DSP unit tests"
g++ $CXXFLAGS $SAN tests/test_dsp.cpp -o "$OUT/test_dsp"
"$OUT/test_dsp"

X11=""
if pkg-config --exists cairo x11 2>/dev/null; then
	X11="-DP1_WITH_X11 src/p1_editor_x11.cpp src/p1_canvas_cairo.cpp $(pkg-config --cflags --libs cairo x11) -lpthread"
	echo "== editor preview (real view code, Cairo)"
	g++ $CXXFLAGS $(pkg-config --cflags cairo) tools/render_preview.cpp src/p1_view.cpp src/p1_canvas_cairo.cpp \
		$(pkg-config --libs cairo) -o "$OUT/render_preview"
	"$OUT/render_preview" "$OUT/editor-preview.png" 2.0
else
	echo "!! cairo/x11 dev files not found: Linux build has no editor"
fi

echo "== Linux VST2 (.so)"
g++ $CXXFLAGS -fPIC -shared -fvisibility=hidden $CORE $X11 -o "$OUT/P1Limiter.so"
g++ $CXXFLAGS $SAN -fPIC -shared -fvisibility=hidden $CORE $X11 -o "$OUT/P1Limiter-asan.so"
g++ $CXXFLAGS $SAN tests/test_host.cpp -ldl -o "$OUT/test_host"
"$OUT/test_host" "$OUT/P1Limiter-asan.so"

echo "== Linux VST3 (P1Limiter.vst3 bundle)"
EXPECT_EDITOR=""
[ -n "$X11" ] && EXPECT_EDITOR="-DP1_EXPECT_EDITOR"
L3="$OUT/vst3-linux/P1Limiter.vst3/Contents/x86_64-linux"
rm -rf "$OUT/vst3-linux" && mkdir -p "$L3"
g++ $CXXFLAGS -fPIC -shared -fvisibility=hidden $CORE3 $X11 -o "$L3/P1Limiter.so"
g++ $CXXFLAGS $SAN -fPIC -shared -fvisibility=hidden $CORE3 $X11 -o "$OUT/P1Limiter-vst3-asan.so"
g++ $CXXFLAGS $SAN $EXPECT_EDITOR tests/test_vst3.cpp -ldl -o "$OUT/test_vst3"
"$OUT/test_vst3" "$OUT/P1Limiter-vst3-asan.so"
"$OUT/test_vst3" "$L3/P1Limiter.so" >/dev/null

if command -v x86_64-w64-mingw32-g++ >/dev/null; then
	echo "== Windows x64 VST2 (.dll)"
	W=x86_64-w64-mingw32-g++
	$W $CXXFLAGS -shared -static -s $CORE src/p1_editor_win.cpp src/p1limiter.def -o "$OUT/P1Limiter.dll" \
		-lgdiplus -luser32 -lgdi32 -Wl,--kill-at
	$W $CXXFLAGS -static tests/test_host.cpp -o "$OUT/test_host.exe" -luser32 -lgdi32
	echo "== Windows x64 VST3 (P1Limiter.vst3 bundle)"
	W3="$OUT/vst3-win/P1Limiter.vst3/Contents/x86_64-win"
	rm -rf "$OUT/vst3-win" && mkdir -p "$W3"
	$W $CXXFLAGS -shared -static -s $CORE3 src/p1_editor_win.cpp -o "$W3/P1Limiter.vst3" \
		-lgdiplus -luser32 -lgdi32
	$W $CXXFLAGS -static tests/test_vst3.cpp -o "$OUT/test_vst3.exe"
	if command -v wine >/dev/null && [ "${SKIP_WINE:-0}" != 1 ]; then
		echo "== Windows host test under Wine"
		export WINEDEBUG=-all WINEPREFIX="${WINEPREFIX:-$OUT/wineprefix}"
		RUN="wine"
		[ -z "${DISPLAY:-}" ] && command -v xvfb-run >/dev/null && RUN="xvfb-run -a wine"
		# Wine can exit 0 even when it crashes: require the pass line
		if ! $RUN "$OUT/test_host.exe" "$OUT/P1Limiter.dll" "$OUT/editor-win.bmp" 2>&1 | tee "$OUT/wine.log" |
			grep -q "host test: ALL PASSED"; then
			cat "$OUT/wine.log"
			echo "!! Windows host test did not pass under Wine (see above)." >&2
			exit 1
		fi
		echo "Windows host test passed"
		if ! $RUN "$OUT/test_vst3.exe" "$W3/P1Limiter.vst3" 2>&1 | tee "$OUT/wine3.log" |
			grep -q "vst3 test: ALL PASSED"; then
			cat "$OUT/wine3.log"
			echo "!! Windows VST3 test did not pass under Wine (see above)." >&2
			exit 1
		fi
		echo "Windows VST3 test passed"
	fi
fi
echo "== done: $OUT"
