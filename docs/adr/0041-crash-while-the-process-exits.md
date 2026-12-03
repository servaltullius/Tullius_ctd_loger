# ADR-0041: 프로세스 종료 중 난 오류는 플레이 중 CTD와 구분한다

## Status

Accepted (2026-12-04).

## Context

2026-12-04 Skyrim 1.6.1170 덤프 `SkyrimDiag_Crash_20261204_035540_780`은 로거 세션 시작 약 2.3초 뒤에 찍혔다. 예외 스레드 하나만 남았고, 블랙박스에 하트비트와 종료 요청은 없었다. 오류는 Precision의 CRT 종료 콜백에서 났다. 예외 스레드의 스택에는 해당 DLL과 CRT의 정리 코드에 이어 `ntdll.dll!LdrShutdownProcess+0x17f`와 `ntdll.dll!RtlExitUserProcess+0x9e`가 있었다. 기존 빠른 답과 권장 조치는 Precision을 중간 가능성의 원인 후보로 내세워 끄거나 업데이트하라고 안내했다.

게임은 시작할 때 같은 제목의 창을 찾으면 그 창을 앞으로 가져오고 종료한다(`SkyrimSE.exe+0x64021b`의 `FindWindowA`). Steam의 프로세스 기록에는 이때 다른 Skyrim이 켜져 있었다. 다만 덤프만으로는 다른 Skyrim이 있었는지도, 게임이 이 검사 때문에 끝났는지도 알 수 없으므로 안내에서 단정하지 않는다.

## Decision

1. 예외 컨텍스트로 시작해 스레드의 시작점까지 닿은 크래시 스레드의 정식 스택워크를 검사한다. 중간에 끊긴 워크로는 종료를 부른 쪽에 예외 처리기가 없다고 말할 수 없다. 첫 프레임은 예외 주소, 호출자 프레임은 복귀 주소의 1바이트 앞에서 `.pdata` 함수를 찾는다. 체인된 조각은 주 함수까지 따라간다. Windows `ntdll.dll`의 두 이름 `LdrShutdownProcess`와 `RtlExitUserProcess` 중 하나의 export 주소와 주 함수 시작이 일치해야 한다. `LdrUnloadDll`이나 주소 기준 가장 가까운 이름은 사용하지 않는다.
2. 종료 함수의 호출자 쪽에 예외 디스패처나 처리기 프레임이 있으면 기존 판정을 유지한다. 정확한 함수 시작의 이름(`KiUserExceptionDispatcher`, `UnhandledExceptionFilter` 등)을 확인한다. 커널이 남긴 CONTEXT·예외 레코드가 스택에 있으면 위치와 상관없이 분류하지 않는다. 이때는 브레이크포인트 같은 예외도 감지한다. ADR-0039에서 용의자를 정할 때는 종전대로 오류 등급만 사용한다.
3. 검증된 정상 종료, 종료 요청(ADR-0022), 처리 중이던 앞선 예외(ADR-0039), 두 번째 오류와 연결된 덤프(ADR-0036)를 우선한다. 수동·프리징 캡처와 기존 규칙의 스냅숏도 원래 판정을 유지한다. 다른 스레드, 스택 스캔, 예외 대신 현재 컨텍스트의 프레임은 사용하지 않는다.
4. `RtlExitUserProcess`의 호출자 쪽에서 시스템·CRT DLL과 남의 호출을 넘겨주는 모듈(`usvfs`, SKSE, Crash Logger)을 지나 처음 만난 모듈을 본다. 게임 EXE는 `game`이다. 외부 소프트웨어, 후킹 프레임워크, 그래픽 드라이버를 제외하고, DLL의 추정 모드 이름이나 SKSE 플러그인 경로가 확인되면 `module`이다. 나머지는 `unknown`이다. 블랙박스에 세션 시작이 있고 하트비트 작업이 아직 실행되지 않았으며, 로드 시작을 포함한 게임 활동 기록이 없을 때 시작 단계로 표시한다.
5. 종료 과정에서 난 오류라고 설명한다. 게임이 종료를 시작한 경우에만 플레이 중 CTD가 아니라는 설명을 하고, 시작 이후라면 세이브에는 보통 영향이 없다고 안내한다. 호출자를 알 수 없으면 이유를 모른다고 쓰며, 시작 단계에서는 중복 실행 가능성을 덧붙인다. 이미 켜진 창으로 돌아가거나 저장하고 종료하는 방법을 먼저 안내하고, 창 없이 프로세스만 남았을 때 작업 관리자를 안내한다. 모드가 종료를 호출했다면 해당 모드의 로그·설정·요구 버전을 확인하고 반복되면 리포트를 공유하도록 한다.
6. 일반 크래시와 같은 자동 열기 및 덤프 보관 정책을 적용한다. 오류 위치, 명령어와 콜스택은 근거에 남기고 리포트의 Crash Logger DLL 우선 안내는 생략한다. 뷰어 후보란에는 모드를 지목하지 않는 이유를 표시한다. 분석기의 `crash_history.json`과 모드별 집계에서 제외하며, 재분석 때는 이력 잠금 아래에서 동일한 덤프 식별값의 기존 행만 제거한다. 식별값이 없는 예전 행은 같은 이름의 다른 덤프일 수 있어 남긴다. 표시·저장용 프레임과 버킷은 기존 규칙을 따른다.

