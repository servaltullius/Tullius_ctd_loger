# ADR-0009: Main-Thread Wait Classification and Game State for Freezes

## Status
Accepted

## Context
2026-10-09에 사용자의 실사고 프리징 덤프 5개를 다시 분석했습니다. 다섯 건 모두 결론이 약하거나
틀렸습니다.

- 4건은 메인 스레드가 `ntdll!NtDelayExecution ← KERNELBASE!SleepEx ← SkyrimSE.exe+0xe46e21`,
  즉 렌더 패스 도중 게임 엔진 안에서 Sleep으로 대기 중이었습니다. EngineFixes, CommunityShaders,
  FSMP는 그 아래 호출 경로에 있었을 뿐인데, 리포트는 깊은 프레임 하나(점수 1)를 근거로
  CommunityShaders를 실행 우선 후보이자 다음 조치로 올렸습니다.
- 1건은 메인 스레드가 NVIDIA 드라이버(`nvwgf2umx.dll`) 안의 `WaitForSingleObjectEx`에서
  기다리고 있었고, 스택은 드라이버에서 끊겼습니다. 리포트는 포인터 스캔으로 FSMP를 지목했습니다.
- 화면용 스택은 첫 플러그인 프레임 두 개 앞에서 시작해서, 메인 스레드가 무엇을 기다리는지 보여 주는
  맨 위 프레임이 잘렸습니다.
- 블랙박스에는 콘솔이 열려 있었다는 것(3건), 일시정지 메뉴를 연 채 84분 공백이 있었다는 것(1건)이
  기록돼 있었지만 결론에는 쓰이지 않았고, 84분 공백은 `max=5057699ms`로만 나왔습니다.
- 처음에는 엔진 대기를 스핀락으로 짐작해 메인 스레드 레지스터와 스택 근처에서 `{소유 스레드 ID,
  잠금 횟수}` 모양의 포인터를 찾았지만 4건 모두 없었습니다. 덤프에 들어 있던 실행 코드를 읽어 보니
  `SkyrimSE.exe+0xe46e21`은 스핀락이 아니라 `ID3D11DeviceContext::End`(vtable +0xE0) 뒤에
  `GetData`(vtable +0xE8)를 부르고, 결과가 없으면 `Sleep(1)`을 반복하는 루프였습니다. 즉 네 건 모두
  엔진이 **GPU 작업이 끝나기를 기다린** 것이고, 다섯 건 전부가 GPU 쪽 대기였습니다. 디스크의
  SkyrimSE.exe는 Steam DRM으로 코드가 암호화돼 있어 이 확인은 덤프 메모리로만 할 수 있습니다.

## Decision

1. 프리징 캡처에서 modal 대화상자가 아니면, modal 판정과 같은 메인 스레드 프레임(맨 위부터,
   시스템 DLL은 심볼 이름 포함)으로 메인 스레드가 무엇을 하고 있었는지 분류한다
   (`ClassifyMainThreadWait`).
   - `engine_wait`: 맨 위 시스템 프레임에 Sleep 계열이나 동기화 대기 API가 있고, 그것을 부른
     첫 비시스템 프레임이 게임 EXE. Sleep 대기이고, 게임 EXE 프레임의 호출 직전 코드(덤프 메모리에서만
     읽은 0x60바이트)가 "vtable +0xE8 간접 호출(`call [reg+0E8h]`, `GetData`)과 바로 뒤의 결과 검사
     (`test eax,eax` 또는 `cmp eax,1`), 그리고 Sleep 호출로 끝남" 모양이면
     `engine_wait_detail = gpu_query_poll`(GPU 쿼리 결과 대기)로 구체화한다. 주소가 아니라
     코드 모양으로 판별하므로 게임 버전에 묶이지 않고, 덤프에 코드가 없으면 그냥 `engine_wait`로 남는다.
   - `plugin_wait`: 같은 대기를 플러그인 DLL이 불렀다.
   - `graphics_driver_wait`: 대기 위쪽에 그래픽 드라이버 UMD(NVIDIA/AMD/Intel)나 D3D/DXGI가 있다.
     드라이버는 DriverStore 경로라 시스템처럼 보일 수 있어 이름으로 판별한다.
   - `running`: 맨 위에 대기 API가 없다(코드를 실행 중). 그래픽 드라이버 안이면
     `graphics_driver_running`(2026-12-22 보완).
   - `unknown`: 맨 위 시스템 프레임에 가까운 이름이 없거나 호출자에 닿지 못했다.
