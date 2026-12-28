# Beta Testing Guide (Tullius CTD Logger)

> 이 문서는 **베타 테스터용** 가이드입니다.  
> 결과는 “확정”이 아니라 **best-effort 추정 + 신뢰도(높음/중간/낮음)** 로 제공됩니다.

## 1) 설치 (MO2)

- GitHub Release의 zip를 MO2에서 “모드로 설치” 후 활성화합니다.
- 설치 결과에 아래 파일들이 포함되어야 합니다:
  - `SKSE/Plugins/SkyrimDiag.dll`
  - `SKSE/Plugins/SkyrimDiag.ini`
  - `SKSE/Plugins/SkyrimDiagHelper.exe`
  - `SKSE/Plugins/SkyrimDiagHelper.ini`
  - `SKSE/Plugins/SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe`
  - `SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolWinUI.exe`
  - `SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolNative.dll`

### WinUI 런타임 (`v0.2.52+`)

- 릴리즈 zip은 .NET 8과 Windows App SDK를 포함하는 self-contained WinUI 뷰어를 배포합니다. .NET Desktop Runtime 8 또는 Windows App Runtime 1.8을 따로 설치할 필요가 없습니다.
- `v0.2.53+`에서는 `SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe`가 런처이고, 실제 앱과 런타임은 `SkyrimDiagWinUI/app/` 아래에 있습니다.
- Windows App Runtime 1.8 설치 창이 표시되면 구버전(`v0.2.49`~`v0.2.51`) 또는 불완전하게 섞인 뷰어가 실행 중일 가능성이 큽니다. 기존 `SkyrimDiagWinUI` 폴더를 완전히 제거한 뒤 최신 zip 전체를 다시 설치하고 MO2 파일 제공자를 확인하세요.
- Microsoft Visual C++ Redistributable 2015-2022 (x64)는 필요합니다: https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist

## 2) 기본 동작

