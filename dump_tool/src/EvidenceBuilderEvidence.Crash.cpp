#include "EvidenceBuilderEvidencePipeline.h"

#include <algorithm>
#include <filesystem>
#include <vector>

#include "DumpObjects.h"
#include "MinidumpUtil.h"
#include "SkyrimDiagShared.h"
#include "SkyrimDiagStringUtil.h"

namespace skydiag::dump_tool::internal {

namespace {

std::wstring ArchiveClue(const std::vector<BsaProvider>& providers, bool en)
{
  std::wstring result;
  for (const auto& p : providers) {
    if (result.empty()) result = en ? L" — BSA at analysis time: " : L" — 분석 시점의 BSA: ";
    else result += L", ";
    result += p.mod + L" (" + p.archive + L")";
  }
  return result;
}

}  // namespace

void BuildCrashLoggerEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  const bool en = ctx.en;
  const bool useLogEvidence = !r.crash_logger_process_mismatch && !r.crash_logger_conflicting_reports;

  // With B's own dump the second-fault item leads instead (EvidenceBuilder.cpp),
  // and says so when the log is B's; a log of another crash stays named.
  if (r.crash_logger_later_crash && !(r.second_fault_lead && !CrashLoggerShowsAnotherCrash(r))) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Different crash from dump" : L"덤프와 다른 크래시";
    e.details = CrashLoggerLaterCrashDetails(r, en);
    r.evidence.insert(r.evidence.begin(), std::move(e));
  }

  if (!r.crash_logger_log_path.empty()) {
    EvidenceItem e{};
    e.confidence_level = r.crash_logger_pairing_ambiguous
      ? i18n::ConfidenceLevel::kLow
      : i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Crash Logger SSE/AE log auto-detected"
      : L"Crash Logger SSE/AE 로그를 자동으로 찾음";
    e.details = std::filesystem::path(r.crash_logger_log_path).filename().wstring();
    if (!r.crash_logger_version.empty()) {
      e.details += L" (" + r.crash_logger_version + L")";
    }
    e.details += en
      ? (L" | pairing delta=" + std::to_wstring(r.crash_logger_pairing_time_delta_ms) +
         L"ms, eligible=" + std::to_wstring(r.crash_logger_pairing_eligible_candidate_count))
      : (L" | 쌍짓기 시간차=" + std::to_wstring(r.crash_logger_pairing_time_delta_ms) +
         L"ms, 유효 후보=" + std::to_wstring(r.crash_logger_pairing_eligible_candidate_count));
    if (r.crash_logger_conflicting_reports) {
      e.details += en
        ? L" | Conflicting crash reports could not be linked to this dump. The log was excluded."
        : L" | 한 파일에 섞인 사고 기록 중 이 덤프의 기록을 구분할 수 없어 로그를 제외했습니다.";
    } else if (r.crash_logger_process_mismatch) {
      e.details += en
        ? L" | The log belongs to another process (PID mismatch) and was excluded from this analysis."
        : L" | 다른 프로세스(PID 불일치)의 로그라 이 사고의 근거로 사용하지 않았습니다.";
    } else if (r.crash_logger_location_mismatch && r.incident_second_fault &&
        r.incident_second_fault->crash_logger_log_is_second) {
      // ADR-0036 addendum: not maybe another crash's, but the second fault's.
      e.details += en
        ? (L" | the log's exception location (" + r.crash_logger_exception_location +
           L") is not this dump's (" + r.fault_module_plus_offset +
           L") but that of the second exception that reached the top-level exception filter, so its clues are "
           L"downgraded for this dump.")
        : (L" | 로그의 예외 위치(" + r.crash_logger_exception_location +
           L")는 이 덤프(" + r.fault_module_plus_offset +
           L")가 아니라 최상위 예외 필터에 닿은 두 번째 예외의 위치라, 이 덤프의 단서로는 낮게 평가합니다.");
    } else if (r.crash_logger_location_mismatch) {
      e.details += en
        ? (L" | the log's exception location (" + r.crash_logger_exception_location +
           L") differs from this dump's (" + r.fault_module_plus_offset +
           L"); it may be another crash's log, so CrashLogger clues are downgraded.")
        : (L" | 로그의 예외 위치(" + r.crash_logger_exception_location +
           L")가 이 덤프(" + r.fault_module_plus_offset +
           L")와 달라 다른 크래시의 로그일 수 있어 CrashLogger 단서를 낮게 평가합니다.");
    } else if (r.crash_logger_pairing_ambiguous) {
      e.details += en
        ? L" | ambiguous: nearby competing log exists; CrashLogger clues are downgraded."
        : L" | 모호함: 가까운 경쟁 로그가 있어 CrashLogger 단서를 낮게 평가합니다.";
    }
    r.evidence.push_back(std::move(e));
  }

  if (useLogEvidence && !r.crash_logger_exception_type.empty()) {
    // The exception Crash Logger reported; when the dump's own exception is a
    // secondary fault (inside CrashLogger), this is the original one.
    EvidenceItem e{};
    e.confidence_level = r.crash_logger_pairing_ambiguous ? i18n::ConfidenceLevel::kLow : i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Crash Logger: reported exception" : L"Crash Logger가 기록한 예외";
    e.details = r.crash_logger_exception_type;
    if (!r.crash_logger_exception_location.empty()) {
      e.details += L" at " + r.crash_logger_exception_location;
    }
    if (!r.crash_logger_exception_instruction.empty()) {
      e.details += L" (" + r.crash_logger_exception_instruction + L")";
    }
    r.evidence.push_back(std::move(e));
  }

  if (useLogEvidence && !r.crash_logger_top_modules.empty()) {
    EvidenceItem e{};
    e.confidence_level = r.crash_logger_pairing_ambiguous
      ? i18n::ConfidenceLevel::kLow
      : i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Crash Logger: top callstack modules"
      : L"Crash Logger 콜스택 상위 모듈";
    e.details = JoinList(r.crash_logger_top_modules, 4, L", ");
    r.evidence.push_back(std::move(e));
  }

  if (useLogEvidence && !r.crash_logger_object_refs.empty()) {
    EvidenceItem e{};
    e.confidence_level = (!r.crash_logger_pairing_ambiguous && r.crash_logger_object_refs[0].relevance_score >= 14)
      ? i18n::ConfidenceLevel::kMedium
      : i18n::ConfidenceLevel::kLow;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Crash Logger: referenced game plugins (ESP/ESM)"
      : L"Crash Logger: 참조된 게임 플러그인(ESP/ESM)";

    std::wstring detail;
    std::size_t shown = 0;
    for (const auto& ref : r.crash_logger_object_refs) {
      if (shown >= 4) break;
      if (!detail.empty()) detail += L", ";
      detail += ref.esp_name;
      if (!ref.form_id.empty()) {
        detail += L" [" + ref.form_id + L"]";
      }
      if (!ref.best_object_type.empty()) {
        detail += L" (" + ref.best_object_type + L")";
      }
      if (!ref.object_name.empty()) {
        detail += L" \"" + ref.object_name + L"\"";
      }
      shown++;
    }
    e.details = detail;
    r.evidence.push_back(std::move(e));
  }

  if (useLogEvidence && !r.crash_logger_unattributed_objects.empty()) {
    // Spawned actors and other forms created at runtime have no plugin to
    // blame, but they say what the game was handling.
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kLow;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Crash Logger: relevant objects without a plugin (created at runtime)"
                 : L"Crash Logger: 플러그인이 표시되지 않은 관련 오브젝트(실행 중 생성)";
    std::vector<std::wstring> parts;
    for (const auto& object : r.crash_logger_unattributed_objects) {
      if (parts.size() >= 4u) {
        break;
      }
      std::wstring part = object.best_location + L": " + object.best_object_type;
      if (!object.object_name.empty()) {
        part += L" \"" + object.object_name + L"\"";
      }
      if (!object.form_id.empty()) {
        part += L" [" + object.form_id + L"]";
      }
      parts.push_back(std::move(part));
    }
    e.details = JoinList(parts, parts.size(), L" | ");
    r.evidence.push_back(std::move(e));
  }

  if (!r.dump_objects.empty()) {
    // ADR-0010: read from the dump itself, so it works without a Crash Logger
    // log. Context for the reader, not a cause on its own.
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kLow;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Objects the crash registers and stack pointed at (read from the dump)"
      : L"크래시 당시 레지스터·스택이 가리킨 오브젝트(덤프에서 읽음)";
    std::vector<std::wstring> parts;
    for (const auto& object : r.dump_objects) {
      if (parts.size() >= 5u) {
        break;
      }
      parts.push_back(DescribeDumpObject(object));
    }
    e.details = JoinList(parts, parts.size(), L" | ");
    r.evidence.push_back(std::move(e));
  }

  if (useLogEvidence && (!r.crash_logger_cpp_exception_type.empty() ||
                         !r.crash_logger_cpp_exception_info.empty() ||
                         !r.crash_logger_cpp_exception_throw_location.empty() ||
                         !r.crash_logger_cpp_exception_module.empty())) {
    std::vector<std::wstring> parts;
    if (!r.crash_logger_cpp_exception_type.empty()) {
      parts.push_back(L"Type: " + r.crash_logger_cpp_exception_type);
    }
    if (!r.crash_logger_cpp_exception_info.empty()) {
      parts.push_back(L"Info: " + r.crash_logger_cpp_exception_info);
    }
    if (!r.crash_logger_cpp_exception_throw_location.empty()) {
      parts.push_back(L"Throw: " + r.crash_logger_cpp_exception_throw_location);
    }
    if (!r.crash_logger_cpp_exception_module.empty()) {
      parts.push_back(L"Module: " + r.crash_logger_cpp_exception_module);
    }

    EvidenceItem e{};
    e.confidence_level = r.crash_logger_pairing_ambiguous
      ? i18n::ConfidenceLevel::kLow
      : i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Crash Logger: C++ exception details"
      : L"Crash Logger C++ 예외 정보";
    e.details = JoinList(parts, 8, L" | ");
    r.evidence.push_back(std::move(e));
  }
}

void BuildSuspectEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  const bool en = ctx.en;
  const bool weakFaultLocationOnly = ctx.weakFaultLocationSuspect || ctx.weakFaultLocationTopCandidate;

  if (!r.stackwalk_primary_frames.empty()) {
    EvidenceItem e{};
    e.confidence_level = !r.suspects.empty() ? r.suspects[0].confidence_level : i18n::ConfidenceLevel::kLow;
    e.confidence = !r.suspects.empty() ? r.suspects[0].confidence : ConfidenceText(lang, e.confidence_level);
    // The window from two frames above the first plugin frame. The shown
    // stack is this window with the frames above it put before it, so it is
    // longer exactly when the window starts below the top.
    const bool aroundPlugin = r.stackwalk_display_frames.size() > r.stackwalk_primary_frames.size();
    e.title = aroundPlugin
      ? (en ? L"Callstack (primary thread): around the first plugin frame" : L"콜스택(대표 스레드) 첫 모드 프레임 주변")
      : (en ? L"Callstack (primary thread): top frames" : L"콜스택(대표 스레드) 상위 프레임");
    e.details = L"tid=" + std::to_wstring(r.stackwalk_primary_tid) + L": " + JoinList(r.stackwalk_primary_frames, 4, L" | ");
    r.evidence.push_back(std::move(e));
  }

  if (!r.fault_unloaded_module.empty()) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Crashed in an unloaded DLL" : L"이미 언로드된 DLL 자리에서 크래시";
    e.details = en
      ? (L"The exception address lies where " + r.fault_unloaded_module +
         L" was loaded before it was unloaded. Code still called it afterwards, for example a hook or callback "
         L"it left behind (an SKSE plugin that failed to load is unloaded by SKSE).")
      : (L"예외 주소가 " + r.fault_unloaded_module +
         L"이(가) 언로드되기 전에 있던 자리입니다. 그 DLL이 내려간 뒤에도 남은 훅이나 콜백을 누군가 불렀다는 뜻입니다"
         L"(로드에 실패한 SKSE 플러그인은 SKSE가 언로드합니다).");
    r.evidence.push_back(std::move(e));
  }

  if (r.hook_stub_race.detected) {
    const auto& race = r.hook_stub_race;
    const auto stub = WideHexLower(race.stub_address);
    const auto target = WideHexLower(race.target_offset);
    const std::wstring callSite = race.call_site.empty()
      ? std::wstring{}
      : (en ? (L" The game call at " + race.call_site + L" was patched to enter it.")
            : (L" 게임의 " + race.call_site + L" 호출이 이 코드로 가도록 바뀌어 있었습니다."));
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Crash in a hook being installed" : L"설치 중인 후킹에서 크래시";
    e.details = en
      ? (L"The CPU ran an int3 at " + std::wstring(stub) + L", outside every module, but the dump holds a finished "
         L"jump there to " + race.target_module + L"+" + target + L": the jump was written right after the crash."
         + callSite)
      : (L"CPU는 어느 모듈에도 속하지 않은 " + std::wstring(stub) + L"에서 int3를 실행했지만, 덤프의 그 자리에는 " +
         race.target_module + L"+" + target + L"(으)로 가는 완성된 점프 코드가 있습니다. 크래시 직후에 점프 코드가 써졌다는 뜻입니다." +
         callSite);
    r.evidence.push_back(std::move(e));
  }

  if (const auto command = DescribeConsoleCommand(r, en); !command.empty()) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"During a console command" : L"콘솔 명령을 처리하던 중";
    const auto& owner = r.console_command_module;
    if (!r.console_command.name.empty()) {
      e.details = command + (en ? L" The function that carries it out is on the call stack (from the command table in "
                                  L"SkyrimSE.exe)."
                                : L" 이 명령을 처리하는 함수가 콜스택에 있습니다(SkyrimSE.exe의 명령 표에서 확인).");
    } else {
      e.details = command + (en ? L" The game's call of the function that carries it out is on the call stack."
                                : L" 게임이 명령을 처리할 함수를 부른 자리가 콜스택에 있습니다.");
      if (!owner.empty()) {
        e.details += en ? L" Its name is not known: mods add commands while the game runs, so SkyrimSE.exe does not have it."
                        : L" 명령 이름은 알 수 없습니다. 모드는 게임이 실행된 뒤에 명령을 추가하므로 SkyrimSE.exe 파일에는 이름이 없습니다.";
      }
    }
    if (!r.console_command_passers.empty()) {
      const auto passers = JoinCommaSeparated(r.console_command_passers);
      // Without a name or an owner the call stack leaves open who had it.
      const std::wstring worker = !owner.empty()                   ? owner + (en ? L"" : L"이(가)")
                                  : r.console_command.name.empty() ? (en ? L"other code" : L"다른 코드가")
                                                                   : (en ? L"the game itself" : L"게임이");
      e.details += en
        ? (L" Before that the command passed through " + passers +
           L". A mod there hooked the console or the game's main loop, or it ran the command. After that " + worker +
           L" was carrying it out, so being there does not make a mod a suspect.")
        : (L" 명령은 그 전에 " + passers +
           L"을(를) 거쳤습니다. 콘솔이나 게임의 메인 루프를 후킹했거나 명령을 실행한 모드입니다. 그 뒤로는 " + worker +
           L" 명령을 처리하던 중이었으므로 이것만으로 의심 후보에 넣지 않습니다.");
    }
    r.evidence.push_back(std::move(e));
  }

  // ADR-0050: a frame outside every module below the first one is hook code
  // the walk went on through.
  if (const auto& modules = r.stackwalk_primary_modules; modules.size() == r.stackwalk_primary_pcs.size()) {
    const auto hook = modules.empty() ? modules.end() : std::find(modules.begin() + 1, modules.end(), std::wstring{});
    if (hook != modules.end()) {
      const auto depth = static_cast<std::size_t>(hook - modules.begin());
      const auto addr = WideHexLower(r.stackwalk_primary_pcs[depth]);
      const auto number = std::to_wstring(depth + 1u);
      EvidenceItem e{};
      e.confidence_level = i18n::ConfidenceLevel::kMedium;
      e.confidence = ConfidenceText(lang, e.confidence_level);
      e.title = en ? L"A mod's hook code on the call stack" : L"콜스택에 있는 모드의 후킹 코드";
      e.details = en
        ? (L"Frame " + number + L" of the call stack (" + addr +
           L") is code a mod made to hook a game function. It has no unwind data, so the frames below it were found "
           L"through the jump back that the helper recorded there during the game. The dump does not say which mod "
           L"the hook belongs to.")
        : (L"콜스택의 " + number + L"번째 프레임(" + addr +
           L")은 모드가 게임 함수를 후킹하며 만든 코드입니다. 스택 해제 정보가 없는 코드라서, Helper가 게임 중에 그곳에서 "
           L"기록한 되돌아가는 점프를 따라 그 아래를 이었습니다. 어느 모드의 후킹인지는 덤프에 없습니다.");
      r.evidence.push_back(std::move(e));
    }
  }

  if (!r.stackwalk_truncation.empty()) {
    const auto addr = WideHexLower(r.stackwalk_truncation_address);
    const std::wstring depth = std::to_wstring(r.stackwalk_truncation_depth);
    std::wstring why;
    if (r.stackwalk_truncation == "no_unwind_info") {
      const std::wstring module = r.stackwalk_truncation_module.empty() ? std::wstring(addr) : r.stackwalk_truncation_module;
      why = en ? (module + L" has no unwind data for that frame, so its caller cannot be found")
               : (module + L" 프레임에 스택 해제 정보가 없어 그 호출자를 찾을 수 없습니다");
      // ADR-0011: a Windows DLL's unwind data comes from the dump (v0.2.61+)
      // or from a local file of the same build, which a Windows update replaces.
      if (DumpModuleIsSystemish(r, r.stackwalk_truncation_module)) {
        why += en ? L" (typical of a dump from before v0.2.61 opened after a Windows update; newer dumps carry it)"
                  : L"(v0.2.61 이전 덤프를 Windows 업데이트 뒤에 열 때 흔합니다. 새 덤프는 이 정보를 담습니다)";
      }
    } else if (r.stackwalk_truncation == "non_code_address") {
      why = en ? (L"the next return address " + std::wstring(addr) +
                  L" points at data, not code, so the stack was overwritten after the fault")
               : (L"다음 리턴 주소 " + std::wstring(addr) + L"가 코드가 아닌 데이터를 가리켜, 크래시 뒤 스택이 덮어쓰인 것으로 보입니다");
    } else if (!r.stackwalk_truncation_unloaded_module.empty()) {
      why = en ? (L"the next return address " + std::wstring(addr) + L" lies in " +
                  r.stackwalk_truncation_unloaded_module + L", which was unloaded before the capture")
               : (L"다음 리턴 주소 " + std::wstring(addr) + L"가 캡처 전에 언로드된 " +
                  r.stackwalk_truncation_unloaded_module + L" 자리입니다");
    } else if (r.stackwalk_truncation_hook_page != 0u) {
      // ADR-0027: a mod's hook code the helper recorded during the game. The
      // next jump recorded there is stated as that, with its distance: the
      // record does not say that the code at the address runs on to it.
      const std::wstring& jump = r.stackwalk_truncation_hook_next_jump;
      const std::wstring distance = std::to_wstring(r.stackwalk_truncation_hook_next_jump_distance);
      std::wstring next;
      if (!jump.empty() && r.stackwalk_truncation_hook_next_jump_distance == 0u) {
        next = en ? (L"; the jump recorded at that address goes to " + jump)
                  : (L". 그 주소에 기록된 점프는 " + jump + L"(으)로 갑니다");
      } else if (!jump.empty()) {
        next = en ? (L"; the next jump recorded there, " + distance + L" bytes on, goes to " + jump)
                  : (L". 그 주소에서 " + distance + L"바이트 뒤에 기록된 점프는 " + jump + L"(으)로 갑니다");
      }
      why = en ? (L"the next return address " + std::wstring(addr) +
                  L" is in hook code the helper recorded during the game (code a mod made to hook a game function, "
                  L"which has no unwind data)" + next)
               : (L"다음 리턴 주소 " + std::wstring(addr) +
                  L"는 Helper가 게임 중에 기록한 후킹 코드(모드가 게임 함수를 후킹하며 만든 코드로, 스택 해제 정보가 없음)에 있습니다" +
                  next);
    } else {
      why = en ? (L"the next return address " + std::wstring(addr) + L" is in no loaded module")
               : (L"다음 리턴 주소 " + std::wstring(addr) + L"가 로드된 어떤 모듈에도 속하지 않습니다");
    }
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en ? L"Call stack cut short" : L"콜스택이 중간에 끊김";
    const bool earlierBelow = r.earlier_exception.detected && r.earlier_exception.below_cut;
    const std::wstring below = earlierBelow
      ? std::wstring(en ? L". The call stack of the exception that came first was found below it. The frames between "
                          L"the two are not visible."
                        : L". 그 아래에서 먼저 난 예외의 콜스택은 찾았습니다. 둘 사이의 프레임은 보이지 않습니다.") +
          (!r.earlier_exception.callers_cut ? L""
           : en ? L" That call stack is cut short too, so the mod that started the call may be missing."
                : L" 그 콜스택도 중간에 끊겨서, 호출을 시작한 모드는 빠졌을 수 있습니다.")
      : (en ? L". The frames below, often the mod that started the call, are not visible; a missing or weak suspect "
              L"may be why."
            : L". 그 아래의 프레임(호출을 시작한 모드인 경우가 많음)은 보이지 않으므로, 후보가 없거나 약하면 이 때문일 수 있습니다.");
    e.details = en ? (L"The walk stopped after " + depth + L" frames: " + why + below)
                   : (L"콜스택을 " + depth + L"번째 프레임까지만 풀었습니다. " + why + below);
    r.evidence.push_back(std::move(e));
  }

  if (!r.repeated_modules.empty() && ctx.isCrashLike && !ctx.isHangLike && !ctx.isManualCapture) {
    std::vector<std::wstring> changed;
    std::vector<std::wstring> same;
    std::vector<std::wstring> added;
    std::vector<std::wstring> removed;
    for (const auto& mod : r.repeated_modules) {
      auto& list = mod.presence == ModuleComparison::Presence::kAdded ? added :
        mod.presence == ModuleComparison::Presence::kRemoved ? removed : mod.changed ? changed : same;
      list.push_back(Utf8ToWide(mod.filename));
    }
    EvidenceItem history{};
    history.confidence_level = i18n::ConfidenceLevel::kLow;
    history.confidence = ConfidenceText(lang, history.confidence_level);
    history.title = en ? L"DLLs on the same crash path" : L"같은 유형의 이전 충돌과 DLL 비교";
    if (!added.empty() || !removed.empty()) {
      if (!added.empty()) history.details += (en ? L"Only loaded this time as SKSE plugins: " : L"이번에만 로드된 SKSE 플러그인  ") + JoinList(added, 6, L", ") + L"\n";
      if (!removed.empty()) history.details += (en ? L"Only loaded last time as SKSE plugins: " : L"이전에만 로드된 SKSE 플러그인  ") + JoinList(removed, 6, L", ") + L"\n";
      history.details += en ? L"The crash recurred across different setups. Check what both runs shared. "
                            : L"구성이 달라져도 재발했습니다. 두 실행에 공통된 조건도 확인하세요. ";
    }
    if (!changed.empty()) {
      history.details += (en ? L"Different build indicators for " : L"빌드 정보가 달라진 DLL은 ") +
        JoinList(changed, 6, L", ") + (en ? L". Check the version and patches. The same crash also occurred before the change. "
                                          : L"입니다. 버전과 패치를 확인하세요. 변경 전에도 같은 유형의 충돌이 발생했습니다. ");
    }
    if (!same.empty()) {
      history.details += (en ? L"Matching PE timestamp and image size for " : L"PE 타임스탬프와 이미지 크기가 같은 DLL은 ") +
        JoinList(same, 6, L", ") + (en ? L". This cannot confirm identical files." : L"입니다. 파일이 완전히 같은지는 알 수 없습니다.");
    }
    r.evidence.push_back(std::move(history));
  }

  if (ctx.papyrusCall) {
    EvidenceItem call{};
    call.confidence_level = i18n::ConfidenceLevel::kMedium;
    call.confidence = ConfidenceText(lang, call.confidence_level);
    call.title = en ? L"Crash inside a function called by a Papyrus script" : L"Papyrus 스크립트가 호출한 함수 안에서 난 오류";
    call.details = DescribePapyrusCall(r, *ctx.papyrusCall, en);
    if (!ctx.papyrusCall->function.empty()) {
      call.details += (en ? L" Function on the call path: " : L" 호출 경로의 함수: ") + ctx.papyrusCall->function + L".";
    }
    if (!ctx.papyrusCall->arguments.empty()) {
      call.details += (ctx.papyrusCall->symbolized
        ? (en ? L" Argument types: " : L" 인자 형식: ")
        : (en ? L" Argument types of the function object found on the stack: " : L" 스택에 남은 함수 객체의 인자 형식: ")) +
        ctx.papyrusCall->arguments + L".";
    }
    call.details += en ? L" The dump does not hold the argument values." : L" 인자 값은 덤프에 없습니다.";
    if (const auto& callers = r.script_callers; !callers.mods.empty()) {
      std::vector<std::wstring> rows;
      for (const auto& mod : callers.mods) {
        rows.push_back(mod.name + L" (" + JoinList(mod.scripts, 3, L", ") + L")");
      }
      call.details += (en ? L" Mods with scripts that call " : L" 이 함수를 호출하는 스크립트가 있는 모드(") + callers.function +
        (en ? L", as installed at analysis time: " : L", 분석 시점에 설치된 파일 기준): ") + JoinList(rows, 8, L"; ") + L".";
      if (callers.skipped || callers.limited || r.bsa_scan.skipped || r.bsa_scan.incomplete_folders) {
        call.details += en ? L" Some files could not be checked." : L" 일부 파일은 확인하지 못했습니다.";
      }
    }
    r.evidence.push_back(std::move(call));
  }

  if (ctx.inputOrigin != InputOrigin::kNone) {
    EvidenceItem roles{};
    roles.confidence_level = i18n::ConfidenceLevel::kLow;
    roles.confidence = ConfidenceText(lang, roles.confidence_level);
    roles.title = ctx.inputOrigin == InputOrigin::kEventCaller
      ? (en ? L"Event caller and crash site" : L"이벤트 호출 모드와 오류 위치")
      : (en ? L"Spell source and crash site" : L"주문 출처와 오류 위치");
    if (ctx.inputOrigin == InputOrigin::kEffectMesh) {
      roles.title = en ? L"Effect mesh and crash site" : L"이펙트 메시와 오류 위치";
    }
    roles.details = r.quick_answer.context_note + L" " + r.quick_answer.why_not_certain;
    if (!r.matched_frame_functions.empty()) {
      roles.details += (en ? L" Matching frames in the dump and Crash Logger log: " : L" 덤프와 Crash Logger의 호출 경로가 일치한 프레임 수는 ") +
        std::to_wstring(r.matched_frame_functions.size()) + (en ? L"." : L"개입니다.");
    }
    r.evidence.push_back(std::move(roles));
  } else if (!r.suspects.empty() || ctx.mainThreadWaiter) {
    const SuspectItem* selectedTop = nullptr;
    const bool freezeWithModule = !r.modal_dialog_wait.detected && IsFreezeWithModuleCause(r.quick_answer);
    const bool freezeScan = !ctx.hasModule && ctx.isHangLike && !r.hook_stub_race.detected &&
      !r.suspects_from_stackwalk && !r.modal_dialog_wait.detected && !weakFaultLocationOnly;
    if (freezeWithModule) {
      selectedTop = r.quick_answer.case_id == "main_thread_waiter" && ctx.mainThreadWaiter
        ? &*ctx.mainThreadWaiter : FindStackSuspectForModule(r, r.quick_answer.suspect_file);
    } else if (freezeScan || ctx.mainThreadWaiter) {
      selectedTop = FindFreezeDisplaySuspect(r, ctx);
    } else {
      selectedTop = FirstActionableSuspect(r);
      if (!selectedTop) {
        selectedTop = &r.suspects.front();
      }
    }

    const bool nonModuleCause = IsFreezeWithNonModuleCause(r.quick_answer);
    EvidenceItem e{};
    if (selectedTop && freezeWithModule) {
      e.confidence_level = QuickAnswerConfidenceLevel(r.quick_answer.likelihood);
      e.confidence = ConfidenceText(lang, e.confidence_level);
    } else if (selectedTop && !nonModuleCause) {
      e.confidence_level = selectedTop->confidence_level;
      e.confidence = selectedTop->confidence.empty()
        ? ConfidenceText(lang, i18n::ConfidenceLevel::kMedium) : selectedTop->confidence;
    } else {
      e.confidence_level = i18n::ConfidenceLevel::kLow;
      e.confidence = ConfidenceText(lang, e.confidence_level);
    }
    if (!selectedTop || (nonModuleCause && !r.modal_dialog_wait.detected)) {
      e.title = r.suspects_from_stackwalk
        ? (en ? L"Modules on the call stack (not cause candidates)" : L"콜스택에서 본 모듈(원인 후보 아님)")
        : (en ? L"Modules the stack scan saw (not cause candidates)" : L"스택 스캔에서 본 모듈(원인 후보 아님)");
    } else if (r.modal_dialog_wait.detected) {
      e.title = en
        ? L"Stack modules on the waiting main thread (not the hang cause)"
        : L"대기 중인 메인 스레드의 스택 모듈 (프리징 원인 아님)";
    } else if (weakFaultLocationOnly) {
      e.title = en
        ? L"Top stack DLL clue (fault-location)"
        : L"콜스택 상위 DLL 단서(예외가 난 위치)";
    } else {
      e.title = en
        ? (r.suspects_from_stackwalk ? L"Top suspect (callstack-based)" : L"Top suspect (stack-scan-based)")
        : (r.suspects_from_stackwalk ? L"콜스택 기반 유력 후보" : L"스택 스캔 기반 유력 후보");
    }

    std::vector<std::wstring> display;
    auto appendDisplay = [&](const SuspectItem& s) {
      display.push_back(NameWithFile(s.inferred_mod_name, s.module_filename));
    };

    if (selectedTop) {
      appendDisplay(*selectedTop);
    }
    const auto freezeTopKey = freezeWithModule && selectedTop ? InvariantLower(selectedTop->module_filename) : std::wstring{};
    for (const auto& s : r.suspects) {
      if (&s == selectedTop || (!freezeTopKey.empty() && InvariantLower(s.module_filename) == freezeTopKey) ||
          (!freezeWithModule && ctx.mainThreadWaiter &&
           minidump::WideLower(s.module_filename) == minidump::WideLower(ctx.mainThreadWaiter->module_filename))) {
        continue;
      }
      appendDisplay(s);
      if (display.size() >= 3) {
        break;
      }
    }
    e.details = JoinList(display, 3, L", ");
    if (ctx.weakFaultLocationTopCandidateWithStack) {
      e.details += en
        ? L" — Crash Logger's frame and the stack both land in this DLL, but both read where the exception happened."
        : L" — Crash Logger 프레임과 스택이 모두 이 DLL을 가리키지만, 둘 다 예외가 난 위치를 보는 것입니다.";
    } else if (weakFaultLocationOnly) {
      e.details += en
        ? L" — current signal is still fault-location only."
        : L" — 지금은 예외가 난 위치라는 단서만 있습니다.";
    }
    r.evidence.push_back(std::move(e));
  }
}

void BuildResourceEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  if (r.crash_logger_recorded) {
    EvidenceItem item{};
    item.confidence_level = i18n::ConfidenceLevel::kLow;
    item.confidence = ConfidenceText(lang, item.confidence_level);
    item.title = ctx.en ? L"Saved Crash Logger evidence" : L"저장된 Crash Logger 근거";
    item.details = ctx.en
      ? L"The original log is absent. These saved fields matched the same dump and its recovered calls."
      : L"원본 로그가 없어 같은 덤프와 호출 경로를 다시 확인한 뒤 저장된 항목을 사용했습니다.";
    r.evidence.push_back(std::move(item));
  }
  if (!r.recent_scripts.empty() && ctx.isCrashLike && !ctx.isHangLike && !ctx.isManualCapture) {
    EvidenceItem clue{};
    clue.confidence_level = i18n::ConfidenceLevel::kLow;
    clue.confidence = ConfidenceText(lang, clue.confidence_level);
    clue.title = ctx.en ? L"Recent loose script opens" : L"최근 열어 본 개별 스크립트";
    clue.details = ctx.en ? L"Current providers. Opening a file alone does not establish a cause."
                          : L"분석 시점의 공급 모드입니다. 파일을 열었다는 사실만으로 원인을 확정할 수 없습니다.";
    std::vector<std::wstring_view> shown;
    for (bool same : {true, false}) {
      for (auto it = r.recent_scripts.rbegin(); it != r.recent_scripts.rend() && shown.size() < 4; ++it) {
        if ((r.exc_tid == it->tid) != same) continue;
        if (std::find(shown.begin(), shown.end(), it->path) != shown.end()) continue;
        clue.details += L"\n" + it->path + L" (TID " + std::to_wstring(it->tid) + L")";
        if (!it->providers.empty()) clue.details += L" · " + it->providers.front();
        shown.push_back(it->path);
      }
    }
    r.evidence.push_back(std::move(clue));
  }
  if (!r.register_resources.empty() && ctx.isCrashLike && !ctx.isHangLike && !ctx.isManualCapture) {
    const bool english = ctx.en;
    EvidenceItem clue{};
    clue.confidence_level = i18n::ConfidenceLevel::kLow;
    clue.confidence = ConfidenceText(lang, clue.confidence_level);
    clue.title = english ? L"Files in Crash Logger registers" : L"Crash Logger 레지스터에 남은 파일";
    for (const auto& row : r.register_resources) {
      if (!clue.details.empty()) clue.details += L"\n";
      clue.details += Utf8ToWide(row.location) + L"  " + row.path;
      if (row.providers.empty() && row.archive_providers.empty()) {
        clue.details += english ? L" (provider unknown)" : L" (공급 모드 미확인)";
      } else if (!row.providers.empty()) {
        clue.details += L" — " + JoinList(row.providers, 8, L", ");
      }
      clue.details += ArchiveClue(row.archive_providers, english);
    }
    if (r.mo2_providers_source == "analysis_time") {
      clue.details += english ? L"\nThe current MO2 profile may differ from the crash setup."
                              : L"\n현재 MO2 프로필이 충돌 당시와 다를 수 있습니다.";
    } else if (r.mo2_providers_source == "crash_time") {
      clue.details += english ? L"\nThe mod list was captured during play. Files were checked at analysis time."
                              : L"\n모드 목록은 게임 실행 중에 기록했고 파일은 분석 시점에 확인했습니다.";
    }
    clue.details += english ? L"\nCheck these files and any overrides. Their presence alone cannot establish the cause."
                            : L"\n해당 파일과 덮어쓰기를 확인하세요. 파일이 보인다는 사실만으로 원인을 확정할 수 없습니다.";
    r.evidence.push_back(std::move(clue));
  }
  std::vector<std::wstring> archived;
  for (auto it = r.resources.rbegin(); it != r.resources.rend() && archived.size() < 4; ++it) {
    if (it->archive_providers.empty()) continue;
    auto line = it->path + ArchiveClue(it->archive_providers, ctx.en);
    if (std::find(archived.begin(), archived.end(), line) == archived.end()) archived.push_back(std::move(line));
  }
  const auto& scan = r.bsa_scan;
  const bool partial = scan.skipped || scan.limited || scan.incomplete_folders;
  if (!archived.empty() || partial) {
    EvidenceItem clue{};
    clue.confidence_level = i18n::ConfidenceLevel::kLow;
    clue.confidence = ConfidenceText(lang, clue.confidence_level);
    clue.title = ctx.en ? L"BSA file lookup at analysis time" : L"분석 시점의 BSA 파일 조회";
    clue.details = JoinList(archived, 4, L"\n");
    if (!archived.empty()) {
      clue.details += ctx.en ? L"\nAn archive match cannot establish which copy the game used or what caused the crash."
                             : L"\n같은 경로가 있어도 게임에서 읽은 사본이나 충돌 원인을 확정할 수 없습니다.";
    }
    if (partial) {
      if (!clue.details.empty()) clue.details += L"\n";
      clue.details += ctx.en ? L"Some providers may be missing." : L"일부 공급자가 누락될 수 있습니다.";
      if (scan.skipped) clue.details += ctx.en ? L" Skipped archives: " + std::to_wstring(scan.skipped) + L"."
                                              : L" BSA " + std::to_wstring(scan.skipped) + L"개를 건너뛰었습니다.";
      if (scan.incomplete_folders) clue.details += ctx.en ? L" Some folders could not be checked."
                                                         : L" 일부 폴더를 확인하지 못했습니다.";
      if (scan.limited) clue.details += ctx.en ? L" Lookup limit reached." : L" 조회 한도에 도달했습니다.";
    }
    r.evidence.push_back(std::move(clue));
  }
  if (r.resources.empty()) return;

  const bool en = ctx.en;
  const bool isCrashLike = ctx.isCrashLike;
  const bool isHangLike = ctx.isHangLike;

  std::vector<std::wstring> recent;
  bool recentNamesProviders = false;
  const std::size_t n = std::min<std::size_t>(r.resources.size(), 4);
  recent.reserve(n);
  for (std::size_t i = r.resources.size() - n; i < r.resources.size(); i++) {
    const auto& rr = r.resources[i];
    std::wstring line = rr.path;
    if (!rr.kind.empty() && rr.kind != L"(unknown)") {
      line = L"[" + rr.kind + L"] " + line;
    }
    if (rr.is_conflict && !rr.providers.empty()) {
      line += L" (providers: " + JoinList(rr.providers, 4, L", ") + L")";
      recentNamesProviders = true;
    }
    recent.push_back(std::move(line));
  }

  {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Recent resource loads (mesh/anim)"
      : L"최근 로드된 리소스(메쉬/애니) 기록";
    e.details = JoinList(recent, 4, L", ");
    if (recentNamesProviders) {
      e.details += Mo2ProvidersCaveat(r, en);
    }
    r.evidence.push_back(std::move(e));
  }

  std::vector<std::wstring> conflicts;
  for (const auto& rr : r.resources) {
    if (!rr.is_conflict || rr.providers.size() < 2) {
      continue;
    }
    std::wstring who = rr.path + L" <= " + JoinList(rr.providers, 6, L", ");
    conflicts.push_back(std::move(who));
    if (conflicts.size() >= 4) {
      break;
    }
  }

  if (!conflicts.empty()) {
    EvidenceItem c{};
    c.confidence_level = CapForMo2ProvidersSource(r, i18n::ConfidenceLevel::kMedium);
    c.confidence = ConfidenceText(lang, c.confidence_level);
    c.title = en
      ? L"Same file provided by multiple mods (possible conflict)"
      : L"동일 파일을 여러 모드가 제공(충돌 가능)";
    c.details = JoinList(conflicts, 4, L" | ") + Mo2ProvidersCaveat(r, en);
    c.setup_note = true;
    r.evidence.push_back(std::move(c));
  }

  if (isCrashLike || isHangLike) {
    if (auto anchorMs = InferCaptureAnchorMs(r)) {
      const double windowBeforeMs = ((r.state_flags & skydiag::kState_Loading) != 0u) ? 15000.0 : 5000.0;
      const double windowAfterMs = 300.0;
      const auto hits = FindResourcesNearAnchor(r.resources, *anchorMs, windowBeforeMs, windowAfterMs);
      if (!hits.empty()) {
        std::vector<std::wstring> lines;
        bool linesNameProviders = false;
        lines.reserve(std::min<std::size_t>(hits.size(), 4));
        for (const auto* rr : hits) {
          if (!rr) {
            continue;
          }
          lines.push_back(FormatResourceHitLine(*rr, *anchorMs));
          linesNameProviders = linesNameProviders || (rr->is_conflict && !rr->providers.empty());
          if (lines.size() >= 4) {
            break;
          }
        }

        if (!lines.empty()) {
          EvidenceItem e{};
          e.confidence_level = i18n::ConfidenceLevel::kLow;
          e.confidence = ConfidenceText(lang, e.confidence_level);
          e.title = en
            ? (isCrashLike
                ? L"Resources loaded near the crash moment (heuristic)"
                : L"Resources loaded near the hang moment (heuristic)")
            : (isCrashLike
                ? L"크래시 직전/직후 로드된 리소스(메쉬/애니) 추정"
                : L"프리징/무한로딩 시점 근처 로드된 리소스(메쉬/애니) 추정");
          e.details = JoinList(lines, 4, L" | ");
          if (linesNameProviders) {
            e.details += Mo2ProvidersCaveat(r, en);
          }
          r.evidence.push_back(std::move(e));
        }

        std::vector<std::wstring> nearConflicts;
        for (const auto* rr : hits) {
          if (!rr || !rr->is_conflict || rr->providers.size() < 2) {
            continue;
          }
          nearConflicts.push_back(FormatResourceHitLine(*rr, *anchorMs));
          if (nearConflicts.size() >= 3) {
            break;
          }
        }
        if (!nearConflicts.empty()) {
          EvidenceItem c{};
          c.confidence_level = CapForMo2ProvidersSource(r, i18n::ConfidenceLevel::kMedium);
          c.confidence = ConfidenceText(lang, c.confidence_level);
          c.title = en
            ? L"Near-timestamp resources exist in multiple mods (possible conflict)"
            : L"시점 근처 리소스가 여러 모드에 존재(충돌 가능)";
          c.details = JoinList(nearConflicts, 3, L" | ") + Mo2ProvidersCaveat(r, en);
          r.evidence.push_back(std::move(c));
        }

        const auto suspects = InferProviderScoresFromResources(hits);
        if (!suspects.empty()) {
          EvidenceItem s{};
          s.confidence_level = i18n::ConfidenceLevel::kLow;
          s.confidence = ConfidenceText(lang, s.confidence_level);
          s.title = en
            ? L"Mods providing near-timestamp resources (correlation)"
            : L"시점 근처 리소스를 제공한 모드(상관분석)";
          s.details = JoinList(suspects, 5, L", ") + Mo2ProvidersCaveat(r, en);
          r.evidence.push_back(std::move(s));
        }
      }
    }
  }
}

