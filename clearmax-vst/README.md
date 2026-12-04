# ClearMax — 무료 브릭월 리미터 / 맥시마이저 (VST2)

W1 Limiter처럼 **Threshold + Output Ceiling** 두 개로 쓰는 무료 리미터 플러그인입니다.
**레이턴시 0** (소리 지연 없음) 이면서 오버슈트 없는 진짜 브릭월로 동작합니다.

| 기능 | 참고한 플러그인 | 설명 |
|---|---|---|
| Threshold / Ceiling | W1 Limiter | 임계값을 낮출수록 소리가 커지고, 출력은 Ceiling을 절대 넘지 않음 |
| 제로 레이턴시 + 홀드 | — | 지연 없이 즉시 잡고, 줄인 게인을 잠깐(20 ms) 붙잡아 저음 찌그러짐 방지 |
| Auto Release | Limiter №6, L2 계열 | 짧은 피크는 빨리, 계속 눌리는 소리는 천천히 풀어서 펌핑 감소 |
| Safety Clip | Limiter №6 | 계산 오차가 있어도 Ceiling 초과 0 |

- 형식: VST 2.4 호환, 64비트 (OBS, Reaper, FL Studio, Ableton 등)
- Windows: 전용 GUI 포함 (OBS에서 "플러그인 인터페이스 열기"로 조절)
- 추가 런타임 설치 필요 없음 (Windows 기본 DLL만 사용)
- 라이선스: GPL-2.0-or-later (VST2 헤더로 GPL "VeSTige" 헤더를 사용)

## 설치 (Windows)

1. `ClearMax.dll`을 아래 폴더 중 하나에 복사합니다. (OBS가 자동으로 검색하는 위치)
   - `C:\Program Files\VSTPlugins\`
   - `C:\Program Files\Steinberg\VstPlugins\`
   - `C:\Program Files\Common Files\VST2\`
2. OBS 재시작 → 오디오 소스 우클릭 → **필터** → **+** → **VST 2.x 플러그인**
3. 목록에서 **ClearMax** 선택 → **플러그인 인터페이스 열기**

## 조작법

| 조작 | 동작 |
|---|---|
| 슬라이더 위/아래 드래그 | 값 변경 (Shift = 미세 조정) |
| 마우스 휠 | 한 단계씩 변경 (Shift = 미세 조정) |
| 더블클릭 / Ctrl+클릭 | 기본값으로 |
| AUTO RELEASE 버튼 | 자동 릴리스 켜기/끄기 |

미터: **IN**(입력 피크, Threshold를 넘으면 주황색) / **GR**(게인 리덕션) / **OUT**(출력 피크 + 피크 홀드)

## 파라미터

| 이름 | 범위 | 기본값 |
|---|---|---|
| Threshold | -30 ~ 0 dB | -6 dB |
| Ceiling | -30 ~ 0 dB | -1 dB |
| Release | 1 ~ 1000 ms | 50 ms |
| Auto Release | On / Off | On |

소리 지연은 0입니다. 영상과 싱크가 어긋나지 않고, 모니터링할 때도 늦게 들리지 않습니다.

### 방송용 추천값 (마이크)
Threshold -6 ~ -10 dB, Ceiling -1 dB, Release 50 ms, Auto Release On

## 빌드

Visual Studio (Windows):
```bat
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release
```

Linux (리눅스용 .so + MinGW가 있으면 Windows .dll까지, 테스트 포함):
```bash
./scripts/build.sh
```

## 구조

```
src/clearmax_dsp.h          리미터 엔진 (OS/VST 의존성 없음)
src/clearmax_plugin.cpp     VST2 진입점, 파라미터, 오디오 처리
src/clearmax_editor_win.cpp Windows GUI (Win32/GDI, 외부 라이브러리 없음)
src/aeffectx.h              VeSTige VST2 호환 헤더 (GPL, LMMS 프로젝트)
tests/test_dsp.cpp          엔진 테스트 (오버슈트, 레이턴시 0, 왜곡, NaN, 파라미터 변경)
tests/test_host.cpp         OBS와 같은 순서로 플러그인을 로드하는 테스트 호스트
```

## 동작 원리

입력에 `-Threshold` dB만큼 게인을 주고, 모든 채널 중 가장 큰 피크 기준으로 `Ceiling / 피크` 만큼
게인을 줄입니다. 지연 없이 **그 샘플에서 바로** 줄이기 때문에 레이턴시가 0이고, 게인은 항상
"이 샘플에 필요한 값" 이하로 유지되므로 출력이 Ceiling을 넘지 않습니다.

즉시 줄이는 방식은 저음 파형의 봉우리 사이에서 게인이 출렁이면 찌그러짐이 생기는데, 줄인 게인을
20 ms(또는 Release가 더 짧으면 Release 시간) 동안 붙잡아 두어서 이를 막습니다. 측정 결과 30 Hz ~ 1 kHz
사인파를 6 dB 눌러도 THD+N이 -148 dB 이하(측정 한계 수준)입니다.

이 플러그인은 W1 Limiter나 Waves의 코드를 사용하지 않은 독자 구현이며, 해당 회사와 관계가 없습니다.