## Summary JSON

`analysis.is_process_exit_crash`는 항상 불리언으로 기록한다. 감지했을 때만 최상위 `process_exit`에 다음 값을 기록한다.

- `initiator`는 `game`, `module`, `unknown` 중 하나다.
- `initiator_module`은 확인된 EXE 또는 DLL의 파일명이다. `initiator_mod`는 알려진 모드 이름이다. 정보가 없는 값은 빈 문자열이다.
- `during_startup`은 시작 단계 신호가 확인됐는지를 나타내는 불리언이다.
- `fault_module`은 정리 중 예외가 난 모듈의 파일명이다. 모듈을 찾지 못하면 빈 문자열이다.

기존 `is_crash_like`와 `is_forced_close`의 의미는 유지한다.

## Consequences

- 스택워크는 최대 64프레임을 검사한다. 이 인시던트에서 저장된 12프레임은 표시와 버킷 계산에 쓰는 범위였다. 정식 워크에서 그 뒤의 시스템·CRT 프레임과 `SkyrimSE.exe`까지 확인해 `game`과 시작 단계로 안내한다.
- 이름이나 `.pdata` 정보를 읽을 수 없거나 워크가 종료 함수까지 닿지 않으면 감지하지 못한다. 게임 EXE의 `atexit`처럼 아직 ntdll 종료 함수에 들어가기 전의 오류도 감지 범위 밖이다.
- 모드가 최초로 종료를 결정했는지는 알 수 없다. 표시한 호출자는 종료를 가로챈 모드일 수도 있다.
- 이미 예외를 잡고 처리 프레임을 벗어난 뒤나 다른 스레드에서 종료를 호출하면, 이 스택만으로 앞선 오류를 알 수 없다.

## Verification

- `skydiag_process_exit_tests`에서 두 종료 함수와 복귀 주소 경계, unwind 정보 누락, 브레이크포인트 처리 중 종료, 캡처 종류, 호출자 판단, 한·영 안내, 이력 행 제거와 리포트 출력을 검사한다.
- `skydiag_winui_state_fixture_tests`에서 한·영 분류와 다음 조치, 후보란의 설명, 공유 문구를 확인한다.
- 위 덤프를 한·영으로 재분석했을 때 `game`과 `during_startup: true`가 기록됐고, 저장된 콜스택 12프레임과 버킷 키 `CTD3-9cf785f222064fa6`는 기존과 같았다. 검증용 전체 워크에서 두 ntdll 프레임의 `.pdata` 주 함수 시작은 각각 `0xcaf10`과 `0xc9d00`으로 해당 export와 일치했다. 0부터 센 프레임 12, 13, 14는 각각 `kernel32.dll+0x417ab`, `ucrtbase.dll+0xa0813`, `SkyrimSE.exe+0x153bbf0`였다.

## References

- [Microsoft PE 형식의 export 이름 테이블](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format#export-name-pointer-table)
- ADR-0007(정식 스택워크), ADR-0011(시스템 모듈의 unwind 정보), ADR-0022(강제 종료), ADR-0036(두 번째 오류), ADR-0039(처리 중이던 앞선 예외)
- `dump_tool/src/ProcessExit.cpp`, `dump_tool/src/AnalyzerInternalsStackwalk.cpp`, `dump_tool/src/OutputWriter.Summary.cpp`
