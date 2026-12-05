# ZeroRes (가칭) — 제로 레이턴시 다이내믹 레조넌스 서프레서

라이브(방송·공연) 사용을 목표로 한 **지연 0샘플** 레조넌스 억제 플러그인입니다.
이름은 임시이며, 출시 전에 독자적인 이름으로 바꿀 예정입니다.

## 구조

```
입력 ─┬──────────────────► [시간 영역 SVF 벨 필터 뱅크 (12/oct)] ──► 출력   지연 0
      │                              ▲ 대역별 게인 (샘플 단위 램프)
      └─► [인과적 STFT 분석, 5.3 ms 홉] ─► [공진 검출] ─► [목표 감쇠 곡선] ─► [최소제곱 피팅]
```

| 단계 | 구현 |
|---|---|
| 적응형 스레숄드 (Soft) | 1/24옥타브 그리드에서 **하위 35% 백분위수 엔벨로프**를 기준으로 한 돌출량(prominence). 입력 레벨과 무관하게 동작 |
| Hard 모드 | 고정 dBFS 스레숄드 × 공진 여부 (레벨에 반응) |
| Detail 매핑 | 기준선 창 폭(2 → 0.5옥타브), 필터 Q(2.5 → 16), 검출 스무딩을 노브 하나로 조절 |
| 잡음 억제 | 전력 평균, 돌출량 재귀 스무딩, 소프트 니, 노이즈 게이트, 주파수별 attack/release(고역이 빠름)와 tilt, 샘플 단위 게인 램프 |
| 필터 피팅 | 목표 곡선을 필터 캐스케이드가 재현하도록 정규화 최소제곱으로 대역 게인 계산. Q가 바뀌면 백그라운드 스레드가 행렬을 다시 계산하고, 락프리 트리플 버퍼로 교체 |

## 호환성

- 포맷: **VST3**, **CLAP**, **LV2**(Linux), **AU**(macOS). AAX는 Avid SDK와 PACE 서명이 필요해서 아직 넣지 않았습니다.
- 버스: 메인 입출력은 모노/스테레오(입력과 출력이 같아야 함). 사이드체인은 **선택 입력 버스**(모노/스테레오, 기본 꺼짐)라서 OBS처럼 Aux 버스를 제한하는 호스트에서도 동작합니다.
- 지연 0을 호스트에 보고하고, 테일 0, 블록 크기 독립(호스트가 알린 크기보다 큰 블록도 처리), 44.1~192 kHz를 지원합니다.
- 오프라인 렌더(DAW 바운스)에서는 피팅을 동기로 계산해서 **렌더할 때마다 결과가 같습니다**.
- 파라미터 ID는 고정이고(자동화·세션 호환), 상태에 버전 정보를 저장합니다.
- Bypass는 호스트 bypass 파라미터와 연결된 소프트 bypass입니다(분석을 계속하므로 다시 켤 때 끊김이 없음).

## 빌드

```bash
cmake -S zerores -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

JUCE 9.0.6과 clap-juce-extensions를 자동으로 내려받습니다. 로컬 사본을 쓰려면
`-DZERORES_JUCE_PATH=... -DZERORES_CLAP_JUCE_PATH=...`를 붙입니다.
Linux에서는 `libasound2-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxcomposite-dev libfreetype-dev libfontconfig1-dev libgl1-mesa-dev`가 필요합니다.

## 테스트

| 테스트 | 실행 |
|---|---|
| 엔진 단위 테스트 (지연, 널, 감쇠량, 레벨 의존성, 사이드체인, 블록 크기, 안정성, 결정성, 샘플레이트, CPU) | `build/engine_test` |
| REAPER 헤드리스 호스트 테스트 (VST3/CLAP/LV2 렌더 → 분석) | `tests/reaper/run_reaper_tests.sh <reaper> <작업폴더>` (reaper.ini의 플러그인 경로가 빌드 폴더를 가리켜야 함) |
| 알고리즘 시제품 (Python) | `cd proto && python3 test_proto.py` |

## 라이선스 참고

JUCE는 AGPLv3와 상용 JUCE 라이선스 중 하나를 골라 쓰는 이중 라이선스입니다. 소스를 공개하지 않고 판매하려면 JUCE 상용 라이선스 조건을 확인해야 합니다.

## 다음 단계

- 전용 UI (노드 편집 그래프, tilt, 프리셋, A/B)
- CPU 최적화 (현재 스테레오 48 kHz에서 코어 하나의 약 9%): 계수 보간 간격 늘리기, float SIMD
- 추적형 노치(좁은 공진 정밀 처리), 저역 해상도를 위한 다중 해상도 분석
- pluginval / clap-validator 검증, Windows·macOS 빌드(CI), OBS 실기 테스트
