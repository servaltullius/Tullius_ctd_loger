# Crash tester (개발용, 배포하지 않음)

원인을 미리 아는 CTD와 프리징을 실제 게임에서 일으켜, 로거의 분석이 그 원인을 짚는지 확인하는 SKSE 플러그인입니다. 릴리즈 zip에는 들어가지 않습니다.

## 빌드

```
cmake -S . -B build-ct -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSKYDIAG_CRASH_TESTER=ON -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
cmake --build build-ct --target CrashTester SkyrimCrashGuardStub
```

결과는 `build-ct/crash-tester/`에 생깁니다. 실제 모드처럼 PDB 없이 DLL만 설치합니다.

- `CrashTester.dll`: 단축키로 크래시·프리징을 일으킵니다.
- `SkyrimCrashGuard.dll`: 로드만 되고 아무것도 하지 않습니다. 문제 모듈 경고(ADR-0013)가 파일 이름으로 뜨는지 확인할 때만 켭니다.

## 단축키 (SKSE task로 실행)

작업은 SKSE `AddTask`로 실행되므로, 1.6.1170에서는 창·렌더를 맡는 첫 스레드가 아니라 게임의 작업 스레드(`BSJobs::JobThread`)에서 돌고, 첫 스레드는 매 프레임 그 작업을 기다립니다.

