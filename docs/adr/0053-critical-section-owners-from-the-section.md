# ADR-0053: critical section의 주인을 Helper가 직접 읽는다

## Status

Accepted (2026-12-25)

## Context

분석기는 두 가지를 스레드의 대기 사슬에서 읽는다. 메인 스레드가 기다리는 잠금을 어느 스레드가 쥐고 있는지, 그리고 스레드들이 서로를 기다리는 교착이 있는지다. 사슬은 `GetThreadWaitChain`이 알려 주는 것만 썼다.

그런데 `GetThreadWaitChain`은 critical section의 주인을 알려 주지 않을 때가 있다. 이때 사슬은 기다리는 스레드 하나로 끝난다. 기다리는 잠금이 없는 스레드와 같은 모양이므로, 교착도 메인 스레드가 기다리는 잠금도 나오지 않는다. 2026-12-25에 같은 프로그램을 세 Windows에서 돌려 쟀다.

| Windows | 보통 critical section | 디버그 정보 없이 만든 것(`CRITICAL_SECTION_NO_DEBUG_INFO`) |
| --- | --- | --- |
| Windows 11 (26300) | 주인을 알려 줌 | 알려 주지 않음 |
| Windows Server 2022 (20348) | 주인을 알려 줌 | 알려 주지 않음 |
| Windows Server 2025 (26100.34034) | 알려 주지 않음 | 알려 주지 않음 |

Windows 11 24H2도 빌드 번호가 26100이지만 재 보지 않았다.

critical section 자체에는 답이 있다. 세 Windows에서 모두, 기다리는 스레드가 있는 critical section의 `OwningThread`는 주인의 스레드 ID이고 `RecursionCount`는 1 이상이며 `LockCount`는 기다리는 스레드의 수를 담고 있었다. 디버그 정보가 없어도, 주인이 이미 끝났어도 같았다. Helper는 잠금을 기다리는 스레드를 가려내려고 이 구조체를 이미 읽는다(ADR-0052).

첫 인자가 critical section을 가리킨다고 모두 그 잠금을 기다리는 것은 아니다. `SleepConditionVariableCS`로 쉬는 스레드의 첫 인자도 함께 쓰는 critical section을 가리킨다. 다른 스레드가 그 잠금을 쥐고 있으면 구조체만 보아서는 기다리는 것처럼 보인다. 다만 그 스레드는 `LockCount`의 수에 들어가지 않는다. Windows Server 2022에서는 첫 인자의 자리도 다르다. 기다리면 `LockCount`를, 쉬면 시작 주소를 가리킨다.

## Decision

1. **critical section을 기다리는 스레드의 주인은 critical section에서 읽는다.** Windows의 버전을 보고 가르지 않는다. `GetThreadWaitChain`에는 다른 잠금을 기다릴 수 있는 스레드와 메인 스레드만 묻는다.
2. **critical section에서 멈춘 사슬을 이어 간다.** 사슬의 마지막 스레드가 critical section을 기다리면 그 critical section, 주인 스레드, 주인의 사슬을 차례로 붙인다. 이미 나온 스레드가 다시 나오면 그 스레드까지 적고 순환 대기로 표시한다. 주인이 이미 끝났으면 critical section에 "버려짐"만 적고 멈춘다. 모두 `GetThreadWaitChain`이 critical section의 주인을 알려 줄 때와 같은 모양이다. 그래서 분석기는 바꾸지 않는다.
3. **확실한 대기만 잇는다.**
   - 잠금을 쥔 스레드가 있고 `LockCount`에 기다리는 스레드가 하나 이상 있어야 한다.
   - 한 critical section을 가리키는 스레드가 `LockCount`의 수보다 많으면, 그 안에 조건 변수로 쉬는 스레드가 섞여 있다. 누구인지 구별할 수 없으므로 잇지 않고 전처럼 `GetThreadWaitChain`의 답을 쓴다. 기다리다가 일시 정지된 스레드도 `LockCount`에 들어 있으므로 함께 센다.
   - critical section은 하나씩 차례로 읽는다. 그동안 잠금을 다투기만 하는 스레드들은 주인을 바꿔 가므로, 읽은 것을 모으면 서로를 기다리는 것처럼 보일 수 있다. 그래서 모두 읽은 뒤 스레드 목록을 한 번 더 읽는다. 그사이 문맥 전환 수가 그대로인 대기만 잇고, 나머지는 `GetThreadWaitChain`에 묻는다.
   - `GetThreadWaitChain`으로 사슬을 읽을 때 이미 움직인 스레드(문맥 전환 수가 표본과 다르거나 기다리지 않는 스레드)의 대기는 잇지 않는다.
   - 이어 붙인 순환 대기는 그 안의 모든 스레드가 움직이지 않았을 때만 순환으로 표시한다. 계속 기다린 스레드는 잠금을 놓지 못하므로, 이때는 서로 다른 순간에 읽은 주인들이 맞아떨어진다.
