# ADR-0040: Crash Logger 프레임은 깊을수록 덜 믿고, 보강 없는 약한 스택 후보는 참고 단서로 둔다

## Status
Accepted (2026-11-30). `v0.2.81-rc2` 뒤의 분석기 PR(#367\~#369, #373\~#376)에서 이미 구현한 판정 규칙을 뒤늦게 기록합니다. 그 PR 대부분은 Gemini 4 Neon 세션이 만들었고 ADR 없이 들어갔습니다. 이 문서는 규칙과 그 근거, 한계를 한곳에 모으려는 것이며 코드를 바꾸지 않습니다. 프리징의 "WCT로 계속 실행 중인 스레드" 규칙은 ADR-0009의 2026-11-30 보완에 따로 있습니다. 실게임에서 새로 생길 크래시로는 미확인입니다.

## Context
- 게임 본체(`SkyrimSE.exe`)나 Windows DLL 안에서 난 크래시는 크래시 지점에 모드가 없어서, 분석기는 콜스택의 플러그인 프레임(스택워크와 Crash Logger 로그 두 경로)과 크래시 레지스터가 가리키는 오브젝트의 플러그인(Crash Logger `REGISTERS`)을 후보로 비교합니다(후보 합의, `CandidateConsensus.cpp`).
- 거의 모든 크래시의 스택에는 입력·메인 루프·렌더링을 감싸고 지나가기만 하는 훅 DLL이 깊은 곳(대략 깊이 6 이상)에 보입니다. `v0.2.81-rc2`까지는 그런 프레임도 얕은 프레임과 같은 무게로 세어졌습니다.
  - Crash Logger의 첫 유력 프레임은 깊이와 상관없이 가중치 6, 연속 프레임은 5\~6이었고, 상위 모듈 순위는 프레임 수(+1씩)로 셌습니다. 깊이는 모듈 있는 행만 세어, 모듈 없는 행이 사이에 끼면 실제보다 얕게 보였습니다.
  - 스택워크의 약한 후보(낮음, 가중치 4 미만)도 다른 신호 없이 `related`가 되어, 레지스터가 가리킨 오브젝트 참조(`reference_clue`)보다 단계(StatusRank)에서 앞섰습니다.
  - 같은 깊은 프레임을 Crash Logger와 스택워크가 각각 읽으면 두 신호로 세어져 점수가 부풀었습니다.
- 실제 사례(보관 코퍼스, `v0.2.81-rc2` 분석기):
  - `SkyrimDiag_Crash_20261130_060119_366`(`SkyrimSE.exe+0xE28936`, 반투명 도형 고정 풀 오버플로)와 `SkyrimDiag_Crash_20261130_084648_716`(`SkyrimSE.exe+0x146110`, `MagicCaster::FinishCast`)에서 빠른 답이 둘 다 업스케일러 `SkyrimUpscaler.dll`(가능성 중간)을 짚었습니다. 두 덤프 모두 크래시 레지스터에는 각각 `BerserkerFrenzy.esp`의 `BSTriShape*`, `SkyrimPoE.esp`의 `SpellItem*`가 있었습니다.
  - 중간 버전에서는 `AltTabFix.dll`·`BetterGrabbing.dll`·`ImmersiveEquipmentDisplays.dll` 같은 입력 훅 체인(깊이 6\~10)이 같은 자리를 차지했습니다(PR #374 설명).
  - `SkyrimDiag_Crash_20261124_054241_586`에서도 `SkyrimUpscaler.dll`(중간)이 앞섰습니다.
- 어느 쪽이 실제 원인인지는 이 덤프들로 확정되지 않았습니다. 이 규칙은 "깊은 곳을 지나가기만 한 모드를 크래시 당시 다루던 데이터보다 앞세우지 않는다"는 것이지, 오브젝트 참조가 원인이라고 단정하는 것이 아닙니다.

## Decision
1. **깊이는 콜스택 행으로 센다.** Crash Logger 로그의 모듈 없는 행까지 센 0부터의 깊이를 유력 프레임마다 남깁니다(`probable_frame_depths`, `first_actionable_probable_depth`, `probable_streak_start_depth`). 연속 프레임은 사이에 모듈 없는 행이 끼면 끊습니다(PR #368, #369).
2. **Crash Logger 프레임 신호는 깊이에 따라 줄인다.**
   - 후보 신호의 가중치. 첫 유력 프레임은 깊이 0\~2가 6, 3\~5가 4, 6\~10이 2입니다. 연속 프레임(2개 이상)은 시작 깊이 0\~2가 6(3개 이상)·5, 3\~5가 4·3, 6\~10이 2입니다. 10을 넘으면 쓰지 않습니다(3번).
   - 상위 모듈 순위는 스택워크와 같은 `CallstackFrameWeight`(깊이 0: 16, 1: 12, 2: 8, 3\~5: 4, 6\~10: 2, 그 밖: 1)로 셉니다.
   - 스택워크 용의자를 보강하는 프레임 가산(`Analyzer.cpp` `scalePromotionByDepth`)은 기준값(직접 예외 32, 첫 유력 프레임 20, 연속 프레임 14)을 깊이 0\~2에서 그대로, 3\~5에서 3/5, 6\~10에서 1/5(최소 4)로 쓰고, 10을 넘으면 0입니다(PR #368, #369, #373).
3. **깊이 10을 넘는 프레임은 유력 프레임 신호가 아니다.** `kMaxActionableFrameDepth = 10`(`CallstackFrameWeight`가 2에서 1로 바뀌는 경계)보다 깊은 첫 유력 프레임과 연속 프레임은 신호로 쓰지 않습니다. 가장 긴 연속 프레임이 10보다 깊은 곳에서 시작하면, 10 이하만 보고 연속 프레임을 다시 찾습니다. 그래서 깊은 메인 루프의 긴 연속 프레임이 얕은 연속 프레임을 가리지 않습니다(PR #373, #375).
4. **깊은 호출자는 Crash Logger만으로 중간이 되지 않는다.** 스택워크 1순위 용의자의 첫 깊이가 5보다 크면, Crash Logger의 상위 모듈 순위나 첫 유력 프레임·연속 프레임 신호(깊이와 관계없이)로는 낮음에서 중간으로 올리지 않습니다. Crash Logger가 그 모듈을 직접 예외 프레임으로 적었거나 C++ 예외 근거가 있을 때만 올립니다(PR #375).
5. **보강 없는 약한 스택 후보는 참고 단서다.** 스택 가중치가 4 미만(깊이 6 이상의 지나가는 훅이나 원시 포인터 스캔)이고 다른 실행 신호가 붙지 않은 후보는 `related` 대신 `reference_clue`(낮음)로 둡니다. 그러면 레지스터 오브젝트 참조와 같은 단계에서 점수로 비교됩니다. 스택워크가 낸 낮음 용의자 중 첫 깊이가 10을 넘는 것은 다른 신호가 있어도 스택 신호 가중치를 1로 둡니다. 심볼 런타임이 떨어져 스택워크가 약한 경우의 스택 신호(가중치 2\~3)도 같은 이유로 참고 단서 쪽입니다. 정식 중간·높음 스택 후보(가중치 4 이상), 강한 프레임·스택 조합, 스택+반복 이력은 지금처럼 `related`입니다(PR #373, #374).
6. **같은 프레임을 두 번 세지 않는다.** Crash Logger 프레임과 스택이 둘 다 약하면(프레임 가중치 4 미만이고 스택 가중치가 기준 미만) 같은 스택을 두 경로로 읽은 것으로 보고, 둘 중 작은 가중치를 점수와 합의 점수(`coreScore`)에서 뺍니다. 그 겹침이 붙어도 후보는 겹침이 없을 때 받던 등급을 지킵니다. 프레임 단독이면 프레임 가중치로 정한 등급(3 이상이면 중간), 스택+이력이면 `related` 낮음입니다. 겹침으로 원래 받지 못하던 중간이 되지도, 원래 받던 등급을 잃지도 않습니다(PR #374\~#376).
7. **빠른 답, 결론, 권장 조치는 같은 후보를 고른다.**
   - 1순위 후보가 `conflicting`이면 충돌 상대는 2순위가 아니라 그 충돌 신호를 가진 후보입니다(`FindConflictPeer`).
   - 시스템 DLL·훅 프레임워크 크래시도 `conflicting`을 게임 EXE 분기처럼 다룹니다.
   - 시스템 DLL 크래시에서 Crash Logger 프레임 근거가 있는 1순위 참고 단서는 빠른 답과 결론에 같은 모드로 나옵니다.
   - DLL+ESP 병합 후보를 "DLL 후보"라고 쓸 때는 `.dll` 파일 이름을 씁니다(PR #367, #369, #374\~#376).
8. **Crash Logger 레지스터의 오브젝트 참조를 더 읽고, 위치 참조는 거른다.**
   - 레지스터 아래 두 단계의 `Checking User Data:`·`Checking TESObjectREFR:`에 적힌 소유 플러그인도 읽습니다(예: `BSTriShape*`). `ParentCell:`과 `Checking Parent:` 아래는 계속 빼고, 블록 사이에 FormID가 새지 않게 합니다.
   - 위치만 나타내는 `BGSLocation`·`TESRegion`은 셀·월드스페이스처럼 거릅니다(파생 타입은 제외).
   - 위치 참조가 같은 ESP의 실제 오브젝트 참조를 가리지 않게 합니다(PR #367, #369, #373, #375).
9. **데이터.**
   - 훅 프레임워크 목록(`hook_frameworks.json`)에 `skyrimupscaler.dll`, `communityshaders.dll`, `openanimationreplacer.dll`, `hitchhunter.dll`, `lexiconskse.dll`, `scrambledbugs.dll`, `bugfixessse.dll`, `jcontainers64.dll`을 더합니다(PR #368).
   - 1.6.1170 크래시 패턴 `BS_PARABOLIC_CULLING_ALPHA_GROUP_OVERFLOW_1_6_1170`, `MAGICCASTER_FINISHCAST_NULL_EFFECT_1_6_1170`(호출자 `SkyrimSE.exe+0x5bec0f`일 때만)을 더합니다. 패턴 매칭에는 첫 플러그인 프레임 위쪽의 게임 프레임도 넘깁니다(PR #373\~#375).
10. **바꾸지 않는 것.** 보고된 예외, 스택워크 자체의 프레임 가중치, 교차 검증(`cross_validated`) 조건, 높음 조건. 정식 스택워크가 된 크래시의 버킷 키도 그대로입니다. 스택워크가 실패해 원시 스택 스캔의 용의자 순서로 버킷을 만드는 크래시는, 보강 가산과 훅 프레임워크 목록이 용의자 순서를 바꾸면 버킷 키가 달라질 수 있습니다.

## 확인한 것
- 자동 테스트(Windows `ctest` 133/133, Linux CI): `TestCrashLoggerDepthWeightedTopModulesAndHookFrameworkRescan`, `TestDeepFirstActionableProbableDecaysWeight`, `TestDeepProbableStreakDoesNotBeatDirectFault`, `TestDeepStreakDoesNotShadowShallowStreakAndDeepCallerStaysLow`, `TestDeepOuterLoopFrameDoesNotBeatDirectRegisterObjectRef`, `TestDeepOuterLoopStackDoesNotOutrankDirectObjectRef`, `TestPassThroughInputHookChainDoesNotOutrankDirectRegisterSpellItem`, `TestWeakDeepFrameAndWeakStackDoNotPromoteToMedium`, `TestWeakStackOverlapPreservesFrameConfidence`, `TestWeakFrameOverlapKeepsStackHistoryGrade`, `TestAsymmetricConflictSelectsActualConflictingPeer`, `TestSystemDllCrashWithConflictingCandidates`, `TestHookFrameworkCrashWithConflictingCandidates`, `TestSystemCrashFrameClueLeadsQuickAnswerAndSummary`, `TestDllCandidateSummaryUsesModuleFilenameNotEsp`, `Test_ParseObjectRefs_RegisterUserDataExtractsOwnerAndSkipsParentCellAndParent`, `TestLocationRefsDoNotExhaustMaxObjectRefSlots`.
- 보관 덤프 74개의 한·영 148건을 `v0.2.81-rc2` 분석기와 PR #376까지의 분석기로 비교했습니다(`scripts/compare_analyses.py`, 2026-11-30). 104건은 같고 44건(덤프 22개)이 바뀌었습니다.
  - 빠른 답이 바뀐 크래시: 위 세 사례(`SkyrimUpscaler.dll` 중간 → 각각 `BerserkerFrenzy.esp`·`SkyrimPoE.esp`·`SkyrimPoE.dll` 낮음), `SkyrimDiag_Crash_20261125_173032_337`(`SkyrimPoE.dll` 중간 → 크래시가 난 `DynamicMagicModificationFramework.dll` 중간), `LexiconSKSE.dll` 크래시 2건(훅 프레임워크 안내로).
  - 원인을 아는 크래시 테스터 덤프 18개는 빠른 답이 그대로입니다.
- 교차 검토: PR #369는 #367·#368을, PR #375는 #373·#374를 GPT-6.2 Sol이 검토한 지적을 반영했습니다. PR #376은 독립 검토와 Gemini 4 Neon 검토를 거쳤습니다.

## 한계
- 깊이 경계(2·5·10)와 가중치는 `CallstackFrameWeight`의 기존 구간을 따랐을 뿐, 실제 원인을 아는 덤프로 맞춘 값이 아닙니다. 깊은 곳에서 실제로 문제를 만든 모드(예: 메인 루프 훅이 잘못된 상태를 넘긴 경우)는 이제 참고 단서로 내려갑니다.
- 바뀐 사례 중 어느 쪽이 실제 원인인지 확인된 것은 없습니다. 원인을 아는 덤프(크래시 테스터)는 대부분 크래시 지점이 모드 안이라 이 규칙의 영향을 받지 않습니다.
- 훅 프레임워크 목록은 이름으로만 맞춥니다. 목록에 있는 모드도 실제 원인일 수 있고, 그때 안내는 "최신 버전으로 올린 뒤 다시 확인"입니다.
- 새 크래시 패턴 2개는 게임 1.6.1170의 오프셋에만 맞습니다.