2. `engine_wait`와 `graphics_driver_wait`는 스택 아래쪽 플러그인이 일으킨 대기가 아니므로
   ("방관자 대기"), modal 대화상자와 같은 원칙으로 다룬다.
   - suspect가 메인 스레드 스택에서 나왔을 때만(교착이 있으면 스택 분석이 교착에 묶인 스레드를 고른다, ADR-0054)
     스택 기반 후보 신호를 만들지 않고, 스택 suspect는 `Low`로 낮추며 호출 경로라고 표시한다.
   - 스레드 그룹 합의, 반복 이력, first-chance 신호는 그대로 쓴다.
   - 요약 문장은 어디서 기다렸는지와 스택 아래쪽 플러그인(호출 경로)을 말하고, 신뢰도는 `Low`.
   - `[Main thread]` / `[메인 스레드]` 안내를 프리징 체크리스트에 넣고, `NextAction`은 modal
     대화상자와 같은 우선순위로 이 안내를 고른다. 데드락, 동기화 정지, 로더 stall로 판정됐거나
     스레드 그룹 합의가 있으면 이 안내를 넣지 않는다(그 판정이 먼저이고, 대기는 근거 항목으로
     남는다).
   - 드라이버 대기와 GPU 쿼리 대기(`IsGpuWait`)는 같은 GPU 쪽 안내(드라이버, 그래픽 인젝터·업스케일러,
     비디오 메모리)를 쓰고, 감지된 그래픽 인젝터(ENB, ReShade, DXVK)를 적는다.
3. 대기 분류가 프리징 상태 id를 직접 바꾸지는 않는다. 다만 스택 후보가 빠지므로 같은 덤프가
   `freeze_candidate` 대신 `freeze_ambiguous`가 될 수 있다. 대기 분류는 첫 번째
   `primary_reasons`로 들어가고, 데드락, 동기화 정지, 로더 stall에서는 그 판정의 이유 뒤에
   붙는다. modal 대화상자는 대기 분류를 쓰지 않는다.
4. 프리징 캡처의 메인 스레드 스택은 0번 프레임부터 16개를 보여 준다. 크래시 스택과 crash bucket
   키는 그대로다.
5. 블랙박스에서 캡처 시점의 게임 상태를 만든다.
   - 열려 있던 게임 메뉴: MenuOpen/MenuClose를 재생해 끝까지 열린 바닐라 메뉴(Console,
     TweenMenu, InventoryMenu 등)만 남긴다. HUD 위젯과 커서 같은 오버레이는 제외한다.
   - 마지막 로딩이 끝난 뒤 지난 시간.
   - 5분 이상의 PerfHitch 공백은 PC 절전이나 최소화로 보고, 언제 끝났는지와 함께 기록한다.
   - 시간은 메인 스레드의 마지막 하트비트(프리징이 시작된 때)까지 잰다. 조용히 플레이하면
     블랙박스 이벤트가 쌓이지 않아, 마지막 이벤트를 기준으로 하면 시간이 0에 가깝게 나온다.
     하트비트가 없으면 마지막 이벤트를 쓴다.
   - 프리징 요약 문장(modal 제외), "캡처 당시 게임 상태" 근거 항목, 콘솔과 긴 공백에 대한
     `[Context]` / `[상황]` 안내에 쓴다. 히치 통계는 그대로 두되 최댓값에 긴 공백이 포함됐다고 적는다.

6. 프리징의 버킷 키는 메인 스레드 대기로 정한다(`HANG1-<hash>`). modal 대화상자는 호출 모듈과
   Address Library 오류 종류, `engine_wait`·`graphics_driver_wait`·`plugin_wait`는 대기 종류,
   `engine_wait_detail`, 대기 모듈, 대기 API로 해시한다. 같은 프리징이라도 대기 아래 스택(그때
   호출 경로에 있던 플러그인, 스택 분석이 내려간 깊이)은 캡처마다 달라, 스택 키로는 실사고 GPU 대기
   4건이 모두 다른 버킷이었다. `running`, `unknown`과 크래시는 기존 스택 키(`CTD3-`)를 쓴다.
   대기가 방관자 대기이거나 modal 대화상자이면, 스택 suspect를 이력의 후보 키로 기록하지 않는다.
   기록하면 같은 프리징이 반복될 때마다 버킷 반복 신호가 그 플러그인을 다시 후보로 올린다.

