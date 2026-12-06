# P1 LIMITER: 무료 제로 레이턴시 브릭월 리미터 / 맥시마이저

W1 Limiter처럼 **THRESHOLD + CEILING**으로 쓰는 무료 리미터 플러그인입니다.
원본 P1 LIMITER(JUCE, VST3 전용)를 다시 만든 버전입니다. 측정해서 찾은 원본의 버그를 고쳤습니다.

- 형식: **VST2**(OBS용)와 **VST3**(DAW용), 64비트
- 지원 OS: Windows, **macOS**(Apple Silicon + Intel 유니버설, 10.13 이상), Linux
- 레이턴시 **0 샘플**: 소리가 늦게 나오지 않습니다.
- 출력은 CEILING을 **한 샘플도 넘지 않습니다**. 마지막 단계에 안전 클립이 있습니다.
- 전용 GUI: Windows(GDI+), macOS(Cocoa + CoreGraphics, 레티나 지원), Linux(X11 + Cairo)
- 추가 런타임 설치가 필요 없습니다. Windows 기본 DLL만 씁니다.
- 라이선스: GPL-2.0-or-later. VST2 쪽은 GPL "VeSTige" 헤더, VST3 쪽은 Steinberg의
  BSD 계열 라이선스 VST3 C API 헤더(`src/vst3/`)를 씁니다. 별도 SDK는 필요 없습니다.

![editor](docs/editor.png)

## 어떤 파일을 쓰나요?

| 프로그램 | 파일 | 넣는 위치 |
|---|---|---|
| OBS Studio (Windows) | `P1Limiter.dll` (VST2) | `C:\Program Files\VSTPlugins\` 또는 `C:\Program Files\Common Files\VST2\` |
| DAW (Windows): REAPER, Cubase, Studio One, FL Studio, Ableton Live 등 | `P1Limiter.vst3` 폴더 (VST3) | `C:\Program Files\Common Files\VST3\` |
| OBS Studio (Linux) | `P1Limiter.so` (VST2) | `~/.vst/` |
| DAW (Linux): REAPER, Bitwig 등 | `P1Limiter.vst3` 폴더 (VST3) | `~/.vst3/` |
| OBS Studio (macOS) | `P1Limiter.vst` (VST2) | `~/Library/Audio/Plug-Ins/VST/` |
| DAW (macOS): REAPER, Ableton Live, Cubase, Studio One, Bitwig, FL Studio 등 | `P1Limiter.vst3` (VST3) | `~/Library/Audio/Plug-Ins/VST3/` |

> **Logic Pro / GarageBand**는 Audio Unit(AU)만 불러옵니다. AU 버전은 아직 없습니다.

OBS는 VST2만 불러옵니다. DAW에서는 VST3를 쓰면 되고, VST2도 됩니다.
두 형식의 소리는 **비트 단위까지 똑같습니다**(REAPER 렌더로 확인).

### OBS에서 사용
1. OBS를 재시작합니다.
2. 오디오 소스를 우클릭하고 **필터** → **+** → **VST 2.x 플러그인**을 고릅니다.
3. 목록에서 **P1 LIMITER**를 고르고 **플러그인 인터페이스 열기**를 누릅니다.

### macOS에서 처음 설치할 때
인터넷에서 받은 플러그인은 macOS가 격리(quarantine)해서 DAW가 불러오지 못할 수 있습니다.
플러그인을 위 폴더에 복사한 뒤 터미널에서 한 번 실행하세요.
```bash
xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/VST/P1Limiter.vst ~/Library/Audio/Plug-Ins/VST3/P1Limiter.vst3
```
직접 빌드한 경우(`scripts/build-mac.sh --install`)에는 필요 없습니다.
플러그인은 개발자 계정 없이 쓰는 ad-hoc 서명만 되어 있습니다.

### DAW에서 사용
트랙이나 마스터의 FX 목록에서 **VST3: P1 LIMITER (PULSE)**를 추가합니다.
카테고리는 Fx / Dynamics입니다. 모노와 스테레오 트랙을 모두 지원합니다.

## 조작법

| 조작 | 동작 |
|---|---|
| 노브 위/아래 드래그 | 값 변경 (Shift = 미세 조정) |
| 마우스 휠 | 한 단계씩 변경 (Shift = 미세 조정) |
| 더블클릭 / Ctrl+클릭 | 기본값으로 |
| AUTO RELEASE 버튼 | 자동 릴리스 켜기/끄기 |

GR 노브와 위쪽 막대는 지금 줄이고 있는 양(게인 리덕션)을 보여줍니다.

## 파라미터

| 이름 | 범위 | 기본값 | 설명 |
|---|---|---|---|
| THRESHOLD | -24 … 0 dB | -6 dB | 낮출수록 소리가 커집니다. 메이크업 게인 = -THRESHOLD (W1 방식) |
| CEILING | -12 … 0 dB | -1 dB | 출력 최대 레벨. 절대 넘지 않습니다. |
| RELEASE | 10 … 1000 ms | 50 ms | 줄인 게인이 돌아오는 속도 |
| AUTO RELEASE | Off / On | On | 깊게 눌릴수록 릴리스를 최대 3.5배까지 늘려서 펌핑을 줄입니다. |

THRESHOLD와 CEILING은 20 ms 동안 부드럽게 바뀌어서 지퍼 노이즈가 나지 않습니다.

## 동작 방식

```
입력 → ×메이크업(-THRESHOLD) → 링크된 피크 검출(L/R 중 큰 쪽)
     → 소프트 니(CEILING ±1 dB) → 즉시 어택 / 20 ms 홀드 / 릴리스(dB 영역)
     → 같은 샘플에 게인 적용 → ±CEILING 안전 클립 → 출력