| 키 | 일어나는 일 | 기대하는 분석 |
|---|---|---|
| Ctrl+Shift+F1 | 조준한 레퍼런스(없으면 플레이어)를 RCX에 둔 채 CrashTester.dll 안에서 접근 위반 | 예외 모듈과 후보가 CrashTester.dll, 덤프 오브젝트 RCX에 그 레퍼런스의 이름과 기반 오브젝트 |
| Ctrl+Shift+F2 | CrashTester.dll 안에서 `int 3` | `0x80000003`, 모드가 스스로 멈춘 것이라는 해석, 후보 CrashTester.dll |
| Ctrl+Shift+F3 | CrashTester.dll에서 처리되지 않는 C++ 예외. 그동안 다른 스레드가 잡히는 C++ 예외를 계속 던짐 | C++ 예외(`0xE06D7363`), Crash Logger의 C++ 예외 정보와 대조. 다른 스레드의 잡힌 예외 때문에 크래시가 빠지지 않음(리뷰 #5) |
| Ctrl+Shift+F4 | 작업 스레드를 CrashTester.dll 안의 `Sleep`으로 45초 붙잡음(다시 누를 수 있음) | 자동 프리징 캡처, 막힌 작업 스레드의 CrashTester.dll을 후보로, 두 번째는 같은 `HANG1-` 버킷 |
| Ctrl+Shift+F5 | 게임 작업 스레드에서 잡히는 접근 위반. Helper가 첫 예외를 확인하는 동안 CrashTester.dll 스레드에서 처리되지 않는 접근 위반 | 첫 예외에 기존 덤프와 판정이 유지되고, 두 번째 예외의 보조 덤프와 JSON이 남음(ADR-0036) |
| Ctrl+Shift+F6 | CrashTester.dll이 읽을 수 없는 메모리를 레퍼런스로 엔진의 `TESObjectREFR::GetDisplayFullName`에 넘김 | 예외 모듈 SkyrimSE.exe, 콜스택으로 CrashTester.dll을 후보로 |
| Ctrl+Shift+F7 | 저널 메뉴를 열어, 게임이 부르는 CrashTester.dll의 메뉴 이벤트 콜백 안에서 접근 위반 | 게임이 부른 플러그인 콜백의 크래시. 후보 CrashTester.dll, 그 아래는 게임의 이벤트 처리 프레임 |
| Ctrl+Shift+F8 | CrashTester.dll이 직접 만든 스레드에서 접근 위반 | 아래에 게임 프레임이 없는 스레드. 후보 CrashTester.dll |
| Ctrl+Shift+F9 | CrashTester.dll 안의 무한 재귀 | `0xC00000FD`(스택 오버플로), 후보 CrashTester.dll |
| Ctrl+Shift+F10 | 작업 스레드가 CrashTester.dll 안에서 45초 동안 CPU를 돌림 | 대기가 아니라 바쁘게 도는 프리징. 막힌 작업 스레드의 CrashTester.dll을 후보로 |
| Ctrl+Shift+F11 | 저널 메뉴를 열어, 메뉴 이벤트 콜백이 45초 동안 붙잡음 | 게임이 부른 플러그인 콜백의 프리징. 후보 CrashTester.dll |
| Ctrl+Shift+End | CrashTester.dll이 비어 있는(null) 함수 포인터를 `call`로 부름(설정되지 않은 콜백, vtable 칸, 후킹의 원래 함수를 부르는 경우) | `null_jump` 판정("비어 있는(null) 함수 포인터로 함수를 부르다가 튕겼습니다"). v0.2.76-rc3부터 콜스택이 `0x0`, `CrashTester.dll!CallEmptyFunctionPointer`, 게임의 작업 처리 프레임 순으로 이어지고 Crash Logger의 `PROBABLE CALL STACK`과 앞부분 순서가 같음(ADR-0019). 호출이 `call rax`(rax=0)로 빌드되므로 근거에 "호출한 곳은 CrashTester.dll+…(call rax)입니다"가 나옴. 후보 CrashTester.dll. 그 이전 분석기에서는 콜스택이 비고 스택 스캔으로만 짚음 |
| Ctrl+Shift+Home | CrashTester.dll이 폼 포인터 자리에 FormID `0x00012EB6`(Skyrim.esm의 철 방패, ArmorIronShield)을 넣고 폼 종류를 읽음(빌드 결과 `movzx ebx, byte ptr [rax+0x1a]`, rax=0x12EB6, 2026-11-17 디스어셈블리로 확인). 세이브를 불러오는 중에 인벤토리를 읽은 모드에서 실제로 본 모양 | `bad_pointer` 판정(rax=0x12EB6)에 더해, 근거 문장이 "이 값은 이 게임에 있는 폼 …의 FormID와 같습니다"로 끝나며 그 폼이 `TESObjectARMO "철 방패" (FormID 0x00012EB6, Skyrim.esm …)`로 나오고, 빠른 답의 어떻게 튕겼나가 "폼의 번호(FormID)를 포인터처럼 쓰다가 튕긴 것으로 보입니다", 리포트의 예외 명령어 줄 끝에 `(rax 값은 이 폼의 FormID: …)`가 붙음(ADR-0033). 이 조회를 하는 Helper로 캡처한 덤프에서만 나옴. 후보 CrashTester.dll |
| Ctrl+Shift+PageUp | CrashTester.dll이 C++ 예외(`std::runtime_error`)를 던지고 스스로 `catch`로 잡은 뒤, 그 `catch` 블록 안에서 접근 위반을 일으킴 | 진짜 크래시는 `0xC0000005`(접근 위반, 후보 CrashTester.dll). 현재(`IsCrashLoggerReportingKeptException`)는 `catch` 실행 중 스택 위에 남은 C++ 예외의 `CONTEXT`와 `CrashLogger.dll` 벡터 핸들러의 잔재 주소가 겹치면, 이미 잡힌 C++ 예외(`0xE06D7363`)로 오기록되고 ADR-0032 처리되지 않은 예외 신호도 켜지지 않는지 확인하는 용도. 고친 뒤에는 `0xC0000005`(후보 CrashTester.dll, 처리되지 않은 예외 신호 포함)로 기록돼야 함 |
| Ctrl+Shift+PageDown | 같은 CrashTester.dll 스레드에서 첫 접근 위반을 처리한 뒤 다른 주소에서 처리되지 않는 접근 위반 | 확인 중 두 번째 예외가 오면 A 덤프 뒤 B 덤프. 두 덤프의 스레드는 같고 주소는 다름 |
| Ctrl+Shift+Insert | SkyrimSE.exe 안의 같은 주소에서 나는 접근 위반을 CrashTester.dll이 스스로 잡기를 15초 간격으로 6번 반복(홀수 번째는 게임의 작업 스레드, 짝수 번째는 CrashTester.dll 스레드). 크래시가 아니며, 끝난 뒤 다시 누를 수 있음 | 기본 설정에서는 여섯 번 모두 덤프 없이 지나감. 아래 "반복되는 처리된 예외" 참고 |
| Ctrl+Shift+Delete | 위와 같은 접근 위반을 15초 간격으로 두 번 잡은 뒤, 세 번째는 게임의 작업 스레드에서 잡지 않고 둠(크래시) | 덤프를 먼저 쓰지 않게 된 주소에서 난 진짜 크래시가 기록됨(ADR-0031 Decision 2). 아래 "두 번 처리된 뒤의 진짜 크래시" 참고 |

크래시 단축키(F1·F2·F3·F5~F9, End, Home, PageUp, PageDown, Delete)는 게임 한 번에 하나만 동작합니다. 결과는 `scripts/accuracy_benchmark.py`로 정확도 측정 세트에 넣습니다(DEVELOPMENT의 Accuracy Benchmark). 테스트용 세이브에서 쓰고, 끝나면 MO2에서 두 모드를 끄세요.

## 확인 중 들어온 두 번째 예외 (Ctrl+Shift+F5, Ctrl+Shift+PageDown)

기본 설정에서 F5는 다른 스레드에, PageDown은 같은 스레드의 다른 주소에 B를 냅니다. 첫 접근 위반 A를 게시하고 1초 안에 `DUMP_SETTLED`가 켜지지 않고 같은 사고가 여전히 Frozen이면, 확인 중에 바로 B를 냅니다. Helper가 확인을 중단하고 A 덤프를 쓴 뒤 붙잡기 기한 안에 B 보조 덤프를 씁니다. `CrashTester.log`에서 B를 낸 시점을 확인하고, `SkyrimDiagHelper.log`에 `A second unhandled fault arrived during the recovery check`가 있는지 확인하세요. 이 줄이 F5·PageDown에서 B가 실제로 Helper의 회복 확인을 중단했다는 근거입니다.

`CheckRecoveryBeforeCrashDump=0`이면 새 주소의 A 덤프부터 씁니다. 1초 안에 정착을 관측하면 기존처럼 2초 뒤에 B를 내며, 그 사이 A가 풀리면 중단합니다. 느린 덤프가 1초를 넘으면 정착 전 분기로 들어갈 수 있습니다. 이 경우에도 A 덤프가 끝날 때 이미 게시된 B는 A의 정착 신호보다 먼저 처리합니다. B 덤프를 확인하려면 `MaxSecondFaultDumps`가 1 이상이어야 합니다. Crash Logger가 있는 구성에서는 해당 로그까지 대조할 수 있습니다.

`SkyrimDiag_SecondFault_*.dmp`의 예외 주소와 스레드는 같은 이름의 JSON과 Crash Logger 로그에 나온 두 번째 접근 위반과 일치해야 합니다. 일반 크래시 덤프는 첫 번째 접근 위반을 담고 자동 뷰어도 그 덤프를 엽니다. 일반 덤프의 리포트에 두 번째 접근 위반 항목이 나오며, 보조 덤프는 뷰어에서 따로 엽니다.

## 반복되는 처리된 예외 (Ctrl+Shift+Insert)

게임이나 모드가 같은 주소에서 예외를 내고 스스로 처리하기를 되풀이하는 상황을 만듭니다(넥서스의 주기적 끊김 제보: 한 SkyrimSE.exe 주소에서 23분 동안 14번, 여섯 스레드). 읽을 수 없는 메모리를 레퍼런스로 엔진의 `TESObjectREFR::GetDisplayFullName`에 넘기고, 엔진이 그 메모리를 처음 읽을 때 나는 접근 위반을 CrashTester.dll이 `__except`로 잡습니다. 그래서 예외 주소는 SkyrimSE.exe 안이고 어느 스레드에서 내도 같습니다. `SkyrimDiag.ini`의 `CrashHookMode=1`(기본값)이어야 합니다.

확인 창이 겹치지 않도록 각 예외 사이에 15초를 둡니다. 기본 설정에서 `SkyrimDiagHelper.log`에는 같은 주소로 여섯 번 확인과 무덤프 해제가 나와야 합니다. `CrashTester.log`의 `handled fault N of 6`이 모두 `caught=true`이고, 다음 예외 전까지의 최장 정지는 여섯 번 모두 수십 ms 이하여야 합니다.

`CheckRecoveryBeforeCrashDump=0`에서는 처음 두 번 덤프를 쓰며 그만큼 정지합니다. 세 번째부터는 ADR-0031의 반복 확인으로 덤프 없이 지나갑니다.

시험이 끝나면 게임을 메뉴로 정상 종료합니다.

## 두 번 처리된 뒤의 진짜 크래시 (Ctrl+Shift+Delete)

같은 접근 위반을 두 번 잡아 Helper가 "두 번 처리된 예외"로 기억하게 한 뒤, 세 번째는 `__except`가 잡지 않습니다. 같은 주소에서 난 예외지만 이번에는 게임이 죽습니다. Helper는 덤프를 먼저 쓰지 않고 회복부터 확인하므로, 그 확인 뒤에 무엇이 남는지를 봅니다. 세 번째는 게임의 작업 스레드에서 내므로 게임 루프가 멈추고 하트비트도 멈춥니다.

기본 설정에서는 처음 두 번 모두 덤프가 없습니다. 세 번째는 이미 두 번 회복된 주소이므로 반복 경로의 `checking whether the game recovers before writing a crash dump`가 찍힙니다. 최상위 필터 신호를 받으면 `The game did not handle this repeated exception; writing the crash dump now.`가 이어집니다. `SkyrimDiag_Crash_*.dmp`와 리포트에서 예외 모듈 SkyrimSE.exe와 콜스택의 CrashTester.dll을 확인합니다.

`CheckRecoveryBeforeCrashDump=0`이면 처음 두 번은 덤프를 쓰고 보류합니다. 세 번째에는 기존 반복 경로의 `checking whether the game recovers before writing a crash dump` 뒤 신호가 오면 이 세 번째 예외로 새 덤프를 씁니다.

그 신호가 없는 빌드(v0.2.76-rc1까지)에서는 게임이 얼마나 빨리 종료되느냐에 따라 아래 셋 중 하나입니다. 셋 다 ADR-0031이 정한 동작입니다.

| 그때 게임의 상태 | Helper 로그 | 남는 것 |
|---|---|---|
| 회복하지 못한 채 살아 있음(약 6초 뒤) | `The game did not recover from this repeated exception; writing the crash dump now.` | `SkyrimDiag_Crash_*.dmp`와 그 리포트. 예외 모듈 SkyrimSE.exe, 콜스택으로 CrashTester.dll을 후보로 |
| 확인하는 동안 이미 종료됨 | `The game exited after this repeated exception, before a crash dump could be written.` | 덤프 없이 `SkyrimDiag_PostExitCrashEvidence_*.json`(예외 코드와 주소). 두 번째 예외의 보류 덤프는 이 크래시의 덤프로 쓰지 않고 지움 |
| 확인하는 동안 하트비트가 계속 진행됨 | `No dump written: this repeated exception was handled again and the game kept running.` | 풀어 준 뒤 60초 안에 비정상 종료하면 `SkyrimDiag_PostExitCrashEvidence_*.json` |

이 시나리오는 최상위 예외 필터도 확인합니다. 어떤 프레임도 처리하지 않은 예외는 프로세스가 끝나기 전에 `SetUnhandledExceptionFilter`로 등록된 필터 하나에 넘어가는데, 그 자리는 다른 플러그인도 가져갑니다. CrashTester.dll은 자기 필터를 올려 두고 `CrashTester.log`에 다음을 남깁니다.

- `top-level filter before the scenario: ...`: 시나리오 시작 때 그 자리에 있던 필터의 모듈.
- `after handled fault N ...`: 처리된 예외가 지나가는 동안 다른 모듈이 그 자리를 다시 가져갔는지.
- `top-level filter reached ... ms after the fault ...; the filter under it is ...`: 세 번째 예외에서 벡터 핸들러 체인의 마지막에 등록한 핸들러가 올린 필터가 실제로 불렸는지와, 그 아래에 있던 필터의 모듈. 이 줄이 없으면 불리지 않은 것입니다. ADR-0032의 플러그인에서는 그 아래 필터가 `SkyrimDiag.dll`이어야 합니다(플러그인이 치명적 코드의 예외마다 자리를 되찾으므로).

`CrashTester.ini`의 `UnhandledHoldMs`(기본 0)를 주면 필터가 그 시간만큼 스레드를 붙잡은 뒤 아래 필터를 부릅니다. Helper가 회복하지 못했다고 판정하는 6초보다 길게 주면(예: 10000) 위 표의 첫째 줄, 곧 살아 있는 게임에서 쓰는 덤프를 확인할 수 있습니다.

버그로 볼 것: 세 번째 예외가 어디에도 기록되지 않는 경우, 두 번째 예외의 보류 덤프(`SkyrimDiag_Released_*.dmp`)가 이 크래시의 덤프로 승격되는 경우, 세 번째에서 회복 확인 없이 덤프부터 쓰는 경우, 신호가 있는 빌드인데 덤프가 남지 않는 경우.

## 무인 실행

반복 프리징 시험에는 `AutoScenario=17`을 씁니다. 이 시험은 `SaveName`을 무시하고 메인 메뉴가 열리면 `StartDelaySec`(5~120초) 뒤에 UI 작업을 20초씩 두 번 멈춥니다. 두 정지 사이에는 20초간 회복 시간을 둡니다. 메인 메뉴가 닫혔거나 로딩 메뉴가 열려 있으면 중단합니다. 시험 중에는 Helper의 메뉴와 게임 중 감지 시간을 모두 10초로 두고, 두 번째 리포트의 `freeze_analysis.recurrence.occurrences`가 2인지 확인하세요. 저장이나 의도적 충돌은 없습니다.

처리된 중단점 뒤의 C++ 예외 시험에는 `AutoScenario=18`을 씁니다. 단축키는 없습니다. CrashTester.dll이 게임의 작업 스레드에서 `int 3`을 스스로 처리한 뒤, 같은 스레드에서 처리되지 않는 C++ 예외를 던집니다(크래시). Crash Logger를 켜고 실행하세요. 덤프와 리포트의 예외는 `0xE06D7363`이어야 하고, 후보는 CrashTester.dll이어야 합니다. `0x80000003`이 나오면 처리된 중단점이 뒤에 난 예외를 가린 것입니다(ADR-0017, v0.2.85-rc1까지 있던 문제). 덤프가 없을 때도 같은 문제일 수 있지만, 먼저 `CrashTester.log`에 `handling a breakpoint` 줄이 있는지, `SkyrimDiag.ini`의 `CrashHookMode`가 1인지, `SkyrimDiagHelper.log`에 오류가 없는지 확인하세요.

예외를 처리하다가 멈추는 시험에는 `AutoScenario=19`를 씁니다. `SaveName`을 무시하고, 메인 메뉴가 열리면 `StartDelaySec`(5~120초) 뒤에 UI 작업에서 접근 위반을 세 번 냅니다. CrashTester.dll의 예외 필터가 앞의 두 번은 1.5초씩, 세 번째는 90초 동안 끝나지 않습니다. 그 사이의 프레임이 하트비트를 움직이므로, 하트비트만 보면 처리된 예외로 보입니다(ADR-0055, NVIDIA Streamline에서 실제로 난 멈춤). `SkyrimDiagHelper.log`에 `The heartbeat advanced, but thread ... is still in the handler of this exception`과 `The heartbeat stopped while thread ... was still in the handler`가 차례로 나오고, 첫 예외에서 약 8초 뒤에 `SkyrimDiag_Crash_*.dmp`가 있어야 합니다. 90초가 지나면 게임이 다시 움직이므로 메뉴로 끝낼 수 있습니다. `No dump written`이 나오면 멈춤을 놓친 것입니다.

`Documents\My Games\Skyrim Special Edition\SKSE\CrashTester.ini`(MO2 가상 폴더가 아닌 실제 폴더라 실행 중에 바꿔도 됨):

```
[CrashTester]
AutoScenario=1      ; 1: 프리징 2번 뒤 가장 가까운 NPC로 F1, 2: F2, 3: F3, 4: F6, 5: F7, 6: F8, 7: F9, 8: F10, 9: F11, 10: F5, 11: Insert, 12: Delete, 13: End, 14: Home, 15: PageUp, 16: PageDown, 17: 메인 메뉴 프리징 2회, 18: 처리된 중단점 뒤의 C++ 예외, 19: 예외 처리 중 멈춤, 0: 단축키만
SaveName=<세이브 파일 이름, .ess 제외>
StartDelaySec=20
RepeatCount=6         ; Insert 시나리오가 예외를 내는 횟수(1~50). 단축키에도 적용
RepeatIntervalSec=15  ; Insert와 Delete 시나리오에서 예외 사이의 간격(5~120초). 단축키에도 적용
UnhandledHoldMs=0     ; Delete 시나리오의 최상위 필터가 아래 필터를 부르기 전에 기다리는 시간(0~60000ms)
```

`RepeatCount`, `RepeatIntervalSec`, `UnhandledHoldMs`는 게임을 켤 때 읽습니다. 메인 메뉴에서 그 세이브를 불러오고, 로딩 20초 뒤 시나리오를 실행합니다. MO2가 켜져 있으면 `ModOrganizer.exe -p "<프로필>" "moshortcut://:SKSE"`로 실행할 수 있습니다. 프리징 감지는 게임 창이 앞에 있어야 동작합니다.