## Output Contract

- 요약 JSON `freeze_analysis.main_thread_wait`: `kind`, `wait_class`(`sleep`/`sync`),
  `engine_wait_detail`(`gpu_query_poll`/빈 문자열), `wait_api`, `waiting_module`, `waiting_mod_name`,
  `path_modules`
- 요약 JSON `freeze_analysis.game_state`: `open_menus`, `seconds_since_load_end`(-1 = 기록 없음),
  `pause_gap_seconds`, `pause_gap_ended_seconds_before`
- 리포트 `FreezeAnalysis` 아래 `main_thread_wait ...`, `game_state ...` 줄
- `crash_bucket_key`: 대기로 분류된 프리징은 `HANG1-` 접두사. 이전 이력의 `CTD3-` 키와는 합쳐지지 않는다.

## Consequences

### Positive

- 실사고 프리징 5건 모두에서 근거 없이 지목하던 모듈(CommunityShaders, FSMP)이 빠지고, 다섯 건 모두
  GPU를 기다렸다는 결론(엔진의 쿼리 대기 4건, 드라이버 대기 1건)과 당시 상황(콘솔, 84분 공백)이 나온다.

### Limitations

- GPU 쿼리 대기라는 것까지만 알려 주고, GPU가 왜 끝내지 못했는지(어느 셰이더나 그리기 작업인지)는
  덤프로 알 수 없다.
- 쿼리 대기가 아닌 엔진 대기(다른 Sleep 루프, 동기화 대기)는 여전히 "무엇을 기다렸는지 모름"이다.
- 블랙박스 링 버퍼보다 먼저 열린 메뉴는 보이지 않는다.
- 시스템 DLL 심볼과 unwind 정보는 같은 버전의 로컬 이미지에 기대므로, 다른 PC나 Windows 업데이트
  뒤에 이전 덤프를 분석하면 스택이 ntdll에서 끊겨 `unknown`이 된다(2026-10-11 업데이트 뒤 실사고
  프리징 5건 모두 그랬다). 캡처 직후의 분석은 같은 DLL이라 영향이 없다. 이후의 덤프는 ADR-0011로 시스템 DLL 데이터를 담는다.
- 게임 EXE가 플러그인이 쥔 SRW 잠금이나 critical section에서 기다려도 `engine_wait`로 분류된다.
  WCT는 SRW 잠금을 보지 못하므로, 스레드 그룹 합의가 없으면 그 플러그인의 스택 후보가 빠진다.
- ENB의 `d3d11.dll`, ReShade의 `dxgi.dll` 같은 게임 폴더의 프록시 DLL은 그래픽 런타임으로 보지
  않는다. 프록시 자체 코드에서 기다리면 그 DLL의 대기(`plugin_wait`)로 나온다. 처음에는 이름만 보고
  "그래픽 드라이버 안에서 대기"로 분류했다.

## Addendum (2026-10-12): the game thread the main thread waits for

원인을 미리 아는 프리징을 실게임에서 일으킨 시험(`tools/crash_tester`)에서 빈틈이 드러났습니다. 1.6.1170에서 하트비트를 기록하는 스레드(창·렌더를 맡는 첫 스레드)는 SKSE `AddTask` 작업을 직접 돌리지 않습니다. 그 작업은 게임의 작업 스레드(`BSJobs::JobThread`)에서 돌고, 첫 스레드는 매 프레임 엔진 안의 `WaitForSingleObjectEx`로 그 작업이 끝나기를 기다립니다. 그래서 플러그인 task가 멈추면 메인 스레드는 "엔진 안에서 대기"로만 보였습니다. 리포트는 메인 스레드 경로의 hdtsmp64.dll(FSMP)만 언급했고, 원인이 다른 두 프리징이 같은 `HANG1-` 버킷으로 묶였습니다.

