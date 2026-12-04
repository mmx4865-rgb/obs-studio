#!/usr/bin/env bash
# Build ClearMax and run all tests.
#   Linux .so  : native g++ (tests run with AddressSanitizer + UBSan)
#   Windows dll: mingw-w64 cross compiler (tests run under Wine + Xvfb)
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${OUT:-build}
mkdir -p "$OUT"
CXXFLAGS="-std=c++17 -O2 -Wall -Wextra -Wshadow -Werror"
SRC="src/clearmax_plugin.cpp src/clearmax_editor_win.cpp"

echo "== DSP unit tests (native, sanitizers)"
g++ $CXXFLAGS -fsanitize=address,undefined -fno-sanitize-recover=all tests/test_dsp.cpp -o "$OUT/test_dsp"
"$OUT/test_dsp"

echo "== Linux VST2 (.so)"
g++ $CXXFLAGS -fPIC -shared -fvisibility=hidden $SRC -o "$OUT/ClearMax.so"
g++ $CXXFLAGS -fsanitize=address,undefined -fno-sanitize-recover=all -fPIC -shared -fvisibility=hidden $SRC \
	-o "$OUT/ClearMax-asan.so"
g++ $CXXFLAGS -fsanitize=address,undefined tests/test_host.cpp -ldl -o "$OUT/test_host"
"$OUT/test_host" "$OUT/ClearMax-asan.so"

if command -v x86_64-w64-mingw32-g++ >/dev/null; then
	echo "== Windows x64 VST2 (.dll)"
	W=x86_64-w64-mingw32-g++
	$W $CXXFLAGS -shared -static -s $SRC src/clearmax.def -o "$OUT/ClearMax.dll" \
		-luser32 -lgdi32 -Wl,--kill-at
	$W $CXXFLAGS -static tests/test_host.cpp -o "$OUT/test_host.exe" -luser32 -lgdi32
	if command -v wine >/dev/null; then
		echo "== Windows host test under Wine"
		export WINEDEBUG=-all WINEPREFIX="${WINEPREFIX:-$(cd "$OUT" && pwd)/wineprefix}"
		RUN="wine"
		[ -z "${DISPLAY:-}" ] && command -v xvfb-run >/dev/null && RUN="xvfb-run -a wine"
		# Wine can exit 0 even when it crashes: require the pass line
		if ! $RUN "$OUT/test_host.exe" "$OUT/ClearMax.dll" "$OUT/editor.bmp" 2>&1 | tee "$OUT/wine.log" |
			grep -q "host test: ALL PASSED"; then
			cat "$OUT/wine.log"
			echo "!! Windows host test did not pass under Wine (see above)." >&2
			exit 1
		fi
		echo "Windows host test passed"
	fi
fi
echo "== done: $OUT"