```

- **제로 레이턴시**: 룩어헤드 없이 같은 샘플에서 바로 줄입니다. 그래서 출력이 입력보다
  늦게 나오지 않습니다. 방송, 모니터링, 라이브에 적합합니다.
- **홀드 20 ms**: 저음 한 주기 안에서 게인이 흔들리지 않게 해서 찌그러짐을 막습니다.
  30 Hz~1 kHz 모두 THD+N이 -149 dB입니다.

## 원본 P1 LIMITER에서 고친 점

| 원본 문제 (측정값) | 수정 |
|---|---|
| 니(knee) 곡선이 단조롭지 않음: 입력을 키우면 출력이 줄어드는 구간 | 단조 소프트 니 곡선 |
| 저음 왜곡이 큼 (30 Hz THD -47 dB) | 홀드 + dB 영역 릴리스 → -150 dB |
| RELEASE가 설정값보다 1.7배 느림 (이중 스무딩) | 설정값 그대로 (50 ms → 49.8 ms) |
| AUTO RELEASE를 블록마다 한 번만 계산 | 샘플마다 계산 |
| VST3 전용 (OBS 사용 불가) | VST2 + VST3 |

## 빌드

### 스크립트 (Linux, Windows 크로스 빌드 포함)
```bash
p1-limiter/scripts/build.sh
```
Linux에서 실행합니다.
`build/` 아래에 결과가 생깁니다.

| 파일 | 내용 |
|---|---|
| `P1Limiter.so` | Linux VST2 |
| `vst3-linux/P1Limiter.vst3/` | Linux VST3 |
| `P1Limiter.dll` | Windows VST2 |
| `vst3-win/P1Limiter.vst3/` | Windows VST3 |

스크립트는 DSP 테스트, VST2·VST3 호스트 테스트(ASan + UBSan)도 함께 실행합니다.
필요한 패키지는 `g++`, `libcairo2-dev`, `libx11-dev`, 그리고 Windows용 `g++-mingw-w64-x86-64`입니다.

### macOS (Xcode 명령줄 도구 필요: `xcode-select --install`)
```bash
p1-limiter/scripts/build-mac.sh --install
```
유니버설(arm64 + x86_64) `P1Limiter.vst`(VST2)와 `P1Limiter.vst3`를 `build-mac/`에 만듭니다.
테스트를 돌리고, ad-hoc 서명을 한 뒤 `~/Library/Audio/Plug-Ins/VST`, `VST3`에 설치합니다.
`build-mac/P1Limiter-macOS.zip`도 만듭니다.

### CMake (Windows MSVC / macOS / Linux)
```bash
cmake -S p1-limiter -B build
```
```bash
cmake --build build --config Release
```
```bash
ctest --test-dir build -C Release --output-on-failure
```

## 테스트한 것

- DSP: 360가지 브릭월 조합(CEILING 초과 0), 레이턴시 0, THD+N, 릴리스 시간, 자동 릴리스,
  파라미터 스무딩, NaN/Inf 입력 처리
- VST2 / VST3 호스트 테스트: 로드, 파라미터, 상태 저장/복원, 오디오 처리, 에디터 크기
- REAPER 7.86 (Linux): VST2와 VST3 모두 로드됩니다. 렌더 결과는 피크 -1.0001 dB(CEILING -1),
  레이턴시 0 샘플이고, VST2·VST3·단독 DSP의 출력이 비트 단위로 같습니다.
  GUI 노브와 버튼 조작이 REAPER에 자동화/언두로 기록되는 것까지 확인했습니다.
- Windows DLL / VST3: 크로스 컴파일과 내보내기 함수(export)까지만 확인했습니다.
  **Windows에서 실제로 실행한 테스트는 아직 없습니다.** Windows용 실행 테스트는
  GitHub Actions(MSVC) 작업에 준비되어 있습니다.
- macOS: Apple SDK가 없는 Linux에서 작업해서 **아직 Mac에서 빌드하거나 실행하지 못했습니다.**
  Mac 전용 코드(에디터, 그리기, 번들 진입점)는 clang 문법·타입 검사만 통과했습니다.
  Mac에서 `scripts/build-mac.sh`를 실행하면 같은 DSP·VST2·VST3 테스트가 돌아가고,
  GitHub Actions에도 macOS 빌드·테스트 작업이 있습니다.

## 폴더 구조

```
src/p1_dsp.h            리미터 DSP (헤더 전용)
src/p1_params.h         파라미터 범위/표시
src/p1_view.*           GUI 그리기·마우스 처리 (플랫폼 공통)
src/p1_canvas_cairo.*   그리기 백엔드 (Cairo)
src/p1_editor_win.cpp   Windows 에디터 창 (GDI+)
src/p1_editor_x11.cpp   Linux 에디터 창 (X11)
src/p1_editor_mac.mm    macOS 에디터 뷰 (NSView)
src/p1_canvas_cg.*      macOS 그리기 백엔드 (CoreGraphics / CoreText)
mac/Info.plist.in       macOS 번들 정보
src/p1_plugin.*         VST2 진입점
src/p1_vst3.cpp         VST3 진입점 (팩토리, 프로세서, 컨트롤러, 뷰)
src/vst3/               Steinberg VST3 C API 헤더 + 라이선스
tests/                  DSP / VST2 / VST3 테스트
tools/render_preview    실제 GUI 코드로 PNG 미리보기 생성
```