1. 메인 스레드가 엔진 안에서 동기화 객체를 기다릴 때(`engine_wait`, `wait_class=sync`), 덤프의 ThreadInfoList에서 시작 주소가 게임 EXE 안에 있는 스레드(게임이 만든 스레드)의 스택 위쪽 12프레임을 같은 심볼 세션에서 푼다.
2. 그중 플러그인 코드가 있는 스레드를 찾는다. Windows, 게임, SKSE 런타임, 그래픽 스택, 알려진 훅 프레임워크, SkyrimDiag 자신은 플러그인 코드로 치지 않는다.
   - 순서: 플러그인이 직접 대기·Sleep을 부른 스레드(`waiting_in_plugin`), 플러그인이 부른 엔진 코드가 맨 위인 스레드(`engine_call_from_plugin`), 플러그인 코드가 맨 위인 스레드(`running_in_plugin`). 같으면 플러그인 프레임이 얕은 쪽.
   - 제외: 스레드 시작 → 게임 스레드 함수(3프레임 이하) → 플러그인 → 동기화 대기 모양. 플러그인이 게임 스레드의 루프를 차지하고 일거리를 기다리는 평소 상태다(Hitch Hunter가 시험의 모든 캡처에서 이 모양이었다).
3. 찾으면 `main_thread_wait.blocked_*`에 기록하고:
   - 그 플러그인을 후보 맨 앞에 둔다(신뢰도 중간). 메인 스레드 경로의 모듈은 그대로 낮춘다.
   - 결론 문장, `[메인 스레드]` 다음 조치, 근거 항목, 리포트 `main_thread_wait` 줄, 요약 JSON `blocked_thread`에 적는다.
   - 버킷 키에 플러그인과 상태를 넣어(`|blocked=…|state=…`) 원인이 다른 프리징을 나눈다.
   - 이력 후보로 그 플러그인만 기록한다.

보완(2026-10-14, v0.2.66-rc2):
   - 3의 "후보 맨 앞"은 suspect 순서에만 반영돼 있었습니다. 메인 스레드가 엔진에서 대기하면 스택 후보 신호를 통째로 건너뛰므로 행동 우선 후보가 비고 프리징 판정이 `freeze_ambiguous`였습니다. 이제 그 플러그인 하나만 `actionable_stack` 신호로 넣습니다.
   - 2의 제외 규칙은 스레드 시작까지 풀려야 성립했습니다. 모드를 업데이트한 뒤 예전 덤프를 다시 분석하면 그 플러그인의 해제 정보가 없어 스택이 플러그인 프레임에서 끊기고, Hitch Hunter의 대기 루프가 더 얕은 플러그인 프레임으로 CrashTester를 이겼습니다(v0.2.65·rc1로 다시 분석한 시험 프리징 5건 모두). 이제 동기화 대기 위에 플러그인이 있고 그 아래가 스레드 시작 전에 끊기면(게임 프레임 3개 이하만 보임) 대기 루프와 구별할 수 없으므로 같은 것으로 봅니다. 캡처 직후 분석은 같은 DLL로 끝까지 풀리므로 영향이 없습니다.

한계: 메인 스레드가 정확히 어느 스레드를 기다렸는지(대기 객체의 주인)는 덤프로 알 수 없어, "그 시각 플러그인 코드 안에 있던 게임 스레드"로 추정한다. 보관 중인 실사고 프리징은 GPU 대기이거나 Windows 업데이트 뒤 스택을 풀 수 없어 이 판정이 걸리지 않았으므로, 실사고에서의 오탐 여부는 아직 검증되지 않았다.

## Addendum (2026-11-30): WCT로 계속 실행 중인 대기 스레드는 같은 작업 풀을 보고 낮춘다

PR #368(2026-11-29)이 이 ADR의 대기 스레드 판정에 규칙을 하나 더했지만 ADR에는 적지 않았습니다. 그 규칙과 2026-11-30에 고친 범위를 여기 적습니다.