4. **시간 한도는 그대로다.** critical section을 읽는 데는 `GetThreadWaitChain`을 부르지 않으므로 한도와 관계없이 모두 읽는다. 이어 가던 사슬이 한도 때문에 읽지 못한 스레드에서 끝나면, 그 사슬에도 `"chainRead": false`를 적는다. 적지 않으면 한 표본에서만 이어진 교착을 분석기가 "사라진 순환"으로 읽는다.
5. **첫 인자의 자리는 조사마다 한 번, 최대 2초 동안 잰다.** 이 자리(ADR-0052)를 모르면 critical section을 하나도 읽지 못한다. 전에는 표본마다 0.25초 안에 재야 했다. PC가 바쁘면 재는 데 쓰는 스레드가 그 안에 시작하지 못했다. 이제 두 표본이 한 번 잰 값을 함께 쓴다. 재는 시간은 첫 표본의 한도에 들어간다.
6. **`GetThreadWaitChain`이 스레드를 찾지 못했다고 하면 세 번까지 묻는다.** 스레드가 수천 개인 프로그램이 켜지거나 꺼지는 동안에는 살아 있는 스레드에도 `ERROR_NOT_FOUND`로 답할 때가 있다. 메인 스레드에서 그러면 그것이 무엇을 기다리는지 알 수 없다.
7. **critical section을 기다리는 스레드의 수를 적는다.** WCT 결과의 `critical_section_waits`와 Helper 로그의 `critical_sections=`다.

## Alternatives

- **`GetThreadWaitChain`이 주인을 알려 주지 않을 때만 읽기**: 스레드마다 비싼 호출을 한 번 한 뒤에 같은 일을 하게 된다. 잠금을 기다리는 스레드가 많으면 시간 한도에 걸려, 교착이 있어도 읽지 못할 수 있다.
- **분석기가 덤프에서 critical section을 읽기**: 프리징 덤프에는 메모리가 일부만 들어 있어 critical section이 빠질 수 있다. 덤프에 오브젝트 메모리를 담을 스레드도 Helper가 이 결과로 고른다.
- **조건 변수로 쉬는 스레드를 콜스택으로 구별하기**: 스레드를 멈추고 콜스택을 읽어야 한다. 섞인 경우에만 필요한 일이라 하지 않는다.

## Consequences

- `GetThreadWaitChain`이 critical section을 말하지 않는 Windows에서도 critical section 교착과 메인 스레드가 기다리는 critical section의 주인이 나온다. 디버그 정보 없이 만든 critical section은 모든 Windows에서 새로 나온다.
- critical section과 뮤텍스가 섞인 교착도 나온다. 뮤텍스 쪽은 `GetThreadWaitChain`이 읽어야 하므로 시간 한도의 영향을 받는다.
- 조건 변수로 쉬는 스레드가 섞인 critical section은 전과 같다. 26300의 `GetThreadWaitChain`은 이때 쉬는 스레드도 그 잠금을 기다린다고 답한다. 2025(26100)에서는 아무것도 나오지 않는다.
- critical section 교착이 첫 표본에 나온 뒤 두 번째 표본 전에 조건 변수로 쉬는 스레드가 그 잠금에 섞이면, 두 번째 표본은 그 교착의 스레드를 `GetThreadWaitChain`으로 한도 없이 다시 읽는다. 두 표본 사이의 2초 안에 섞여야 하므로 드물다.
- SRW 잠금과 `std::mutex`에는 주인이 적혀 있지 않다. 이런 잠금의 교착은 전처럼 찾지 못한다.
- `LockCount`의 뜻은 Microsoft의 [디버깅 문서](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/displaying-a-critical-section)에 있지만 Windows의 버전에 따라 달라질 수 있다. 뜻이 바뀌면 `skydiag_wct_capture_tests`가 실패한다.
- 첫 인자가 critical section을 가리키지 않는 Windows에서는 전처럼 `GetThreadWaitChain`만 쓴다(ADR-0052).

## Verification

- `skydiag_wct_capture_tests`: 실제 자식 프로세스를 조사한다. 디버그 정보 없이 만든 critical section을 넣었으므로, 이 변경 전의 코드는 모든 Windows에서 실패한다.
  - 보통 critical section과 디버그 정보 없이 만든 것에서 주인, 주인이 끝난 잠금, 교착, 교착 뒤에서 기다리는 스레드를 찾는다.
  - critical section과 뮤텍스가 섞인 교착을 찾는다.
  - 메인 스레드가 기다리는 스레드가 다시 다른 스레드를 기다리면 끝까지 읽는다.
  - 조건 변수로 쉬는 스레드는, 같은 잠금을 다른 스레드가 기다리고 있어도 새로 잇지 않는다.
  - `GetThreadWaitChain`이 주인을 알려 주는 critical section에서는 결과가 그 답과 같다.
  - 잠금을 다투기만 하는 스레드들에서 교착이 나오지 않는다.
  - 읽지 못한 스레드에서 끝난 사슬에는 `"chainRead": false`가 있다.
