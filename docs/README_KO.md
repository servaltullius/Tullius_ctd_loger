# Tullius CTD Logger — 한국어 안내

[![Latest Release](https://img.shields.io/github/v/release/servaltullius/Tullius_ctd_loger)](https://github.com/servaltullius/Tullius_ctd_loger/releases/latest)

> 내부 파일명/바이너리는 `SkyrimDiag.*`로 남아있을 수 있습니다 (호환/개발 편의 목적).

Skyrim SE/AE 환경에서 **CTD(크래시) / 프리징 / 무한로딩**을 best-effort로 캡처하고,
맨 위에 쉬운 말로 된 **빠른 답**(무슨 일이 있었는지, 의심되는 모드와 그 가능성, 해볼 일 한 가지, 접근 위반이면 어떻게 튕겼는지)을 먼저 보여 주고,
그 아래에 WinDbg 없이 볼 수 있는 **요약 / 근거 / 체크리스트**를 자세히 보여주는 진단 도구입니다.

- **크래시를 막아주는 모드가 아닙니다.** 예외를 삼키거나 실행을 계속하지 않습니다.
- **업로드/텔레메트리 없음.** 결과물은 로컬에 저장되며, 온라인 심볼 다운로드는 기본 OFF (`AllowOnlineSymbols=0`).
- **게임 프레임에 Address Library ID** — 덤프에 게임 버전의 Address Library 파일을 함께 담아, 크래시 콜스택(맨 위 프레임부터 표시)이 `SkyrimSE.exe+0x49fb54 (ID 29895+0xe4)`처럼 나옵니다. 모드 제작자가 바로 찾아볼 수 있습니다. 콜스택이 모드의 후킹 코드에서 끊기면 그렇다고 알리고, 그 코드에 기록된 다음 점프가 어디로 가는지 보여 줍니다.
- **CrashLoggerSSE 연동** — 시각별 `crash-*.log` / `threaddump-*.log`를 자동으로 찾아서 함께 표시합니다. v1.27 로그까지 확인했습니다. 콜스택 상위 모듈은 크래시 로그에서만 집계하고, 스레드 덤프의 전체 스레드 모듈 집계는 쓰지 않습니다. `Callstack:` 섹션이 없는 일반 런타임 `CrashLogger.log`는 크래시 근거로 사용하지 않습니다.

---

## 필수 요구사항

- **Skyrim SE / AE** (Windows): 1.5.97, 1.6.x, 1.7.104 (`v0.2.62+`; VR은 지원하지 않습니다)
- [SKSE64](https://skse.silverlock.org/): 게임 버전에 맞는 것(1.7.104는 SKSE 2.3.1 필요)
- [Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444) (1.7.104는 v13 All in One 필요)
- WinUI 뷰어 런타임:
  - 릴리즈 zip의 WinUI 뷰어는 `v0.2.52`부터 self-contained로 포함됩니다. 사용자가 .NET Desktop Runtime 8 또는 Windows App Runtime 1.8을 따로 설치할 필요가 없습니다.
  - `SkyrimDiagWinUI\\app` 아래의 많은 파일은 함께 동봉된 .NET / Windows App SDK 런타임입니다. 파일을 개별 삭제하거나 뷰어 EXE만 복사하지 마세요. 업데이트할 때는 기존 `SkyrimDiagWinUI` 폴더를 제거한 뒤 새 릴리즈 zip 전체를 설치하세요.
  - [Visual C++ Redistributable 2015-2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- (선택/권장) [Crash Logger SSE AE VR — PDB support](https://www.nexusmods.com/skyrimspecialedition/mods/59818)

## 구성 요소

| 구성 요소 | 파일 | 역할 |
|-----------|------|------|
| SKSE 플러그인 | `SkyrimDiag.dll` | 블랙박스(이벤트/상태) 기록, heartbeat, (옵션) 리소스 기록 |
| Helper | `SkyrimDiagHelper.exe` | 외부 프로세스 — 게임에 attach, 프리징/무한로딩 감지, 덤프 + WCT 저장 |
| 분석 엔진(내부용) | `SkyrimDiagDumpToolCli.exe` | 창 없이 돌며, 캡처 뒤 Helper가 실행해 리포트를 만듭니다. 직접 실행할 필요는 없습니다 |
| WinUI 뷰어 | `SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe` | 찾기 쉬운 대화형 뷰어 실행 런처 |
| WinUI 앱 런타임 | `SkyrimDiagWinUI/app/` | self-contained 뷰어 앱, 런타임 파일, 네이티브 분석 엔진, data |

> **"창이 하나 더 뜨나요?"** — 분석 엔진은 창 없이 돌고, 결과를 보여주는 창은 WinUI 뷰어뿐입니다.
> v0.2.84부터 Helper는 분석 엔진을 먼저 실행하고, 뷰어는 그 결과를 보여 줍니다. 뷰어가 열리지 못해도 텍스트 리포트는 남습니다.

## 설치 (MO2)

1. GitHub Release의 zip을 **MO2에서 "모드로 설치"** 후 활성화
2. 아래 파일이 포함되어 있는지 확인:
   - `SKSE/Plugins/SkyrimDiag.dll` + `.ini`
   - `SKSE/Plugins/SkyrimDiagHelper.exe` + `.ini`
   - `SKSE/Plugins/SkyrimDiagDumpToolCli.exe`
   - `SKSE/Plugins/SkyrimDiagWinUI/SkyrimDiagDumpToolWinUI.exe`
   - `SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolWinUI.exe`
   - `SKSE/Plugins/SkyrimDiagWinUI/app/SkyrimDiagDumpToolNative.dll`
3. **SKSE로 게임 실행**

## 사용법

1. SKSE로 실행하면 Helper가 자동으로 붙습니다
2. CTD·프리징·무한 로딩이 발생하면 [출력 폴더](#출력-위치)에서 덤프(`.dmp`)와 리포트를 확인하세요.
3. 직접 분석하려면 `SkyrimDiagDumpToolWinUI.exe`를 열고 **최근 기록**에서 **덤프 선택**으로 `.dmp` 파일을 고른 뒤 **지금 분석**을 누르세요. **분석 결과**에서 요약과 다음 조치를, **원시 데이터**에서 콜스택과 리포트 전문을 볼 수 있습니다.
   - 또는 커맨드라인에서 `SkyrimDiagDumpToolWinUI.exe "경로\\dump.dmp"` 실행
   - `v0.2.53+`에서는 `SkyrimDiagWinUI` 최상위의 `SkyrimDiagDumpToolWinUI.exe`가 런처입니다. 많은 런타임 파일은 `SkyrimDiagWinUI\\app` 아래에 모아 둡니다.

**수동 스냅샷:** `Ctrl+Shift+Backspace` (`SkyrimDiagHelper.ini`의 `ManualCaptureHotkey=`로 변경)
> 정상 플레이 중 찍은 스냅샷은 신뢰도가 낮을 수 있습니다. 프리징/무한로딩/CTD 직전에 찍는 것이 가장 유효합니다.
> 게임이 5초 이상 응답하지 않고, 게임 창이 앞에 있거나 창까지 응답이 없을 때(Windows가 "응답 없음"으로 표시) 찍은 스냅샷은 프리징으로 분석합니다(무한 로딩은 자동 캡처의 로딩 기준인 2\~30분이 지나기 전에 찍을 때가 많습니다). 게임이 백그라운드에 있고 창은 응답하면 일시정지와 구분되지 않으므로 스냅샷으로 둡니다.
>
> v0.2.68-rc3까지는 `Ctrl+Shift+F12`였습니다. Crash Logger 1.25가 같은 키를 스레드 덤프 단축키로 쓰는데, 이 스레드 덤프는 게임 스레드를 하나씩 멈추며 게임을 멈추게(교착) 할 수 있습니다. 그래서 지금 `Ctrl+Shift+F12`를 누르면 Tullius 스냅샷이 아니라 Crash Logger 스레드 덤프만 동작합니다. `ManualCaptureHotkey`를 Crash Logger 단축키의 키를 모두 포함하는 조합으로 바꾸지 마세요. 시작 시 사전 점검이 `CRASH_LOGGER_HOTKEY_COLLISION`으로 경고합니다.

## 결과를 안전하게 해석하는 법

Tullius는 CrashLogger를 대체하는 도구가 아니라 서로 다른 근거를 보완하는 도구입니다. 검토 완료 실사고 코퍼스가 충분하지 않으므로 다른 크래시 로거보다 근본 원인 적중률이 높다고 수치로 주장하지 않습니다.

- **비교적 강한 근거:** 덤프의 fault module과 유효한 CrashLogger 프레임이 같은 비시스템 DLL을 가리키는 경우입니다. 소스 점검이나 격리 우선순위가 높다는 뜻이며, 근본 원인 자동 확정은 아닙니다.
- **피해 위치 가능성:** `CrashLogger.dll`, 훅 프레임워크, 게임 EXE 또는 시스템 DLL은 손상된 상태가 마지막으로 관측된 위치일 수 있습니다. `v0.2.57+`는 이미 캡처한 원래 예외가 후속 CrashLogger 내부 예외로 교체되지 않도록 보호하고, 페어링된 로그가 뒷받침하면 유효한 비훅 DLL 프레임 후보를 조심스럽게 우선 안내합니다.
- **다른 예외를 처리하던 중 난 크래시:** 같은 스레드에서 먼저 난 예외를 처리하던 예외 처리기 안에서 튕겼으면(예: 모든 예외를 먼저 받는 DLL의 벡터 예외 처리기), 분석기가 그 앞선 예외를 스레드 스택에서 읽습니다(ADR-0039). 앞선 예외가 난 모듈을 먼저(최대 중간), 처리기 모듈을 그다음(낮음)으로 의심하고, 결론·빠른 답·리포트에 둘 다 적습니다. 콜스택이 처리기 안에서 끊기면(예: Mod Organizer 2의 `usvfs_x64.dll`이 건 후킹) Windows가 스택에 남긴 기록에서 앞선 예외를 찾습니다(ADR-0051).
- **해제된 코드로 이동:** 그 코드를 부른 모듈은 주소를 썼을 뿐입니다. Helper는 게임이 도는 동안 30초마다 게임의 실행 메모리에 있는 후킹 점프 코드를 기록합니다(ADR-0024). 그래서 해제된 코드가 그런 후킹이었으면 누구의 후킹인지 리포트에 나옵니다. 기록된 점프 코드가 바로 그 주소에서 시작했으면 중간, 그 메모리의 다른 점프 코드만 그 모듈을 가리키면 낮음입니다.
- **스크립트가 호출한 함수 안에서 난 크래시 (v0.2.85):** Papyrus 스크립트가 SKSE 플러그인의 함수를 호출했고 그 안에서 빈 값을 사용하다 튕겼으면, 리포트가 그 사실을 알립니다. MO2를 쓰고 덤프에서 함수 이름을 알 수 있으면 그 함수를 호출하는 스크립트가 든 모드도 보여 줍니다. 이 모드들부터 확인하세요. 어느 스크립트가 호출했는지는 덤프에 남지 않으므로 의심 후보에는 올리지 않습니다.
- **GPU에서 멈춘 프리징 (v0.2.86):** 게임이 GPU를 기다리거나 그래픽 드라이버 안에서 멈췄으면, 리포트는 스택 아래쪽의 모드가 아니라 그래픽 드라이버를 안내합니다. 가능성은 낮음이고, 게임의 마지막 응답 앞뒤 60초 안에 드라이버 오류가 기록됐으면 중간입니다. 그 오류를 일으킨 것이 드라이버인지, GPU인지, 업스케일러 같은 그래픽 모드인지는 알 수 없습니다. 그래픽 호출을 직접 한 모드는 의심 후보로 남습니다.
- **콘솔 명령을 처리하다 난 크래시 (v0.2.86):** 분석하는 PC에 덤프와 같은 `SkyrimSE.exe`가 있으면 어떤 명령이었는지 알립니다(예: `coc`). 명령을 넘겨주기만 한 모드는 의심 후보에서 빼고 근거에만 적습니다. 모드가 엉뚱한 때에 명령을 실행한 것인지는 덤프로 알 수 없습니다.
- **같은 세이브의 반복 실패:** 플러그인이 어떤 세이브를 불러오기 시작했는지 기록합니다(ADR-0025). 이미 한 번 불러오다 실패한 세이브를 불러오다 다른 곳에서 또 튕겼고 그 뒤나 그 전 하루 동안 다른 세이브는 실패하지 않았다면, 리포트는 그 세이브의 데이터를 먼저 의심하고(중간) 이전 세이브를 불러와 보라고 안내합니다. 처음 실패했거나 매번 같은 곳에서 실패하면 평소 후보를 그대로 보여 줍니다.
- **문맥 단서:** 참조된 ESP/ESM 레코드, 최근 로드 리소스와 제공 모드는 사고 주변의 상관관계입니다. 독립 스택, 재현 또는 소스 수준 일치가 없으면 원인 모드로 단정하면 안 됩니다.
- 같은 사고의 기록으로 보이는 Crash Logger 로그가 여럿이거나 시각 차이가 크면 로그의 신뢰도를 낮춥니다. 이 로그만으로는 후보의 신뢰도를 ‘높음’으로 올리지 않습니다. 덤프와 로그에 기록된 프로세스 ID가 서로 다르면 ESP 참조를 포함해 그 로그의 단서를 원인 판단에서 제외합니다.

## 출력 위치

- 기본 (`OutputDir=`를 비워둘 때): MO2 `overwrite\SKSE\Plugins\Tullius Ctd Logs\`
- 변경: `SkyrimDiagHelper.ini`에서 `OutputDir=` 설정
  비워 두면 기본 `Tullius Ctd Logs` 폴더를 사용합니다. 직접 지정할 때는 따옴표 없이 경로 문자열만 적으면 됩니다. 절대경로를 써도 되고, 상대경로는 헬퍼 폴더 기준으로 해석됩니다.
- 시작 시 호환성 점검 결과: `SkyrimDiag_Preflight.json` (설정 `EnableCompatibilityPreflight=1`)
- WER LocalDumps 안내: `SkyrimDiag_WER_LocalDumps_Hint.txt` (설정 `EnableWerDumpFallbackHint=1`). 크래시를 기록했지만 덤프를 쓰지 못했을 때와, 기록된 크래시 없이 게임이 0이 아닌 종료 코드로 끝났을 때 생깁니다. 멈췄거나 종료 중이던 게임을 끈 것으로 보이면 만들지 않습니다.
- 게임이 0이 아닌 종료 코드로 끝났는데 기록된 크래시가 없고 Windows 오류 보고에서 그 종료의 기록(Application 로그 이벤트 1000)을 찾으면, `SkyrimDiagHelper.log`에 그 예외 코드, 모듈, 버전, 오프셋이 한 줄 남습니다. Windows가 응답 없음으로 닫은 종료(`0xCFFFFFFF`)는 제외합니다. 프로세스가 끝난 위치이지 문제가 시작된 위치가 아닐 수 있습니다(ADR-0038).

## Linux (Wine / Proton)

Wine/Proton에서도 캡처와 텍스트 리포트는 동작하지만, WinUI 뷰어는 실행되지 않습니다([#5](https://github.com/servaltullius/Tullius_ctd_loger/issues/5)). 뷰어에 필요한 Windows App Runtime을 Wine이 제공하지 않고, winetricks로도 설치할 수 없습니다.

- SKSE 플러그인과 `SkyrimDiagHelper.exe`는 평소처럼 CTD·프리징·수동 덤프를 캡처합니다. 캡처마다 출력 폴더에 `*_SkyrimDiagReport.txt`와 `*_SkyrimDiagSummary.json`도 생성되니 `.txt` 리포트를 확인하세요.
- v0.2.59부터 Helper가 Wine을 감지해 뷰어 자동 열기를 끄므로, 모든 캡처에 리포트가 생성됩니다. Wine에서 `SkyrimDiagDumpToolWinUI.exe`를 실행하면 이 안내가 표시되고, 덤프를 넘기면 해당 덤프의 리포트를 만든 뒤 열지 물어봅니다.
- 이전 버전에서는 `SkyrimDiagHelper.ini`에서 `AutoOpenViewerOnCrash=0`, `AutoOpenViewerOnHang=0`으로 설정하세요. 그렇지 않으면 게임이 곧바로 종료되는 CTD에서 Helper가 뜨지 않는 뷰어를 기다리느라 덤프만 남을 수 있습니다.
- 덤프를 직접 분석하려면 뷰어 런처에 덤프를 넘기세요: `wine SkyrimDiagWinUI\SkyrimDiagDumpToolWinUI.exe "경로\dump.dmp"`. 위와 같이 그 덤프의 리포트를 만든 뒤 열지 물어봅니다.
- Wine에서는 WCT 대기 체인을 쓸 수 없고(Wine 미구현), 심볼·소스 줄 정보가 줄어들 수 있습니다.

## 캡처 방식

| 상황 | 덤프 파일 패턴 | 트리거 |
|------|---------------|--------|
| CTD (게임 튕김) | `*_Crash_*.dmp` | 자동 |
| 프리징 / 무한로딩 | `*_Hang_*.dmp` | 자동 (임계값 기반) |
| 수동 스냅샷 | `*_Manual_*.dmp` | `Ctrl+Shift+Backspace` (`ManualCaptureHotkey=`) |

Helper가 첫 예외를 확인하는 동안 다른 치명적인 예외가 플러그인의 최상위 예외 필터에 도달하면 **2차 예외**로 기록될 수 있습니다. Crash Logger가 없어도 동작합니다. 기본 설정에서는 2차 예외가 들어오면 회복 확인을 중단하고 첫 예외의 덤프부터 씁니다. 게임이 아직 실행 중이고 시간이 충분하면 보조 덤프(`SkyrimDiag_SecondFault_*.dmp`)도 남길 수 있습니다. 뷰어에 **보조 덤프 열기**가 보이면 이 파일도 확인하세요. 보조 덤프를 쓰지 못한 이유는 `SkyrimDiag_SecondFault_*.json`의 `reason` 항목에 남습니다.

**풀 캐시 생성 중 감시 (v0.2.84)** 기본 설정(`SuppressDuringGrassCaching=1`)에서 SkyrimSE.exe 옆에 `PrecacheGrass.txt`가 있으면 SKSE의 플러그인 로드가 끝날 때까지 기다립니다. 생성기가 없으면 감시를 시작합니다. NGIO가 있어도 세이브를 불러오기 시작하거나 새 게임을 시작하면 감시를 재개합니다. 생성기가 종료 직전에 파일을 지울 수 있어 파일이 사라진 것만으로는 감시를 켜지 않습니다. 플러그인과 Helper를 함께 교체하세요. 이전 버전인 v0.2.83은 이 파일이 있으면 세션 내내 감시를 중단하므로 생성을 모두 마친 뒤에만 파일을 따로 옮겨 주세요.

**메모리가 부족할 때 (v0.2.85)** Helper는 게임을 감시하기 시작할 때 64MB를 미리 확보하고, 캡처를 시작할 때 풉니다. 이 메모리는 Windows의 커밋 한도에는 포함되지만 RAM은 차지하지 않습니다. 그래서 PC의 메모리가 바닥나도 덤프와 텍스트 리포트를 남길 수 있습니다. 풀린 메모리를 게임이 먼저 가져갔거나, 처음부터 확보할 메모리가 없었거나, 다른 캡처를 한 지 1분이 지나지 않았다면 실패할 수 있습니다. 뷰어가 시작한 지 30초 안에 오류로 꺼지면 오류 코드를 알리고, 텍스트 리포트가 있으면 열지 묻습니다.

**Open Shaders 호환성** 2.24.0~2.26.0은 SkyrimDiag.dll이 있으면 스스로 꺼집니다. [Open Shaders 2.27.0](https://github.com/alandtse/open-shaders/releases/tag/v2.27.0)은 이 DLL의 파일 버전을 읽을 수 있고 버전이 0.2.83.0 이상이면 허용합니다.

프리징 감지 임계값 (`SkyrimDiagHelper.ini`):
- `HangThresholdInGameSec` / `HangThresholdLoadingSec`
- `HangThresholdInMenuSec` (기본 30): 메뉴가 열려 있을 때, 메뉴에서 게임을 끄는 동안도 포함
- `EnableAdaptiveLoadingThreshold=1` (권장 — 로딩 시간 자동 학습)

### 반복 프리징과 종료 구분

- 같은 출력 폴더에서 같은 프리징 양상이 반복되면 첫 진단에 이번까지 몇 번인지 표시합니다. 대기 위치가 같아도 원인은 다를 수 있습니다. 최근 분석 이력 100건 중 새 분석기로 분석한 과거 기록만 집계합니다. 오래된 덤프를 나중에 분석했다면 더 최근 리포트를 다시 열면 횟수가 갱신됩니다. 같은 덤프를 다시 열거나 복사해도, 한 번 멈춘 동안 여러 덤프를 찍어도 횟수는 늘지 않습니다.
- 게임 엔진의 잠금이 서로 얽혔다면 리포트에서 누가 어떤 잠금을 기다리고 누가 보유했는지 확인하세요. 읽기 잠금은 스레드가 실행하던 함수에서 보유자를 추정할 수 있습니다. 가까운 오브젝트는 해당 스레드에서 찾은 단서입니다. 주소만으로 그 오브젝트에 잠금이 들어 있다거나 특정 모드가 원인이라고 단정할 수 없습니다.
- 큰 모드팩에서는 게임을 끄는 데 메뉴 기준 시간보다 오래 걸릴 수 있습니다. 종료 처리 중 스레드가 하나만 남으면 Helper가 프리징 덤프를 만들지 않습니다. 메뉴에서 멈추면 게임이 회복하거나 종료될 때까지 분석을 미룹니다. 멈춘 채 정상 종료되면 느린 종료로 보고 덤프를 정리합니다. `KeepSlowShutdownHangDumps=1`이면 보관하고 분석합니다.
- 게임의 대화상자가 떠 있었거나 **프리징 기준을 넘긴 뒤 종료 요청이 들어오면** 덤프를 보존합니다. 이미 게임의 종료 플래그가 켜진 뒤라면 뒤늦은 닫기 요청이 기존 판정을 바꾸지 않습니다. 창 닫기나 Alt+F4 입력만으로 게임이 종료 중이었다고 판단하지 않습니다.
- 플레이 중 프리징은 보통 바로 분석하고 덤프를 남깁니다. 프리징 때 바로 뷰어를 여는 설정(`AutoOpenViewerOnHang=1`과 `AutoOpenHangAfterProcessExit=0`)도 덤프를 보존합니다.

## 저장한 분석 결과 확인

- 기본 설정에서는 헬퍼가 백그라운드 분석기를 먼저 실행합니다. 뷰어가 열리지 않아도 덤프 옆의 `*_SkyrimDiagReport.txt`와 `*_SkyrimDiagSummary.json`을 확인하세요. 둘 중 하나가 없으면 `SkyrimDiagHelper.log`에서 해당 덤프 이름과 `stage`, `win32_error`, `exit_code`를 찾으세요.
- Crash Logger 로그를 나중에 받았다면 덤프 옆에 원본 `.log`나 `.txt`를 두고 덤프를 다시 여세요. 뷰어가 주변 로그와 사건 기록의 변경을 확인합니다. MO2 전용 폴더나 사용자 지정 폴더에서만 로그를 바꿨다면 **다시 분석**을 누르세요. 같은 이름의 다른 파일은 원본으로 열지 않습니다.
- 다른 프로세스의 로그와 개별 사건을 구분할 수 없는 합본은 모드 후보에서 제외합니다. Skyrim 이외의 프로그램이 만든 것으로 확인된 덤프는 원래 예외와 스택을 보존하고 게임 CTD 집계에서 제외합니다.
- 프리징 덤프 저장 중 일시적인 오류가 발생하면 같은 멈춤에서 최대 두 번 더 시도합니다. `Hang dump attempt failed`에 시도 횟수와 오류, 다음 시도 여부가 남습니다. 수동 캡처와 크래시 신호가 겹치면 크래시 수집을 우선합니다.
- 자동 재수집은 기본값이 꺼져 있습니다. 켰을 때 추가 파일이 저장됐는지는 `SkyrimDiag_Incident_*.json`의 `recapture_evaluation`에서 `status=written`과 `dump` 파일명을 확인하세요. 먼저 생성된 보고서에는 판정 대기 중으로 나올 수 있습니다. 수동·프리징 캡처는 추가 덤프를 자동 생성하지 않습니다.
- 같은 덤프의 복사본이나 수정 시각만 바뀐 파일은 한 번만 셉니다. 원본과 자동 재수집본의 연결이 확인되면 두 파일도 같은 사건으로 셉니다.

## 언어

WinUI DumpTool UI는 기본적으로 Windows UI 언어를 따릅니다.
```
SkyrimDiagDumpToolWinUI.exe --lang ko   # 한국어 강제
SkyrimDiagDumpToolWinUI.exe --lang en   # 영어 강제
```

## "저장/로드 중 창이 뜨는데 게임은 계속됨"

- 저장/코세이브 과정에서 발생한 예외가 내부에서 처리(handled)되면 게임이 계속될 수 있습니다.
- 이 경우 "유력 후보"는 확정 원인이 아니라 **위험 신호**로 해석하세요.
- 팝업을 줄이려면 `SkyrimDiagHelper.ini`에서:
  - `AutoOpenCrashOnlyIfProcessExited=1` (기본) — 게임 종료 시에만 뷰어 자동 오픈
  - `AutoOpenViewerOnCrash=0` — 자동 오픈 완전 끄기

## "CTD 났는데 DumpTool 창이 안 뜸"

아래 파일부터 확인하면 원인 분류가 빠릅니다:

- 출력 폴더의 `SkyrimDiagHelper.log` (기본: MO2 `overwrite\\SKSE\\Plugins\\Tullius Ctd Logs\\SkyrimDiagHelper.log`)
  - `DumpTool viewer launch failed ... win32_error=...` : 실행 실패(경로/파일 누락/권한)
  - `DumpTool viewer requested (stage=launch, ... run=...)` : 뷰어 실행을 시도했습니다. 다음 줄에 성공이나 실패가 나옵니다
  - `DumpTool viewer launch succeeded ...` 뒤에 `DumpTool viewer exited (stage=exit, ... exit_code=...)` : `exit_code`가 0이 아니면 뷰어가 오류로 꺼진 것입니다. 메모리 부족, 파일 누락, 구버전 혼합 때 생길 수 있습니다
  - `DumpTool viewer crashed while starting (dump=..., exit_code=0x..., elapsed_ms=...)` : 뷰어가 시작한 지 30초 안에 오류로 꺼졌습니다. 게임과 Helper가 먼저 끝난 뒤에도 런처가 남기는 줄이며, 이때 화면에도 안내 창이 뜹니다
- 뷰어 앱 폴더(`SKSE\\Plugins\\SkyrimDiagWinUI\\app\\`)의 `SkyrimDiagDumpToolWinUI_startup_error.log`, 런처 폴더(`SKSE\\Plugins\\SkyrimDiagWinUI\\`)의 `SkyrimDiagDumpToolWinUI_launcher_error.log` (있으면 내용 첨부)
- `v0.2.52+` 릴리즈의 WinUI 뷰어는 self-contained로 배포됩니다. 뷰어 시작 실패가 계속되면 기존 `SKSE\\Plugins\\SkyrimDiagWinUI\\` 폴더를 완전히 제거한 뒤 새 릴리즈 zip 전체를 다시 설치하고, MO2에서 파일 제공 모드를 확인하세요.
- `v0.2.53+`에서는 `SKSE\\Plugins\\SkyrimDiagWinUI\\SkyrimDiagDumpToolWinUI.exe`가 런처이고, 실제 앱/런타임 파일은 `SKSE\\Plugins\\SkyrimDiagWinUI\\app\\` 아래에 있습니다.
- `v0.2.49`~`v0.2.51`의 WinUI 뷰어는 Windows App Runtime 1.8을 별도로 요구했으며, Windows App Runtime 2.x 설치만으로는 이 요구사항이 해결되지 않을 수 있습니다.

## "MO2에서 CTD 후 덤프/리포트가 안 생기거나 뷰어가 안 뜸"

### 출력 폴더 자체가 없을 때

출력 폴더는 튕기지 않아도 게임을 켤 때마다 만들어집니다. `overwrite\SKSE\Plugins\Tullius Ctd Logs\`가 없으면 Helper가 켜지지 않았거나 다른 곳에 만들어진 것입니다. `문서\My Games\Skyrim Special Edition\SKSE\SkyrimDiag.log`를 열어 구분하세요.

- **로그가 없거나 날짜가 예전이면** 플러그인이 불러와지지 않았습니다. MO2에서 SKSE로 게임을 켰는지, 모드가 켜져 있는지, SKSE64와 Address Library가 게임 버전에 맞는지 확인하세요.
- **`helper started`가 있으면** 다른 곳에 만들어졌을 수 있습니다. MO2의 실행 파일 설정에서 "새 파일을 overwrite (*) 대신 모드 폴더에 생성"이 켜져 있으면 그 모드 폴더 안에 생깁니다. MO2를 쓰지 않으면 게임의 `Data\SKSE\Plugins\Tullius Ctd Logs\`입니다. 그 폴더에 쓸 수 없으면 `%LOCALAPPDATA%\SkyrimDiag\Tullius Ctd Logs\`에 만듭니다. `OutputDir`를 지정했다면 그 폴더를 보세요.
- **`failed to start helper`나 `helper path does not exist`가 있으면** 보안 프로그램이 `SkyrimDiagHelper.exe`를 막았거나 파일이 빠진 것입니다. ZIP 전체를 다시 설치하고 보안 프로그램의 차단 기록을 확인하세요.

### 폴더는 있는데 덤프나 리포트가 없을 때

MO2는 USVFS 가상 파일 시스템 안에서 스카이림을 실행합니다. 플러그인은 게임 프로세스에서 `SkyrimDiagHelper.exe`를 시작하므로, Helper도 보통 모드 파일의 가상 사본에서 실행됩니다. MO2 사용자 제보에 따르면, 모드로만 설치한 경우 게임 종료 뒤 Helper가 해야 할 작업이 조용히 실패할 수 있습니다. 새 덤프나 리포트가 없거나 뷰어가 열리지 않습니다([#4](https://github.com/servaltullius/Tullius_ctd_loger/issues/4)).

이 경우 먼저 출력 폴더(기본: `overwrite\SKSE\Plugins\Tullius Ctd Logs\`)의 `SkyrimDiagHelper.log`에 사고 이후 기록이 있는지 확인하세요(그 뒤에 게임을 다시 켰다면 사고 난 세션의 로그는 `SkyrimDiagHelper.previous.log`, 더 이전 세션은 `SkyrimDiagHelper.previous.2.log`부터 차례로 남습니다. 각 로그 첫 줄에 세션 시작 시각이 있습니다. Helper가 끝날 때, 그 세션에서 쓴 덤프마다 그 세션의 로그 사본이 `<덤프 이름>_HelperLog.txt`로 덤프 옆에 남습니다. 플러그인 로그 `문서\My Games\Skyrim Special Edition\SKSE\SkyrimDiag.log`도 같은 방식으로 이전 다섯 세션을 `SkyrimDiag.previous.log`부터 남깁니다). 로그가 사고 시점에서 끊겨 있다면, 파일을 실제 폴더에 배치해 사고 후 동작이 복구됐다는 제보가 있습니다.

1. 릴리즈 zip의 `SKSE\Plugins\` 내용 전체를 실제 게임 `Data\SKSE\Plugins\` 폴더에 복사합니다. `SkyrimDiag.dll`, `SkyrimDiag.ini`, `SkyrimDiagHelper.exe`, `SkyrimDiagHelper.ini`, `SkyrimDiagDumpToolCli.exe`, `data\` 폴더, `app\`을 포함한 `SkyrimDiagWinUI\` 폴더 전체입니다.
2. MO2에서 Tullius 모드를 비활성화합니다. MO2가 실제 파일 위에 모드 사본을 겹쳐 올리지 않고, 한 버전만 설치된 상태가 됩니다.
3. 실제 폴더의 `SkyrimDiagHelper.ini`에서 `OutputDir=`를 게임·MO2 폴더 밖의 절대경로(예: `C:\SkyrimDiag`)로 지정해 결과가 한곳에 쌓이게 합니다.
4. 업데이트할 때는 실제 사본 전체를 교체합니다. 기존 `SkyrimDiagWinUI` 폴더를 먼저 지우고, 다른 릴리즈의 파일을 섞지 마세요.

이는 사용자 제보로 확인된 우회 방법이며, Helper가 아직 이 상황을 자동으로 감지하지는 않습니다. 문제를 제보할 때는 `SkyrimDiagHelper.log`를 함께 첨부해 주세요.

## 성능 영향

**최소 신호 기록 + 필요 시 덤프 캡처** 구조로, 보통 체감 성능 저하는 크지 않습니다.

| 옵션 | 기본값 | 참고 |
|------|--------|------|
| `EnableResourceLog` | `1` | 리소스 후킹 (.nif/.hkx/.tri). 의심 시 가장 먼저 `0`으로 테스트. |
| `EnableAdaptiveResourceLogThrottle` | `1` | 대량 리소스 burst 시 샘플링으로 오버헤드 완화. |
| `ResourceLogThrottleHighWatermarkPerSec` | `1500` | 초당 이벤트 임계값. 초과 시 적응형 샘플링 시작. |
| `ResourceLogThrottleMaxSampleDivisor` | `8` | burst 상황 최대 샘플링 배수(값이 클수록 오버헤드↓, 세부 로그↓). |
| `EnablePerfHitchLog` | `1` | 메인 스레드 스톨 기록 (가벼움). |
| `EnableCloseRequestLog` | `1` | Alt+F4·창 닫기·종료 요청 기록. 그 직후(10초 안) 난 오류는 강제 종료 중 오류로 분류하고 CTD로 보고하지 않음(뷰어도 뜨지 않음). |
| `CrashHookMode` | `1` | **1 유지 권장.** 2 = 모든 예외 기록 (비권장). |
| `UnhandledCrashHoldMs` | `5000` | 진짜 크래시에서 Helper가 덤프를 쓰는 동안 크래시 난 스레드를 붙잡는 최대 시간(ms). `0` = 붙잡지 않음. |
| `AllowOnlineSymbols` | `0` | 로컬/오프라인 캐시 우선 분석. |

플러그인은 Helper가 사라지면 다시 실행합니다. Helper가 시작 후 1분 안에 종료되기를 반복하면(보안 프로그램이 `SkyrimDiagHelper.exe`를 끝내는 경우 등) 다섯 번 연속 실패한 뒤 더 실행하지 않고 `SkyrimDiag.log`(`문서\My Games\Skyrim Special Edition\SKSE\`)에 남깁니다. 이때는 게임을 다시 시작할 때까지 크래시·프리징을 캡처하지 못합니다.

게임이나 모드가 스스로 처리하는 예외에도 덤프를 쓰면 게임이 잠시 끊길 수 있습니다. 이를 줄이기 위해 기본 설정에서는 플러그인의 예외 필터와 2차 예외 기록 기능이 준비되면 접근 위반 같은 일부 예외는 **처음 발생할 때부터** 게임이 회복하는지 먼저 확인합니다. 메인 스레드가 계속 응답하면 덤프를 생략합니다. 플러그인이 예외가 처리되지 않았다고 알리거나 게임이 계속 멈춰 있으면 덤프를 시도합니다. 확인 도중 게임이 비정상 종료되면 덤프 없이 `SkyrimDiag_PostExitCrashEvidence_*.json`만 남을 수 있습니다.

첫 발생부터 회복을 확인하려면 두 설정 파일에서 아래 조건을 충족해야 합니다.

- `SkyrimDiag.ini`에서 `CrashHookMode=1`, `UnhandledCrashHoldMs`는 2000ms 이상, `HeartbeatIntervalMs`는 500ms 이하로 설정합니다.
- `SkyrimDiagHelper.ini`에서 `CheckRecoveryBeforeCrashDump=1`, `PreserveFilteredCrashDumps=0`으로 설정합니다.

조건이 맞지 않거나 스택 오버플로·힙 손상처럼 이 확인에서 제외되는 예외가 처음 발생하면 보통 덤프를 먼저 씁니다. `CheckRecoveryBeforeCrashDump=0`이면 2차 예외가 들어와도 회복 확인을 중단하지 않습니다. 이 설정과 별개로 한 세션에서 같은 명령 주소의 같은 예외를 게임이 두 번 처리한 경우에는 다음부터 회복을 먼저 확인합니다.

Helper 진단 옵션 (`SkyrimDiagHelper.ini`):

| 옵션 | 기본값 | 참고 |
|------|--------|------|
| `EnableCompatibilityPreflight` | `1` | 시작 시 `SkyrimDiag_Preflight.json` 생성(호환성 사전 점검). |
| `EnableWerDumpFallbackHint` | `1` | 크래시의 덤프를 쓰지 못했거나, 기록된 크래시 없이 게임이 0이 아닌 종료 코드로 끝나면 `SkyrimDiag_WER_LocalDumps_Hint.txt`(WER LocalDumps를 켜는 방법) 생성. 멈췄거나 종료 중이던 게임을 끈 것으로 보이면 제외. |
| `DumpAllModuleCode` | `0` | `DumpMode=1` 덤프는 게임 EXE의 코드는 전부, 다른 모듈은 스레드 스택이 가리키는 코드만 담습니다(큰 모드팩에서 덤프 하나에 약 50\~100MB로 추정). `1`이면 v0.2.71까지처럼 모든 모듈의 코드와, 크래시 덤프에는 모든 모듈의 헤더·리소스까지 담습니다(0.5\~0.9GB). 덤프만 보는 역공학 도구용입니다. |

## 덤프 보관 / 디스크 정리

`SkyrimDiagHelper.ini`에서 자동 정리:
- `MaxCrashDumps`, `MaxHangDumps`, `MaxManualDumps`, `MaxEtwTraces` (0 = 무제한)
- `MaxForcedCloseCrashDumps` (기본 3, 0 = 무제한): 게임을 닫는 중(Alt+F4, 종료 메뉴)에 난 오류의 크래시 덤프는 `MaxCrashDumps`와 따로 셉니다. 종료할 때마다 오류가 나도 진짜 크래시 덤프가 밀려나지 않습니다
- `MaxSecondFaultDumps`(기본 3, 범위 0~20)는 2차 예외를 몇 건까지 보관할지 정합니다. 보조 덤프와 해당 JSON 기록을 합쳐 한 건으로 세고, 덤프 없이 기록만 남은 경우도 한 건으로 셉니다. **0으로 설정하면 새 보조 덤프를 쓰지 않고 자동 정리 때 기존 보조 덤프도 지웁니다.** 덤프 없는 기록은 최대 세 건까지 보관합니다.
- `MaxTotalDumpGB`(기본 5, 0 = 무제한)는 관리하는 덤프의 총 크기 한도입니다. 한도를 넘으면 보조 덤프부터 지웁니다. 크래시·프리징·수동 캡처 중 가장 최근 캡처와 하루가 지나지 않은 종류별 최신 캡처는 남깁니다. `DumpAllModuleCode=1`이면 큰 모드팩에서 덤프 하나가 0.5~0.9GB이고, `DumpMode=2`나 크래시 재캡처를 쓰면 몇 GB가 될 수 있습니다.
- `MaxHelperLogBytes`, `MaxHelperLogFiles` (로그 로테이션), `MaxHelperSessionLogs` (이전 세션 로그 보관 개수, 기본 20)
- 정리 대상은 로거가 쓰는 정확한 이름의 덤프와 부가 파일입니다. 초 단위 덤프와 같은 초에 생성된 밀리초 단위 덤프를 구분합니다. 개인 메모에는 `_my_notes.txt`처럼 별도 이름을 사용하세요.
- 덤프가 사라진 뒤 하루 이상 지난 `.skydiag-analysis/`의 분석 사본과 `.skydiag-locks/`의 빈 잠금 파일을 정리합니다. 크기가 같은 덤프가 남아 있으면 분석 사본도 남습니다. `.skydiag-triage/`의 검토 상태와 캐시에 따로 넣어 둔 파일은 보존합니다.

## 이슈 제보

자세한 가이드: [`docs/BETA_TESTING.md`](BETA_TESTING.md)

**최소 첨부 파일:**
- `.dmp` 파일
- `*_SkyrimDiagReport.txt`, `*_SkyrimDiagSummary.json`
- `SkyrimDiag_Incident_*.json`
- (있다면) `*_SkyrimDiagNativeException.log`, `*_SkyrimDiagBlackbox.jsonl`, `SkyrimDiag_WCT_*.json`, ETL 트레이스
- (있다면) CrashLogger `crash-*.log` / `threaddump-*.log`

출력 폴더의 모든 파일을 첨부할 필요는 없습니다. 먼저 같은 사고 시각의 파일들을 고르고, Blackbox·WCT·ETL·외부 CrashLogger 로그는 실제로 존재하고 해당 사고와 관련 있을 때만 추가하세요.

> **개인정보 주의:** 덤프와 외부 로그에는 PC 경로(유저명 등)가 포함될 수 있습니다. 공개 업로드 전 확인/마스킹을 권장합니다.

## 개발 / 기여

[`docs/DEVELOPMENT.md`](DEVELOPMENT.md) 참고.