- #368의 규칙: 두 번의 WCT 관측에서 모두 Running이고 contextSwitches가 늘어난 게임 스레드(`ThreadTopFrames::wct_actively_running`)는, WCT가 잠금 주인으로 확인한 스레드가 아니면 `running_in_plugin`으로 두고 신뢰도를 낮춤으로 내렸습니다. 빠른 답에는 "진행 중이던 일반 작업일 수 있다"는 문구가 붙습니다. 실제로 멈춘(Blocked) 스레드가 함께 있으면 그 스레드를 앞에 둡니다.
- 실덤프에서 드러난 문제: 보관 덤프 74개를 v0.2.81-rc2와 rc6으로 비교하니 프리징 3건이 중간에서 낮음으로 내려갔습니다. 덤프와 WCT 원본을 확인한 결과는 다음과 같습니다.
  - `SkyrimDiag_Hang_20261123_150742_788`, `SkyrimDiag_Hang_20261127_191407_925`(DtryKeyUtil.dll): 후보 스레드는 엔진 작업 스레드(`JobListManager::ServingThread`)였고, 같은 시작 주소를 가진 13개 스레드 중 두 관측 모두 Running인 것은 이 스레드 하나뿐이었습니다. 나머지 12개는 Blocked였고 contextSwitches 변화가 0이었습니다. 스택은 DtryKeyUtil → spdlog 파일 싱크 → `fwrite`/`fflush` → `NtWriteFile`이었고, 커널 CPU 시간이 같은 풀의 다른 스레드보다 10배 이상 길었습니다. 19:14 덤프에는 덤프 1초 전(하트비트가 멈춘 지 약 11초 뒤) 시각의 DtryKeyUtil 로그 줄이 스택에 남아 있었습니다. 메인 스레드가 엔진 작업 완료를 기다리는 동안 실제로 일하던 작업은 그 하나였으므로, 이 경우 "계속 실행 중"은 일반 작업이 아니라 기다림의 대상이 아직 끝나지 않았다는 뜻입니다.
  - `SkyrimDiag_Hang_20261123_170707_655`(ProjectCombatEventFixes.dll): 같은 풀에서 다른 스레드(액터 업데이트 작업, 엔진 코드)도 두 관측 모두 Running이었습니다. 메인 스레드가 어느 쪽을 기다렸는지 가를 수 없으므로 낮춤이 맞습니다.
- 결정:
  - 상태는 WCT가 본 그대로 둡니다. 두 관측 모두 실행 중이면 스택 위쪽 모양(시스템 호출 등)과 관계없이 `running_in_plugin`입니다.
  - 낮춤(신뢰도 낮음, 후보 순서 뒤로)은 후보와 같은 시작 주소(같은 스레드 풀)를 가진 다른 게임 스레드도 WCT로 계속 실행 중일 때만 적용합니다(`ThreadTopFrames::wct_pool_peer_running`). 풀 동료는 스택을 푼 스레드만이 아니라 시작 주소가 게임 EXE 안인 모든 스레드에서 찾습니다. 후보가 풀에서 혼자 실행 중이면 2026-10-12 규칙대로 중간입니다. 시작 주소를 모르면(0) 동료가 없는 것으로 봅니다.
  - 순위가 같으면 WCT가 실행 중으로 보지 않은(멈춘) 스레드를 앞에 둡니다.
  - WCT 잠금 주인이 있을 때는 이전처럼 이 판정을 하지 않습니다.
  - 그래서 위 DtryKeyUtil 2건은 `running_in_plugin`, 중간이 되고, 버킷 키의 상태도 `running_in_plugin` 그대로입니다. #368 전(v0.2.81-rc2까지)에는 상태가 `waiting_in_plugin`이었으므로, 그 버전이 분석한 같은 프리징과는 버킷 키가 다릅니다.
  - 낮췄을 때의 결론·근거·권장 조치·빠른 답 문구는 같은 작업 풀의 다른 스레드도 실행 중이었다는 것을 함께 말합니다.
- 한계: 같은 시작 주소를 같은 작업 풀로 보는 것은 1.6.1170의 `JobListManager::ServingThread`(13개)에서 확인한 것입니다. 여러 종류의 스레드가 한 진입 함수로 시작하는 실행 파일이라면 동료가 넓게 잡혀 예전처럼 낮춤 쪽으로 기웁니다. WCT 두 관측 사이에 문맥 전환이 없던 동료(선점 없이 도는 스레드)는 실행 중으로 잡히지 않습니다. 메인 스레드가 기다린 객체의 주인은 여전히 덤프로 알 수 없습니다(WCT는 메인 스레드를 Blocked로만 보이고 대기 체인을 잇지 못합니다). 풀에서 혼자 실행 중이라는 것은 정황이고, 그 작업을 늦춘 진짜 원인(플러그인 자신인지, 그 플러그인에 이벤트를 몰아 보낸 다른 모드인지)은 알려 주지 않습니다. 위 DtryKeyUtil 2건의 진짜 원인은 확정하지 못했습니다.