void BuildModuleClassificationEvidence(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  const bool en = ctx.en;
  const bool hasModule = ctx.hasModule;
  const bool isSystem = ctx.isSystem;
  const bool isGameExe = ctx.isGameExe;

  if (hasModule && !isSystem && !isGameExe) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kHigh;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Exception occurred inside a specific DLL"
      : L"크래시가 특정 DLL 내부에서 발생";
    e.details = en
      ? (L"The exception address is within " + r.fault_module_filename + L". (Module+Offset: " + r.fault_module_plus_offset + L")")
      : (L"예외 주소가 " + r.fault_module_filename + L" 범위에 포함됩니다. (Module+Offset: " + r.fault_module_plus_offset + L")");
    r.evidence.push_back(std::move(e));
  } else if (hasModule && isSystem && !ctx.externalSoftware.empty()) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kLow;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? (L"Exception reported in external software (" + ctx.externalSoftware + L")")
      : (L"크래시가 외부 프로그램(" + ctx.externalSoftware + L")에서 보고됨");
    e.details = en
      ? (L"The exception address is in " + r.fault_module_filename + L", which belongs to " + ctx.externalSoftware +
          L", not to the game or a mod. (Module+Offset: " + r.fault_module_plus_offset + L")")
      : (L"예외 주소가 " + r.fault_module_filename + L" 안에 있습니다. 게임이나 모드가 아니라 " + ctx.externalSoftware +
          L" 프로그램의 DLL입니다. (Module+Offset: " + r.fault_module_plus_offset + L")");
    r.evidence.push_back(std::move(e));
  } else if (hasModule && isSystem) {
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kLow;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Exception reported in a Windows system DLL"
      : L"크래시가 Windows 시스템 DLL에서 보고됨";
    e.details = en
      ? (L"The exception address is reported in " + r.fault_module_filename +
          L". In this case the real culprit is often another mod/DLL. (Module+Offset: " + r.fault_module_plus_offset + L")")
      : (L"예외 주소가 " + r.fault_module_filename +
          L" 에서 보고됩니다. 이 경우 실제 원인은 다른 DLL/모드일 수 있습니다. (Module+Offset: " + r.fault_module_plus_offset + L")");
    r.evidence.push_back(std::move(e));
  } else if (!hasModule && ctx.isCrashLike && !FaultIsJumpToNoCode(r) && !r.hook_stub_race.detected) {
    // Only a crash has a fault module to miss: a freeze or snapshot has no
    // exception, and a jump to no code or a hook being installed (ADR-0016,
    // outside every module by definition) has none to find.
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kLow;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = en
      ? L"Could not determine the fault module"
      : L"fault module을 특정하지 못함";
    e.details = en
      ? L"The dump may lack module list/exception data."
      : L"덤프에 모듈 목록/예외 정보가 부족할 수 있습니다.";
    r.evidence.push_back(std::move(e));
  }

  if (isGameExe && !r.resolved_functions.empty()) {
    const auto it = r.resolved_functions.find(r.fault_module_offset);
    if (it != r.resolved_functions.end()) {
      EvidenceItem e{};
      e.confidence_level = i18n::ConfidenceLevel::kMedium;
      e.confidence = ConfidenceText(lang, e.confidence_level);
      e.title = ctx.en ? L"Game function identified" : L"게임 함수 식별";
      const std::wstring fn = WidenBytes(it->second);
      e.details = ctx.en
        ? (L"The crash happened in " + fn + L" (" + r.fault_module_plus_offset + L"). "
           L"A game function only shows where it crashed; the cause is usually a mod that called it with bad data.")
        : (L"크래시가 난 게임 함수: " + fn + L" (" + r.fault_module_plus_offset + L"). "
           L"게임 함수는 터진 위치일 뿐이고, 원인은 대개 잘못된 데이터로 이 함수를 부른 모드입니다.");
      r.evidence.push_back(std::move(e));
    }
  }

  if (!r.thread_entry_hook_modules.empty()) {
    const auto hooks = JoinCommaSeparated(r.thread_entry_hook_modules);
    EvidenceItem e{};
    e.confidence_level = i18n::ConfidenceLevel::kMedium;
    e.confidence = ConfidenceText(lang, e.confidence_level);
    e.title = ctx.en
      ? L"Thread-entry hooks left out of the suspects"
      : L"게임 스레드 시작 지점의 훅(후보에서 제외)";
    e.details = ctx.en
      ? (hooks + L" only wrap the start of the game thread that crashed: below them is just the game's thread "
                 L"start, and the fault is deep in game code above them. Every stack of that thread goes "
                 L"through them, so they are not suspects for this crash.")
      : (hooks + L"은(는) 크래시가 난 게임 스레드의 시작 지점에 끼어 있을 뿐입니다. 아래에는 게임의 스레드 시작 코드만 "
                 L"있고, 크래시는 그 위의 게임 코드 깊은 곳에서 났습니다. 이 스레드의 모든 콜스택이 이 DLL을 지나가므로 "
                 L"이번 크래시의 후보로 보지 않습니다.");
    r.evidence.push_back(std::move(e));
  }
}

}  // namespace skydiag::dump_tool::internal