- 다른 Windows: 같은 시험을 Windows Server 2022(20348)와 2025(26100)에서 세 번씩 돌려 모두 통과했다. 이 변경 전에 2025에서는 시험이 실패했다.
- 규칙을 하나씩 되돌린 33가지에서 모두 이 시험이 실패한다. 결정 5와 6은 바쁜 PC에서만 차이가 나므로 여기에 들어 있지 않다. 아래에서 따로 쟀다.
- 없는 교착: 처음 구현은 critical section을 읽는 사이에 주인이 바뀌는 것을 따지지 않았고, 독립 검수가 이것을 찾았다. critical section 하나를 스레드 여섯이 돌아가며 쥐는 프로그램에서, 이 규칙을 빼면 표본 56개 가운데 11개에 없는 교착이 나왔다. 뮤텍스가 섞이면 순환을 확인하는 규칙을 뺐을 때 80개 가운데 6개에 나왔다. 규칙을 모두 넣으면 critical section 126개와 뮤텍스 418개 표본에서 한 번도 나오지 않았다.
- 바쁜 PC: 시험을 여러 개 함께 되풀이하다가 critical section을 하나도 읽지 못한 표본을 찾았다. 두 코어로 묶은 작업에 바쁜 스레드 아홉 개와 시험 여섯 개를 함께 넣고 쟀다. 0.25초 한도에서는 표본 20개 가운데 8개가 그랬고, 결정 5를 넣은 뒤에는 16개 가운데 하나도 없었다.
- 살아 있는 스레드를 찾지 못하는 답: 스레드 3,000개짜리 프로그램 셋을 켜고 끄기를 되풀이하면서 멈춰 있는 두 스레드를 약 4,100번 물었다. 19번이 `ERROR_NOT_FOUND`였고, 19번 모두 바로 다시 묻자 답이 왔다. 이런 프로그램이 없을 때는 약 24,700번 가운데 한 번도 없었다. 같은 프로그램 셋을 켜고 끄면서 `skydiag_wct_capture_tests`를 다시 묻기 전과 후로 15번씩 함께 돌렸다. 다시 묻기 전에는 14번 실패했고, 넣은 뒤에는 모두 통과했다. 시험이 스스로 `GetThreadWaitChain`을 부르는 곳에도 다시 묻기를 넣었다.
- 움직이는 스레드에 붙는 앞선 대기: critical section을 들락거리는 스레드를 기다리는 사슬을 25초 동안 읽었다. 문맥 전환 수를 비교하지 않으면 사슬 620개 가운데 47개가 이미 움직인 스레드에 앞선 대기를 붙였다. 비교하면 630개 가운데 하나도 없었다.
- 실제 게임(Skyrim SE 1.6.1170, Crash Logger 사용, Windows 11 26300, 2026-12-25): 메인 스레드를 밖에서 멈추고 조건마다 한 번씩 쟀다.

  | 조건 | 게임의 스레드 | critical section 대기 | 덤프까지 | 그중 대기 조사 |
  | --- | --- | --- | --- | --- |
  | 멈추기만 함 | 310 | 0 | 5.3초 | 2.4초 |
  | 이벤트를 기다리는 스레드를 더함 | 4,630 | 0 | 9.5초 | 2.2초 |
  | 교착 두 쌍과, 주인이 끝난 잠금을 기다리는 스레드 150개를 더함 | 484 | 154 | 4.5초 | 2.0초 |

  - 이때 같은 PC에서 `skydiag_wct_capture_tests` 다섯 개를 되풀이하고 있었다. 둘째 조건에서 길어진 것은 대기 조사가 아니라 플러그인 훑기(3.4초)와 덤프 쓰기(4.0초)다. 앞서 두 번 잴 때는 세 조건 모두 4.1\~4.7초였다.
  - 교착 한 쌍은 보통 critical section이고, 다른 한 쌍은 디버그 정보 없이 만든 것과 같은 critical section이다. 네 스레드가 두 표본에 모두 순환 대기로 나왔다. 분석기도 이 덤프를 데드락으로 판정했고, 교착이 없는 다른 두 덤프는 그렇게 판정하지 않았다.
  - 교착이 있을 때 `GetThreadWaitChain`으로 읽은 사슬은 17개다. 이 변경 전의 같은 시험에서는 168개를 읽느라 조사에 3.0초가 걸렸고, 두 번째 표본에서 29개를 다시 읽지 못했다(ADR-0052).
- 확인하지 못한 것: 모드가 실제로 일으킨 교착. Windows Server 2025와 Windows 11 24H2에서의 게임.