## 보완 (2026-12-06) 훅 프레임워크 코드에서 시작된 메인 스레드 대기

프리징 덤프의 스택 워크에서 게임 메인 스레드가 알려진 훅 프레임워크의 코드에서 시작된 동기화 대기(`plugin_wait`, `sync`)에 머물렀다면, 일반 프리징 분기의 첫 후보는 그 모듈이다. 이 모드가 시작한 무거운 작업을 기다렸는지, 다른 스레드를 기다렸는지는 덤프만으로 알 수 없어 가능성은 중간으로 둔다. 오류 창, 교착, 로딩 정지, 잠금 소유자 등 더 구체적인 판정을 먼저 적용한다. 크래시 성격이 있는 캡처, Sleep 계열 대기, 포인터 스캔, 수동 훅(SKSE 런타임, Crash Logger, usvfs)에는 기존 규칙을 적용한다. 첫 행동 우선 후보가 대기 모듈과 같은 `main_thread_waiter`일 때만, 프리징 판정의 이유에 해당 모듈의 코드에서 대기가 시작됐다는 새 문구를 쓴다.

2026-12-06 12:07 덤프는 마지막 하트비트로부터 11.7초 뒤에 찍혔다. 게임 메인 스레드는 Community Shaders의 `ShaderCache::Reload`에서 시작된 `compilationPool.wait()` 안에 있었다. 스택에는 이 모듈과 Windows 조건 변수 대기 API 사이에 `msvcp140!Cnd_wait`가 있었다. 당시 실행 중이던 셰이더 컴파일 스레드 5개의 스택에 `CommunityShaders.dll`과 `D3DCOMPILER_47.dll`이 함께 있었다. SmoothCam, Faster Shadows, Beam Walking은 메인 스레드에서 그보다 바깥의 Present 호출 경로에 있었다.

v0.2.83-rc1과 덤프 95개를 한국어·영어로 비교했다. 두 언어 모두 이 덤프에서만 판정이 바뀌었다. 빠른 답과 이력 1위는 SmoothCam(낮음)에서 Community Shaders(중간)로 바뀌고, 행동 우선 후보에서는 Community Shaders 뒤에 기존 세 모듈이 참고 단서로 남는다.

메인 스레드 대기 정보에는 대기 모듈의 경로가 없다. 게임 폴더의 DirectX 프록시(`d3d11.dll`, `dxgi.dll` 등 ENB가 설치하는 파일)가 상위 스택 후보에서 빠지면 시스템 DLL과 구분할 경로가 없어 기존 판정을 유지한다.

## 보완 (2026-12-19) 반복 프리징 집계

기존 `HANG1-`은 후보 이력 대조에 사용한다. 플레이어에게 보여 주는 반복 횟수는 최종 진단 뒤 별도로 계산한다. `FRZ1-`은 게임 버전, 프리징과 로딩 구분, 최종 상태와 기존 버킷을 포함한다. 일반 대기는 메인 스레드에서 실제로 기다린 모듈의 복귀 위치(RVA)까지 일치해야 한다. 보유자를 구분할 수 있는 잠금 대기는 소유 스레드의 기존 키를 쓴다. 확인된 잠금 순환은 인접 잠금의 위치와 요청·보유 방식까지 비교한다. 주소나 스레드 번호는 그룹 키에 들어가지 않는다.