- SKSE로 게임을 실행하면(기본 설정 기준) Helper가 자동으로 붙어서 모니터링합니다.
- `OutputDir=`를 비워 두면 덤프/분석 결과는 보통 MO2 `overwrite\SKSE\Plugins\Tullius Ctd Logs\`에 생성됩니다.
  - 다른 폴더로 모으고 싶으면 `SkyrimDiagHelper.ini`의 `OutputDir=`를 설정하세요.
  - 직접 지정할 때는 따옴표 없이 경로 문자열만 적으면 됩니다. 절대경로도 되고, 상대경로는 헬퍼 폴더 기준입니다.

## 2-1) 추천 설정(베타용)

- `SkyrimDiag.ini`
  - `CrashHookMode=1` 권장 (정상 동작 중 C++ 예외 throw/catch 같은 오탐을 줄이는 데 도움)
  - 리소스 burst 구간 오버헤드 완화(기본값 권장):
    - `EnableAdaptiveResourceLogThrottle=1`
    - `ResourceLogThrottleHighWatermarkPerSec=1500`
    - `ResourceLogThrottleMaxSampleDivisor=8`
- `SkyrimDiagHelper.ini`
  - `DumpMode=1` 기본 권장 (FullMemory는 파일이 매우 커질 수 있음)
  - 덤프를 외부 역공학 도구로 직접 볼 때만 `DumpAllModuleCode=1` (모든 모듈 코드, 덤프 하나 0.5~0.9GB)
  - “fault module을 특정하지 못함”이 반복되면 **해당 문제 상황에서만** `DumpMode=2`로 올려 재캡처
  - 반복 버킷 자동 재캡처(기본 OFF):
    - `EnableAutoRecaptureOnUnknownCrash=1`
    - `AutoRecaptureUnknownBucketThreshold=2`
    - `AutoRecaptureAnalysisTimeoutSec=20`
    - 같은 crash bucket이 기준 횟수만큼 반복되고 분석이 약할 때(fault module 미확정, 후보 충돌, 스택 해제 실패), 게임이 아직 살아 있으면 다시 캡처: 정보를 더 담은 덤프(`_Richer`), 약한 근거가 더 겹쳐 반복되면 전체 메모리 덤프(`_Full`)
  - 시작 호환성 점검(기본 ON):
    - `EnableCompatibilityPreflight=1`
    - 결과 파일: `SkyrimDiag_Preflight.json` (Crash Logger 중복/BEES 위험/플러그인 스캔 상태 점검)
  - WER LocalDumps 안내(기본 ON):
    - `EnableWerDumpFallbackHint=1`
    - 크래시의 덤프를 쓰지 못했거나, 기록된 크래시 없이 게임이 0이 아닌 종료 코드로 끝나면 `SkyrimDiag_WER_LocalDumps_Hint.txt` 생성(멈췄거나 종료 중이던 게임을 끈 것으로 보이면 제외)
  - 저장/로드 중 팝업이 거슬리면 `AutoOpenCrashOnlyIfProcessExited=1` 유지(기본): 게임이 종료될 때만 크래시 뷰어 자동 오픈
  - 디스크 정리(기본값 권장, `0`=무제한):
    - `MaxCrashDumps`, `MaxHangDumps`, `MaxManualDumps`, `MaxEtwTraces`
    - `MaxForcedCloseCrashDumps` (기본 3): 게임을 닫는 중에 난 오류의 덤프는 따로 세어 진짜 크래시 덤프를 밀어내지 않음
    - `MaxTotalDumpGB` (기본 5GB): 덤프 전체 크기 상한. 넘으면 오래된 덤프부터 지우고, 가장 최근 캡처와 하루가 지나지 않은 종류별 최신 캡처는 남김
    - `MaxHelperLogBytes`, `MaxHelperLogFiles`
  - `HangThresholdInMenuSec` : 메뉴/종료 직전 같은 “메뉴 상태”에서의 프리징 기준(기본 30초)
    - 정상 종료 직전에 일시적으로 heartbeat가 멈춰도 hang dump가 쌓이지 않도록, 메뉴 상태에서는 더 높은 임계값을 사용합니다.
    - 종료가 이 임계값보다 오래 걸려도, 게임 프로세스에 스레드가 하나만 남았으면(종료 처리 중) hang dump를 만들지 않고 Helper 로그에 `Hang detected while the game is closing`만 남깁니다.
  - ETW hang 프로필:
    - `EtwHangProfile` 기본 프로필
    - `EtwHangFallbackProfile` (선택) 기본 프로필 실패 시 재시도

## 3) 캡처 방식

### A. 실제 CTD(게임이 튕김)

- 게임이 튕긴 직후 생성된 `*_Crash_*.dmp`를 기준으로 확인합니다.

### B. 프리징/무한로딩 (자동 감지)

- 프리징/무한로딩이 일정 시간 이상 지속되면 `*_Hang_*.dmp`가 생성됩니다.
- 모드팩마다 로딩 시간이 크게 다르기 때문에, `SkyrimDiagHelper.ini`의 임계값이 중요합니다:
  - `HangThresholdInGameSec` : 인게임 프리징 기준(기본 10초)
  - `HangThresholdLoadingSec` : 최근 로딩 기록이 없거나 `EnableAdaptiveLoadingThreshold=0`일 때의 로딩 화면 기준(기본 600초)
  - `HangThresholdInMenuSec` : 메뉴(일시정지/메인메뉴/종료 직전 등) 기준(기본 30초)
  - `EnableAdaptiveLoadingThreshold=1` (기본값)이면 최근 로딩 10번의 시간으로 로딩 화면 기준을 정합니다. `AdaptiveLoadingMinSec`(기본 120초)보다 짧거나 `AdaptiveLoadingMaxSec`(기본 1800초)보다 길어지지 않습니다.
  - **Alt-Tab(백그라운드) 주의:** 게임이 Alt-Tab으로 “일시정지”되는 환경에서는 heartbeat가 멈출 수 있습니다. 기본 설정(`SuppressHangWhenNotForeground=1`)은 **비포그라운드 상태에서 자동 hang dump 생성을 억제**합니다. (백그라운드 프리징도 자동 덤프를 원하면 `0`으로)
  - **Alt-Tab 복귀 직후 오탐 방지:** 포그라운드로 돌아온 직후 잠깐 동안은 heartbeat가 바로 회복되지 않을 수 있습니다. 기본 설정(`ForegroundGraceSec=5`)은 이 구간에서 자동 hang dump 생성을 잠시 유예합니다.
  - **느린 종료:** 메뉴 상태(일시정지 메뉴, 메인 메뉴, 콘솔의 qqq 등)에서 잡힌 hang dump는 그 프리징이 끝날 때까지 분석을 미룹니다. 게임이 회복하거나 0이 아닌 코드로 끝나면 분석하고, 멈춘 채로 정상 종료(exit code 0)하면 종료가 느렸던 것이므로 덤프와 함께 쓴 파일을 분석 전에 지웁니다(크래시 이력에도 남지 않음). 게임 중 프리징의 덤프는 바로 분석하고 지우지 않습니다. 남기려면 `KeepSlowShutdownHangDumps=1`.
    - 캡처할 때 게임의 대화상자(플러그인 오류 메시지 등)가 떠 있었으면 느린 종료로 보지 않고 덤프를 남깁니다.
    - 게임 중 Alt+F4처럼 메뉴 밖에서 시작한 종료가 오래 걸리면 게임 중 프리징으로 캡처됩니다. 그 뒤 게임이 종료 처리 중(스레드가 하나만 남음)인 것이 보이면 Helper 로그에 `The game entered its exit after the hang capture`가 남고, 정상 종료 때 프리징 뷰어를 열지 않습니다(덤프는 남음).
    - 프리징 때 바로 뷰어를 여는 설정(`AutoOpenViewerOnHang=1`에 `AutoOpenHangAfterProcessExit=0`)이면 캡처 즉시 뷰어가 분석하므로 분석을 미루지 않고, 느린 종료의 덤프도 지우지 않습니다.

### C. 수동 스냅샷(핫키)

- `Ctrl+Shift+Backspace` : 현재 상태를 “스냅샷”으로 캡처합니다. (`SkyrimDiagHelper.ini`의 `ManualCaptureHotkey=`로 변경할 수 있습니다. v0.2.68-rc3까지의 `Ctrl+Shift+F12`는 이제 Crash Logger 스레드 덤프만 동작시킵니다.)
- 정상 상태에서 찍은 수동 스냅샷은 “문제가 있다”는 의미가 아닐 수 있습니다.
  - heartbeat가 5초 이상 멈췄고 게임 창이 앞에 있거나(WCT의 `capture.gameInForeground`) 창이 응답하지 않는(`capture.gameWindowResponsive`가 false) 상태에서 찍으면 프리징으로 분석합니다. 창이 응답하는 채 백그라운드에서 찍었거나 이 값들이 없는 이전 버전 덤프는 스냅샷으로 두되, "멈춤이 아닙니다"라고 단정하지 않고 몇 초 동안 응답이 없었는지 알려 줍니다.
  - 진단은 **문제 상황(프리징/무한로딩/CTD 직전)** 에서 캡처했을 때 가장 유효합니다.

## 3-1) “빠른 재현” 테스트(가능한 경우)

CTD가 잘 안 나는 모드팩에서는, 베타 검증을 위해 “기능이 동작하는지”만 빠르게 확인할 수 있습니다.

- `SkyrimDiag.ini`에서 `EnableTestHotkeys=1`
  - `Ctrl+Shift+F10` : 의도적 크래시(CTD 덤프 생성 확인)
  - `Ctrl+Shift+F11` : 의도적 행(프리징) 유발(행 감지/WCT/덤프 생성 확인)

> 주의: 테스트 후에는 `EnableTestHotkeys=0` 으로 되돌리는 것을 권장합니다.

## 4) DumpTool로 보는 법(유저 기준)

- `SkyrimDiagDumpToolWinUI.exe`를 실행한 뒤 `.dmp` 파일을 선택합니다.
- 또는 커맨드라인에서 `SkyrimDiagDumpToolWinUI.exe "path\\to\\dump.dmp"` 로 열 수 있습니다.
- DumpTool 언어:
  - 기본: 영어(넥서스 배포용)
  - CLI: `SkyrimDiagDumpToolWinUI.exe --lang en|ko <dump>`
- `*_SkyrimDiagSummary.json`에는 `schema`(버전 메타데이터)와 `triage`(수동 라벨링) 필드가 포함됩니다.
  - 같은 덤프를 재분석해도 기존 `triage` 값은 보존됩니다.
- 탭 가이드:
  - **요약**: “결론”을 한 문장으로 표시(신뢰도 포함)
  - **근거**: 왜 그렇게 판단했는지(콜스택/스택 스캔/리소스 충돌/WCT 등)
  - **이벤트**: 크래시/행 직전 어떤 이벤트가 있었는지(상관관계 단서)
  - **리소스**: 최근 로드된 `.nif/.hkx/.tri` 및 MO2 제공자(충돌 단서)
  - **WCT**: 프리징 시 스레드가 무엇을 기다리는지(데드락/바쁜 대기 추정)

## 4-1) 자주 하는 오해(중요)

- “유력 후보”는 **확정 원인**이 아니라 “가능성 높은 후보”입니다.
- “수동 캡처(스냅샷)”은 정상 상태에서도 찍힐 수 있으며, 이것만으로 문제를 단정하지 않습니다.
- 로딩이 매우 긴 모드팩은 자동 프리징 감지 임계값이 높아야 오탐이 줄어듭니다(Adaptive 추천).

## 5) 이슈 리포트(필수 정보)

원인 분석 정확도를 높이려면 아래 정보가 필요합니다.

### 필수 첨부 파일

- 문제 상황의 `*.dmp` 1개
- 같은 이름의:
  - `*_SkyrimDiagReport.txt`
  - `*_SkyrimDiagSummary.json`
  - `*_SkyrimDiagBlackbox.jsonl` (있다면)
  - `SkyrimDiag_WCT_*.json` (있다면)
  - `SkyrimDiag_Preflight.json` (있다면)
- (있다면) Crash Logger SSE/AE의 `crash-*.log` 또는 `threaddump-*.log`

### 함께 적어주세요

- 게임 버전(SE/AE/VR) + 실행 파일 버전(가능하면)
- SKSE 버전
- MO2 사용 여부(대부분 yes) + “단일 프로필인지”
- 문제 유형: CTD / 무한로딩 / 프리징 / 프레임드랍(히치)
- 재현 조건(어디서, 무엇을 하면, 로딩 시간 등)

### 이슈 템플릿(복사해서 사용)

```text
[환경]
- 게임: SE/AE/VR, 버전:
- SKSE 버전:
- MO2 사용: 예/아니오
- 단일 프로필: 예/아니오

[문제 유형]
- CTD / 프리징 / 무한로딩 / 히치

[재현 방법]
- (가능하면 단계별로)

[첨부]
- *.dmp:
- *_SkyrimDiagReport.txt:
- *_SkyrimDiagSummary.json:
- *_SkyrimDiagBlackbox.jsonl: (있으면)
- SkyrimDiag_WCT_*.json: (있으면)
- SkyrimDiag_Preflight.json: (있으면)
- Crash Logger crash-*.log / threaddump-*.log: (있으면)

[추가 메모]
- 최근 설치/업데이트한 모드/플러그인:
- 추정 원인 또는 의심 모드:
```

## 6) 보안/개인정보 주의

- 덤프/로그에는 **PC 경로(드라이브 문자/유저명)** 가 포함될 수 있습니다.
- 공개 업로드가 부담되면, 경로가 보이는 스크린샷/로그는 일부 마스킹 후 공유해주세요.