- 이력 파일 버전 3의 선택 필드 `freeze_group_key`와 `freeze_episode_key`를 사용한다. 에피소드 키는 세션 시작과 마지막 하트비트 카운터를 조합한다. 검증된 사고 ID 또는 에피소드가 이어진 기록은 한 번만 센다. 현재 덤프의 복사본, 미래 기록, 시각·식별자가 없는 기록과 수동 캡처는 제외한다. 이전 분석기 기록은 새로 분석한 뒤부터 참여한다.
- 오류 창 대기는 호출자 외에 창 제목, 본문, 창에 표시된 DLL을 정규화해 키에 반영한다. 세 정보가 모두 없으면 집계를 보류한다. 이력에 창 원문은 추가하지 않는다.
- 자동 프리징의 사고 ID는 매니페스트의 종류, 덤프 파일명, PID와 시각이 일치하고 ID가 `hang_<시각>_pid<PID>` 형식으로 재구성될 때만 신뢰한다. 하트비트가 없어도 동일 사고의 덤프는 한 번만 센다.
- 요약의 `freeze_analysis.recurrence`에 현재 캡처 시각 `capture_unix`와 이전 기록의 지문 `history_fingerprint`를 저장한다. WinUI는 이력 최대 100건에서 같은 그룹의 이전 기록을 다시 대조한다. 더 늦은 덤프를 먼저 분석했거나 오래된 기록이 밀려난 경우 해당 리포트를 다시 열면 재분석한다. 현재 덤프와 미래 기록은 지문에 포함하지 않는다.
- `freeze_analysis.recurrence`에는 그룹 키, 일치 근거(`mechanism` 또는 `wait_site`), 현재 포함 횟수, 첫 시각과 직전 시각(Unix 초)이 들어간다. 근거가 부족하면 값은 null이다. WinUI는 새 필드가 없던 리포트에서만 기존 이력 수를 대신 표시한다. 반복 자체로 모드의 원인 가능성을 올리지 않는다. 대기 양상만 같으면 배지와 단서에도 원인이 다를 수 있다고 적는다. 반복과 종료 시점 설명은 `quick_answer.context_note`로 분리해 의심 모드와 가능성 등급 뒤에 표시한다.

- 반복 집계 대상이지만 이력 잠금·읽기·저장에 실패한 경우 `history_pending`을 남긴다. 저장되지 않은 이력의 지문과 횟수는 표시하지 않는다. 뷰어는 파일이 잠겼거나 읽기 전용인 동안에는 기다리고, 파일에 다시 접근할 수 있을 때 리포트를 열면 재분석한다. 지원하지 않는 이력 형식은 덮어쓰지 않는다.

## 보완 (2026-12-22) 그래픽 드라이버 안에서 실행 중인 메인 스레드

2026-12-22 07:27\~07:28에 한 게임에서 프리징 덤프 세 개가 나왔다. 세 번 모두 메인 스레드는 Community Shaders의 `LensFlare::Draw`가 부른 NVIDIA 드라이버 호출 안에 있었다(세 덤프의 스택 메모리에서 복귀 주소가 같은 자리에 같은 값으로 남아 있음을 확인). 첫 덤프는 드라이버 안에서 `WaitForSingleObjectEx`로 대기 중이어서 `graphics_driver_wait`였고 그래픽 드라이버를 지목했다. 나머지 둘은 같은 드라이버 함수의 0x22바이트 뒤로 돌아가는 호출에서 코드를 실행 중이어서 `running`이었다. `running`은 방관자 대기가 아니므로, 빠른 답이 28번 프레임에 한 번 나온 `BerserkerFrenzyInput.dll`을 의심 모드로 지목했다. 위에 있던 Community Shaders와 SkyrimUpscaler, Engine Fixes는 훅 프레임워크라 후보에서 빠졌다.

세 번의 멈춤 사이에는 하트비트가 다시 움직였으므로 한 호출이 계속 멈춰 있던 것은 아니다. 같은 곳에서 부른 드라이버 호출이 캡처 시점에 따라 대기로도 실행으로도 보인 것이다. 그래서 다음과 같이 정한다.

- `graphics_driver_running`을 더한다. 맨 위에 대기 API가 없고 그래픽 드라이버나 D3D/DXGI 안에서 코드를 실행 중이던 경우다. 후보와 안내는 `graphics_driver_wait`와 똑같이 다룬다(`IsInGraphicsDriver`, `IsBystanderWait`). GPU를 기다린 것은 아니므로 `IsGpuWait`에는 넣지 않는다. 그래서 멈출 무렵의 화면 설정 변경(ADR-0042)은 전처럼 낮음이다. 신뢰도는 낮음이고, 문구는 대기가 아니라 실행 중이었다고 적는다.
- 플러그인이 그래픽 호출을 직접 했다면 지금처럼 `running`으로 두고 그 플러그인을 후보로 남긴다. 그 플러그인이 호출을 끝없이 반복했을 수 있다. 게임, SKSE 런타임, 훅 프레임워크가 부른 경우와 스택이 드라이버에서 끊긴 경우는 `graphics_driver_running`이다. 게임 폴더의 DirectX 프록시(ENB, ReShade, DXVK)는 모든 호출을 감싸므로 건너뛰고 그 아래 호출자를 본다.
- 이 판정에는 수집한 메인 스레드 스택 전체(최대 64프레임)를 쓴다. 전에는 앞의 40프레임만 봐서, 드라이버 프레임이 40개를 넘으면 호출한 플러그인을 찾지 못했다.
- 버킷 키는 `running`과 같은 스택 키(`CTD3-`)를 쓴다. 이전 버전이 남긴 이력과 이어지고, 드라이버 안의 서로 다른 작업이 한 버킷으로 합쳐지지 않는다. 그래서 반복 횟수는 이전처럼 세지 않는다.
- 요약 JSON `freeze_analysis.main_thread_wait.kind`에 `graphics_driver_running`이 새로 나올 수 있다.

한계: 드라이버가 왜 오래 걸렸는지(셰이더 준비, 비디오 메모리, 드라이버 오류)는 덤프로 알 수 없다. 드라이버 호출을 부른 그래픽 모드가 원인일 수도 있어, 안내는 드라이버와 그래픽 모드를 함께 점검하게 한다. 위 두 덤프에서 `BerserkerFrenzyInput.dll`이 무관하다는 것은 증명하지 못했다. 호출 경로에 있었다는 것 말고는 근거가 없다.

검증: v0.2.85와 보관 덤프 121개(프리징 38개)를 한국어·영어로 비교했다. 위 두 덤프만 바뀌어 첫 덤프와 같은 그래픽 드라이버(낮음)를 지목하고, 나머지 119개의 결과는 그대로다. 호출자별 판정은 `skydiag_main_thread_wait_tests`가, 결론·근거·다음 조치·이력은 `skydiag_freeze_context_report_tests`가 확인한다. 플러그인이 그래픽 호출을 직접 한 프리징은 실사고 덤프가 없다. 대신 `skydiag_graphics_driver_hang_e2e_tests`가 드라이버 이름의 DLL을 부르는 플러그인으로 실제 프로세스를 멈추고, 그 덤프를 분석해 확인한다(드라이버 프레임 39, 40, 50개와 스택이 드라이버 안에서 끊긴 경우).

## Verification

- `skydiag_main_thread_wait_tests`(Linux): 실사고 덤프의 실제 코드 바이트로 GPU 쿼리 대기 판별과 그 변형, 실사고 모양의 엔진 대기, 짧은 드라이버 스택,
  플러그인 대기, 실행 중, 판별 불가, WCT로 계속 실행 중인 대기 스레드의 낮춤이 같은 풀의 동료가 실행 중일 때만 걸리는지(2026-11-30).
- `skydiag_freeze_candidate_consensus_tests`(Linux): 대기 분류가 첫 이유가 되고 상태 id는
  그대로이며 modal이 우선하고, 데드락에서는 대기 이유가 뒤에 붙는다.
- `skydiag_freeze_context_report_tests`: 블랙박스 메뉴 재생, 로딩 후 시간(하트비트 기준),
  긴 공백, 요약·근거·안내·`NextAction`, 스택 후보 없음, 다른 스레드의 suspect는 후보 유지,
  동기화 정지·데드락에서 `[Main thread]` 안내 없음, 크래시 리포트 무변화.
- `skydiag_share_text_fixture_tests`: WinUI 뷰어와 공유 텍스트가 리포트의 `NextAction`
  (`next_action_index`)을 따른다.
- 보관 중인 실사고 프리징 5건과 modal 1건 재분석.
- 막힌 게임 스레드: `skydiag_main_thread_wait_tests`가 시험 덤프의 스택 모양(플러그인 Sleep, 엔진 스핀, Hitch Hunter 유휴 루프)과 제외 규칙을, `skydiag_crash_test_findings_tests`가 결론·다음 조치·근거·JSON·리포트·버킷·이력을 확인한다. 시험 프리징 3건(`SkyrimDiag_Hang_20261012_191024_970`, `_191131_297`, `_192730_714`)을 다시 분석하면 모두 CrashTester.dll을 가리키고, 앞의 두 건은 같은 버킷, 세 번째는 다른 버킷이 된다.

## References

- `dump_tool/src/MainThreadWait.cpp`
- `dump_tool/src/AnalyzerInternalsBlackbox.cpp`
- `dump_tool/src/FreezeCandidateConsensus.cpp`
- `docs/adr/0006-modal-dialog-hang-classification.md`
