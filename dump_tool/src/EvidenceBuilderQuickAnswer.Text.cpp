#include "EvidenceBuilderQuickAnswerLead.h"
#include "AnalyzerInternals.h"
#include "ModNames.h"
#include "EvidenceBuilderPrivate.h"

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <string>
#include <string_view>
#include <utility>

#include "CandidateConsensus.h"
#include "DumpObjects.h"
#include "GameLockWait.h"
#include "MainThreadWait.h"
#include "MemorySnapshot.h"
#include "MinidumpUtil.h"
#include "Utf.h"

namespace skydiag::dump_tool::internal {
namespace {

using quick_answer::BaseName;
using quick_answer::CrashLead;
using quick_answer::Doubt;
using quick_answer::FreezeLead;
using quick_answer::IsModModule;
using quick_answer::Lead;
using quick_answer::LeadType;
using quick_answer::ModLead;

std::string LikelihoodId(i18n::ConfidenceLevel level)
{
  switch (level) {
    case i18n::ConfidenceLevel::kHigh: return "high";
    case i18n::ConfidenceLevel::kMedium: return "medium";
    default: return "low";
  }
}

std::wstring LikelihoodText(i18n::ConfidenceLevel level, bool en)
{
  switch (level) {
    case i18n::ConfidenceLevel::kHigh: return en ? L"likely" : L"가능성 높음";
    case i18n::ConfidenceLevel::kMedium: return en ? L"possible" : L"가능성 중간";
    default: return en ? L"weak" : L"가능성 낮음";
  }
}

std::wstring Display(const Lead& lead)
{
  if (lead.file.empty() || lead.file == lead.name) {
    return lead.name;
  }
  return lead.name + L" (" + lead.file + L")";
}

std::wstring KindPhrase(std::string_view kind, bool en)
{
  if (kind == "crash") {
    return en ? L"The game crashed to desktop (CTD)." : L"게임이 튕겼습니다(CTD).";
  }
  if (kind == "loading") {
    return en ? L"The game froze on a loading screen." : L"로딩 화면에서 게임이 멈췄습니다(무한 로딩).";
  }
  if (kind == "freeze") {
    return en ? L"The game froze." : L"게임이 멈췄습니다(프리징).";
  }
  return en ? L"The game stopped working." : L"게임에 문제가 생겼습니다.";
}

std::wstring SuspectPhrase(const Lead& lead, bool en)
{
  switch (lead.type) {
    case LeadType::kMod:
      return (en ? L"Suspected mod: " : L"의심되는 모드: ") + Display(lead);
    case LeadType::kProgram:
      return (en ? L"Suspected program: " : L"의심되는 프로그램: ") + Display(lead);
    case LeadType::kCrashLogger:
    case LeadType::kGpuDriver:
      return (en ? L"Suspected cause: " : L"의심되는 원인: ") + Display(lead);
    default:
      return en ? L"The tool could not name a mod." : L"원인 모드는 특정하지 못했습니다.";
  }
}

std::wstring ActionFor(const Lead& lead, bool en)
{
  switch (lead.type) {
    case LeadType::kMod:
      if (lead.is_actively_running) {
        return en ? (L"Confirm whether " + lead.name + L" appears in the same freeze again before disabling it.")
                  : (lead.name + L" 모드를 바로 끄지 말고, 같은 프리징이 반복될 때도 이 모드가 다시 나오는지 먼저 확인하세요.");
      }
      if (lead.is_hook_framework) {
        return en ? (L"Check whether " + lead.name +
                      L" repeats, and if you manage your own list, verify its latest version and patches "
                      L"(other mods depend on it, so avoid disabling it in a modlist and share this report for help).")
                  : (lead.name +
                      L"이(가) 반복해서 나오는지 확인하고, 직접 관리 중이라면 최신 버전·호환 패치를 점검하세요"
                      L"(다른 모드들이 의존하므로 모드팩에서는 임의로 끄지 말고 리포트를 공유해 확인하세요).");
      }
      if (lead.is_plugin_file) {
        return en ? (L"Check " + lead.name +
                      L" for conflicts, missing masters, or patches first. Disabling a plugin mid-playthrough can "
                      L"break your load order or save, so if this keeps happening, share this report when asking for help.")
                  : (lead.name +
                      L" 관련 충돌이나 선행 모드·패치 누락을 먼저 확인하세요. 플러그인을 함부로 끄면 모드 배열이나 "
                      L"세이브가 꼬일 수 있으니, 같은 문제가 반복되면 이 리포트를 공유해 확인해 보세요.");
      }
      return en ? (L"First check whether " + lead.name +
                    L" shows up again if this repeats, and if you added it yourself, verify its version and "
                    L"requirements. If it came with a modlist, avoid disabling it blindly and share this report when "
                    L"asking for help.")
                : (lead.name +
                    L"이(가) 같은 상황에서 반복해서 나오는지 먼저 확인하고, 직접 추가한 모드라면 버전·선행 모드를 "
                    L"점검하세요. 모드팩 기본 모드라면 임의로 끄지 말고 이 리포트를 공유해 확인해 보세요.");
    case LeadType::kProgram:
      return en ? (L"Update or reinstall " + lead.name + L", or turn its overlay off, then play again.")
                : (lead.name + L"을(를) 업데이트하거나 다시 설치하고, 오버레이가 있다면 끈 뒤 다시 플레이해 보세요.");
    case LeadType::kCrashLogger:
      return en ? L"Don't press Crash Logger's thread dump hotkey (or turn that hotkey off in Crash Logger's settings)."
                : L"Crash Logger의 스레드 덤프 단축키를 누르지 마세요(또는 Crash Logger 설정에서 그 단축키를 끄세요).";
    case LeadType::kGpuDriver:
      return en ? L"Update or clean-install the graphics driver, then play again with frame generation and upscalers "
                  L"turned off."
                : L"그래픽 드라이버를 업데이트하거나 클린 설치한 뒤, 프레임 생성과 업스케일러를 끄고 다시 플레이해 보세요.";
    default:
      return en ? L"Share this report when asking for help." : L"도움을 요청할 때 이 리포트를 함께 공유하세요.";
  }
}

std::wstring WhyFor(const Lead& lead, std::string_view kind, bool en)
{
  const bool freeze = kind == "freeze" || kind == "loading";
  switch (lead.doubt) {
    case Doubt::kInsideMod:
      return en ? L"The game crashed inside this mod, but another mod can cause a crash that shows up here."
                : L"게임이 이 모드 안에서 튕겼지만, 다른 모드가 일으킨 문제가 여기서 드러나는 경우도 있습니다.";
    case Doubt::kNullCaller:
      return en ? L"This mod's code called an empty (null) function pointer. Whether that pointer was this mod's own "
                  L"or one another mod left empty cannot be told from the dump."
                : L"이 모드의 코드가 비어 있는(null) 함수 포인터를 불러 튕겼습니다. 그 포인터가 이 모드의 것인지, "
                  L"다른 모드가 비워 둔 것인지는 덤프만으로 알 수 없습니다.";
    case Doubt::kNullFrame:
      return en ? L"This mod's code was at the top of the call stack when the game went to an empty (null) function "
                  L"pointer, but whether this mod called it or code this mod called jumped there cannot be told from "
                  L"the dump."
                : L"빈(null) 함수 포인터로 넘어갈 때 콜스택 맨 위에 이 모드의 코드가 있었지만, 이 모드가 직접 불렀는지 "
                  L"이 모드가 부른 다른 코드에서 넘어갔는지는 덤프만으로 알 수 없습니다.";
    case Doubt::kOtherFile:
      return en ? L"The crash happened in another file and the clues point to this mod, but they are not strong enough "
                  L"to be sure."
                : L"튕긴 곳은 다른 파일이고 단서가 이 모드를 가리키지만, 확신할 만큼 강하지는 않습니다.";
    case Doubt::kConflict:
      return en ? (L"The clues are split between this mod and " + lead.conflict_name + L"; check both.")
                : (L"단서가 이 모드와 " + lead.conflict_name + L"(으)로 갈립니다. 둘 다 확인해 보세요.");
    case Doubt::kNearbyOnly:
      return freeze
        ? (en ? L"This mod was only seen nearby in memory when the game froze, which is a weak clue."
              : L"이 모드는 게임이 멈출 때 메모리 근처에서 보였을 뿐이라 약한 단서입니다.")
        : (en ? L"This mod was only seen nearby in memory when the game crashed, which is a weak clue."
              : L"이 모드는 게임이 튕길 때 메모리 근처에서 보였을 뿐이라 약한 단서입니다.");
    case Doubt::kPluginData:
      return en ? L"The game was handling something from this plugin when it crashed, but another mod working with it "
                  L"can be the real cause."
                : L"게임이 튕길 때 이 플러그인의 데이터를 처리하고 있었지만, 그 데이터를 다루던 다른 모드가 진짜 원인일 수도 있습니다.";
    case Doubt::kSharedMod:
      return en ? L"Many mods run through this one, so the problem may come from another mod."
                : L"여러 모드가 이 모드를 거쳐 동작하므로, 문제가 다른 모드에서 왔을 수도 있습니다.";
    case Doubt::kFreezeRunning:
      return en ? L"This mod was busy when the game froze, but it may only have been waiting for something else."
                : L"게임이 멈출 때 이 모드가 동작 중이었지만, 다른 무언가를 기다리고 있었을 수도 있습니다.";
    case Doubt::kMainThreadWaiter:
      return en ? L"The game's main thread was waiting in a call made from this mod. The dump alone cannot tell "
                  L"whether it was waiting for heavy work the mod started or for another thread."
                : L"게임 메인 스레드가 이 모드의 코드에서 시작된 대기에 머물러 있었습니다. 이 모드가 시작한 무거운 작업을 "
                  L"기다렸는지, 다른 스레드를 기다렸는지는 덤프만으로 알 수 없습니다.";
    case Doubt::kFreezeActivelyRunning:
      return en ? L"This mod's thread and another worker of the same kind were still running when the game froze, "
                  L"so this may have been normal work in progress."
                : L"게임이 멈췄을 때 이 모드의 스레드와 같은 종류의 다른 작업 스레드도 계속 실행 중이었기 때문에, "
                  L"평소처럼 진행 중이던 작업일 수 있습니다.";
    case Doubt::kDeadlock:
      if (!lead.conflict_name.empty()) {
        return en ? (L"Parts of the game were waiting on each other, and both this mod and " + lead.conflict_name +
                      L" were among them. The dump alone cannot tell which one is at fault, so check both.")
                  : (L"게임의 여러 작업이 서로를 기다리다 멈췄고, 이 모드와 " + lead.conflict_name +
                      L"이(가) 모두 그중에 있었습니다. 어느 쪽 문제인지는 덤프만으로 알 수 없으니 둘 다 확인해 보세요.");
      }
      return en ? L"Parts of the game were waiting on each other and this mod was one of them, but it may only have "
                  L"been waiting too."
                : L"게임의 여러 작업이 서로를 기다리다 멈췄고 이 모드도 그중 하나였지만, 이 모드 역시 기다리던 쪽일 수 있습니다.";
    case Doubt::kProgram:
      return en ? L"The game crashed inside this program, but a mod can cause a crash that shows up here."
                : L"게임이 이 프로그램 안에서 튕겼지만, 모드가 일으킨 문제가 여기서 드러나는 경우도 있습니다.";
    case Doubt::kGpu:
      return en ? L"The game was waiting on the graphics driver when it froze, but graphics mods or running out of "
                  L"video memory can look the same."
                : L"멈출 때 게임이 그래픽 드라이버를 기다리고 있었지만, 그래픽 모드나 비디오 메모리 부족도 같은 모습으로 나타납니다.";
    case Doubt::kGpuRunning:
      return en ? L"The game was running code inside the graphics driver when it froze, but graphics mods or running "
                  L"out of video memory can look the same."
                : L"멈출 때 게임이 그래픽 드라이버의 코드를 실행하고 있었지만, 그래픽 모드나 비디오 메모리 부족도 같은 모습으로 나타납니다.";
    case Doubt::kCrashLogger:
      return en ? L"Crash Logger was taking a thread dump when the game stopped, but that it got stuck is inferred, not "
                  L"seen directly."
                : L"게임이 멈출 때 Crash Logger가 스레드 덤프를 만들고 있었지만, 그 기능이 멈춘 것은 직접 본 것이 아니라 추정입니다.";
    case Doubt::kKnownIssue:
      return en ? L"This crash looks like a known problem, but another cause can look the same."
                : L"이 튕김은 알려진 문제와 모양이 같지만, 다른 원인이 같은 모양을 만들 수도 있습니다.";
    case Doubt::kModalCaller:
      return en ? L"This mod opened the window, but the window may be about another mod."
                : L"이 모드가 창을 띄웠지만, 창의 내용은 다른 모드에 대한 것일 수도 있습니다.";
    case Doubt::kModalNamed:
      return en ? L"The error window names this mod's file, but which mod opened the window was not seen."
                : L"오류 창에 이 모드의 파일 이름이 적혀 있지만, 창을 띄운 모드를 직접 확인하지는 못했습니다.";
    case Doubt::kEarlierException:
      return en ? L"This mod hit an error first, and the game crashed while that error was being handled. Whether the "
                  L"error would have been handled without that crash, or the code handling it made things worse, cannot "
                  L"be told from the dump."
                : L"이 모드에서 먼저 오류가 났고, 게임은 그 오류를 처리하는 중에 튕겼습니다. 그 오류가 원래 처리될 수 "
                  L"있었는지, 처리하던 쪽이 문제를 키웠는지는 덤프만으로 알 수 없습니다.";
    case Doubt::kHandlingEarlier:
      return en ? L"The game crashed inside this mod while it was handling an error that happened first in another "
                  L"file, and that earlier error may be the real problem."
                : L"게임은 이 모드가 다른 파일에서 먼저 난 오류를 처리하던 중에 튕겼습니다. 먼저 난 그 오류가 진짜 문제일 "
                  L"수도 있습니다.";
    default:
      return {};
  }
}

// "[Known cause] Move ... again. It can come back ..." -> "Move ... again."
std::wstring FirstSentenceWithoutTag(std::wstring text)
{
  if (!text.empty() && text.front() == L'[') {
    const auto end = text.find(L']');
    if (end != std::wstring::npos) {
      text.erase(0, end + 1);
    }
  }
  while (!text.empty() && std::iswspace(text.front())) {
    text.erase(0, 1);
  }
  const auto stop = text.find(L". ");
  if (stop != std::wstring::npos) {
    text.erase(stop + 1);
  }
  return text;
}

QuickAnswer Finish(std::string kind, const Lead& lead, bool en)
{
  QuickAnswer answer;
  answer.kind = std::move(kind);
  answer.case_id = lead.case_id;
  if (lead.type != LeadType::kNone) {
    answer.likelihood = LikelihoodId(lead.level);
    answer.likelihood_text = LikelihoodText(lead.level, en);
    answer.suspect_mod = lead.name;
    answer.suspect_file = lead.file;
    if (lead.level != i18n::ConfidenceLevel::kHigh) {
      answer.why_not_certain = WhyFor(lead, answer.kind, en);
    }
  }
  answer.headline = KindPhrase(answer.kind, en) + L" " + SuspectPhrase(lead, en);
  answer.action = ActionFor(lead, en);
  return answer;
}

// ADR-0010 addendum: the form the stuck thread held, after the doubt it
// belongs to. Never a lead: it names no mod as the cause.
void AddFreezeObjectClue(const AnalysisResult& r, bool en, QuickAnswer& answer)
{
  if (answer.why_not_certain.empty()) {
    return;
  }
  if (const auto clue = FreezeTargetObjectClue(r, en); !clue.empty()) {
    answer.why_not_certain += L" " + clue + L".";
  }
}

// ADR-0019: what the faulting instruction did, on a line of its own so it is
// there with or without a doubt line. Never a lead: it says how the game
// crashed, not which mod made it.
// ADR-0039: an earlier exception the crash came while handling goes first.
void AddFaultInstructionClue(const AnalysisResult& r, bool en, QuickAnswer& answer)
{
  answer.how_it_crashed = DescribeFaultInstructionPlain(r.fault_instruction, en);
  if (r.earlier_exception.detected) {
    const auto earlier = earlier_exception::DescribePlain(r.earlier_exception, r.exc_code, en);
    answer.how_it_crashed = answer.how_it_crashed.empty() ? earlier : earlier + L" " + answer.how_it_crashed;
  }
}

std::pair<std::wstring, std::wstring> EarlierCrashLocation(
  const AnalysisResult& r, const std::wstring& faultFile, bool en)
{
  std::wstring earlierModule = IsModModule(r, faultFile)
    ? ModLead(r, faultFile, {}, i18n::ConfidenceLevel::kLow).name : faultFile;
  std::wstring earlierLabel = earlierModule.empty() ? L""
    : (en ? L" (" : L"(") + earlierModule + L")";
  return {std::move(earlierModule), std::move(earlierLabel)};
}

void AddCrashLocationHeadline(QuickAnswer& answer, bool en)
{
  if (!answer.suspect_mod.empty()) {
    answer.headline += en
      ? L" That location is in " + answer.suspect_mod + L" (" + answer.suspect_file + L")."
      : L" 그 위치는 " + answer.suspect_mod + L"(" + answer.suspect_file + L")입니다.";
  }
}

void AddOtherCrashCaution(QuickAnswer& answer, const std::wstring& earlierModule, bool en)
{
  answer.action += en ? L" Do not treat " + earlierModule + L" from this dump as the cause of the crash."
                      : L" 덤프에 찍힌 " + earlierModule + L"은(는) 이 크래시의 원인으로 보지 마세요.";
}

QuickAnswer LaterCrashAnswer(const AnalysisResult& r, bool en)
{
  QuickAnswer answer;
  answer.kind = "crash";
  answer.case_id = "crash_logger_later_crash";
  answer.likelihood = LikelihoodId(i18n::ConfidenceLevel::kLow);
  answer.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kLow, en);

  const std::wstring_view location = r.crash_logger_exception_location;
  const auto modulePath = location.substr(0, location.rfind(L'+'));
  const auto module = BaseName(modulePath);
  if (r.crash_logger_exception_module_is_mod) {
    const auto lead = ModLead(r, module, {}, i18n::ConfidenceLevel::kLow);
    answer.suspect_mod = lead.name;
    answer.suspect_file = lead.file;
  }

  const auto& faultFile = r.fault_module_filename;
  const auto [earlierModule, earlierLabel] = EarlierCrashLocation(r, faultFile, en);
  const auto interval = CrashLoggerLaterCrashInterval(r, en);
  answer.headline = KindPhrase(answer.kind, en);
  if (en) {
    const std::wstring when = interval.empty() ? L"within a few seconds before" : interval + L" before";
    answer.headline += L" This dump captured an earlier exception" + earlierLabel +
      L" the game was handling on another thread " + when +
      L" the crash that ended the game. Crash Logger recorded that crash at " + r.crash_logger_exception_location + L".";
  } else {
    answer.headline += interval.empty()
      ? L" 이 덤프는 게임이 다른 스레드에서 처리하던 앞선 예외" + earlierLabel +
        L"를 찍었습니다. 몇 초 안에 게임을 끝낸 크래시가 났습니다."
      : L" 이 덤프는 게임을 끝낸 크래시가 아니라, 그보다 " + interval +
        L" 앞서 다른 스레드에서 나서 게임이 처리하던 예외" + earlierLabel + L"를 찍었습니다.";
    answer.headline += L" 게임을 끝낸 크래시는 Crash Logger 로그에 있습니다: " + r.crash_logger_exception_location + L".";
  }
  AddCrashLocationHeadline(answer, en);

  const auto logFile = BaseName(r.crash_logger_log_path);
  answer.action = en
    ? L"Check the relevant objects and the call stack for that crash in the Crash Logger log (" + logFile +
      L"), and share that log when asking for help."
    : L"Crash Logger 로그(" + logFile +
      L")에서 그 크래시의 관련 오브젝트와 콜스택을 확인하고, 도움을 요청할 때 그 로그를 함께 공유하세요.";
  if (!earlierModule.empty() && !SameFile(module, faultFile)) {
    AddOtherCrashCaution(answer, earlierModule, en);
  }
  answer.why_not_certain = en
    ? L"This dump does not hold the crash that ended the game, so that crash is seen only through the Crash Logger log."
    : L"이 덤프에는 게임을 끝낸 크래시가 담겨 있지 않아, 그 크래시는 Crash Logger 로그로만 봤습니다.";
  return answer;
}

// ADR-0036 addendum: the exception that reached the top-level filter while
// this one was being checked (B) has its own dump and ended the game. As for
// the later crash a Crash Logger log shows (LaterCrashAnswer), but from the
// helper's own record, on either thread, and it points to B's dump.
QuickAnswer SecondFaultAnswer(const AnalysisResult& r, bool en)
{
  const auto& second = *r.incident_second_fault;
  QuickAnswer answer;
  answer.kind = "crash";
  answer.case_id = "second_fault_crash";
  answer.likelihood = LikelihoodId(i18n::ConfidenceLevel::kLow);
  answer.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kLow, en);
  if (second.module_is_mod) {
    const auto lead = ModLead(r, second.module_filename, second.inferred_mod_name, i18n::ConfidenceLevel::kLow);
    answer.suspect_mod = lead.name;
    answer.suspect_file = lead.file;
  }

  const auto& faultFile = r.fault_module_filename;
  const auto [earlierModule, earlierLabel] = EarlierCrashLocation(r, faultFile, en);
  const auto thread = SecondFaultThread(r, en);
  const auto interval = SecondFaultInterval(r, en);
  const auto file = Utf8ToWide(second.dump_filename);
  const auto location = SecondFaultLocation(r);
  const bool anotherCrash = CrashLoggerShowsAnotherCrash(r);
  const auto logFile = BaseName(r.crash_logger_log_path);
  answer.headline = KindPhrase(answer.kind, en);
  // With another crash in the Crash Logger log, B only may have ended the game.
  if (en) {
    answer.headline += L" This dump captured an earlier exception" + earlierLabel + L" the game was handling " +
      (thread.empty() ? L"" : thread + L" ") + (interval.empty() ? L"before" : interval + L" before") +
      (anotherCrash ? L" a crash that may have ended the game. That crash (" : L" the crash that ended the game. That crash (") +
      location + L") has its own dump: " + file + L".";
  } else {
    answer.headline += L" 이 덤프는 게임을 끝낸 크래시가 아니라, 그보다 " + (interval.empty() ? L"" : interval + L" ") +
      L"앞서 " + (thread.empty() ? L"" : thread + L" ") + L"나서 게임이 처리하던 예외" + earlierLabel +
      L"를 찍었습니다. 게임을 " + (anotherCrash ? L"끝냈을 수 있는" : L"끝낸") + L" 크래시(" + location + L")의 덤프는 " +
      file + L"에 따로 남았습니다.";
  }
  AddCrashLocationHeadline(answer, en);

  answer.action = en ? L"Open " + file + L" in the viewer to see the analysis of that crash."
                     : L"뷰어에서 " + file + L" 파일을 열어 그 크래시의 분석을 확인하세요.";
  if (second.crash_logger_log_is_second) {
    answer.action += en ? L" The Crash Logger log (" + logFile + L") recorded the same crash."
                        : L" Crash Logger 로그(" + logFile + L")도 같은 크래시를 기록했습니다.";
  } else if (anotherCrash) {
    answer.action += en
      ? L" The Crash Logger log (" + logFile + L") recorded another crash (" + AnotherCrashLabel(r, en) +
          L"); check that log too."
      : L" Crash Logger 로그(" + logFile + L")에는 다른 크래시(" + AnotherCrashLabel(r, en) +
          L")가 기록됐으니 그 로그도 확인하세요.";
  }
  // The other crash may be in this dump's module: then it is not set aside.
  const std::wstring_view otherLocation = r.crash_logger_exception_location;
  const auto otherModule = BaseName(otherLocation.substr(0, otherLocation.rfind(L'+')));
  if (!earlierModule.empty() && !SameFile(second.module_filename, faultFile) &&
      !(anotherCrash && SameFile(otherModule, faultFile))) {
    AddOtherCrashCaution(answer, earlierModule, en);
  }
  answer.why_not_certain = anotherCrash
    ? (en ? L"This dump does not hold the crash that ended the game, and the Crash Logger log names another crash, so "
            L"which of the two ended the game is not certain."
          : L"이 덤프에는 게임을 끝낸 크래시가 담겨 있지 않고, Crash Logger 로그는 다른 크래시를 기록해 둘 중 어느 것이 "
            L"게임을 끝냈는지 확실하지 않습니다.")
    : (en ? L"This dump does not hold the crash that ended the game, so that crash is examined in its own dump."
          : L"이 덤프에는 게임을 끝낸 크래시가 담겨 있지 않아, 그 크래시는 따로 남은 덤프에서 확인해야 합니다.");
  return answer;
}

// ADR-0034: a mechanism alone names no mod. A separate, independently
// checked string table can now identify a script worth inspecting.
void AddMechanismWithoutLead(const AnalysisResult& r, bool en, QuickAnswer& answer)
{
  if (!answer.suspect_mod.empty() || !r.signature_match.has_value()) {
    return;
  }
  const auto& sig = *r.signature_match;
  if (sig.scope != "mechanism" || sig.headline.empty() || sig.recommendations.empty()) {
    return;
  }
  answer.case_id = "known_mechanism";
  const auto& script = r.script_evidence;
  if (sig.id == "PAPYRUS_SCRIPT_LOAD" && !script.file.empty() && r.actionable_candidates.empty()) {
    answer.case_id = "script_source";
    const auto level = script.exact ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
    answer.likelihood = LikelihoodId(level);
    answer.likelihood_text = LikelihoodText(level, en);
    answer.suspect_file = script.file;
    answer.suspect_mod = script.provider.mod.empty() ? script.file : script.provider.mod;
    auto source = script.file;
    if (!script.provider.mod.empty()) source += L" (" + script.provider.mod + L")";
    if (!script.provider.archive.empty()) source += L" · " + script.provider.archive;
    answer.headline = KindPhrase(answer.kind, en) + L" " + sig.headline +
      (en ? L" Script to check: " : L" 우선 확인할 스크립트는 ") + source + (en ? L"." : L"입니다.");
    answer.context_note = script.exact
      ? (en ? L"The string length, bytes at offset 4096 and other fragments match the dump."
            : L"문자열 길이와 4096바이트 지점의 내용, 추가 조각이 덤프와 일치합니다.")
      : (en ? L"Several nearby identifier fragments point to this file. The long string itself did not match."
            : L"주변 식별자 조각이 이 파일과 일치합니다. 긴 문자열 자체는 일치하지 않았습니다.");
    answer.why_not_certain = en
      ? L"Only the files readable now were compared. They may have changed, and old stack data can remain."
      : L"지금 읽을 수 있는 파일만 비교했습니다. 파일이 바뀌었거나 이전 작업의 흔적이 스택에 남았을 수 있습니다.";
    answer.action = en ? L"Check the version of " + script.file + L" used at the crash and any overrides for unusually long strings."
                       : L"문제 당시의 " + script.file + L" 버전과 덮어쓰기 순서를 확인하고 지나치게 긴 문자열이 있는지 살펴보세요.";
    return;
  }
  answer.headline = KindPhrase(answer.kind, en) + L" " + sig.headline + L" " + SuspectPhrase(Lead{}, en);
  answer.action = FirstSentenceWithoutTag(sig.recommendations.front());
  answer.why_not_certain = sig.why_not_certain;
}

// ADR-0012: system commit near its limit, when the answer names nobody, no
// candidate is left to check, and it has nothing of its own to try. Any other
// answer stays as it is: on a PC with a large limit 90% still leaves
// gigabytes, and most such captures had another cause. A fault inside Crash
// Logger is one: the report sends the user to the crash it was logging.
void AddMemoryPressureWithoutLead(const AnalysisResult& r, bool en, QuickAnswer& answer)
{
  if (!answer.suspect_mod.empty() || !r.actionable_candidates.empty() || answer.action != ActionFor(Lead{}, en) ||
      (r.exc_code != 0 && IsCrashLoggerModuleName(r.fault_module_filename))) {
    return;
  }
  const auto pressure = AssessMemoryPressure(r.memory);
  if (!pressure.commit_high) {
    return;
  }
  const auto percent = std::to_wstring(pressure.commit_percent);
  const auto amount = FormatGb(r.memory.commit_used_bytes, 1) + L"/" + FormatGb(r.memory.commit_limit_bytes, 1) + L" GB";
  if (!answer.context_note.empty()) {
    answer.context_note += L" ";
  }
  answer.context_note += en
    ? L"At that moment the PC had used " + percent + L"% of its memory limit (commit " + amount +
      L"). Running out of memory can crash or freeze the game with no mod at fault."
    : L"기록 당시 PC의 메모리 사용량(커밋)이 한도의 " + percent + L"%(" + amount +
      L")였습니다. 메모리가 모자라면 모드에 문제가 없어도 게임이 튕기거나 멈출 수 있습니다.";
  answer.action = MemoryShortageAction(en);
}

// ADR-0029: a graphics driver error moments before the crash. The mod the
// crash names stays named, but it is the second thing to check: with the
// graphics device gone, whatever used it next crashed. Close in time is not
// proof, and the answer says so.
void AddGpuDriverErrorBeforeCrash(const EvidenceBuildContext& ctx, bool en, QuickAnswer& answer)
{
  if (!ctx.gpuDriverErrorSecBeforeCrash) {
    return;
  }
  const std::wstring seconds = std::to_wstring(*ctx.gpuDriverErrorSecBeforeCrash);
  const std::wstring& driver = ctx.gpuDriverErrorName;
  const std::wstring& mod = answer.suspect_mod;
  answer.action = en
    ? (L"First reinstall the graphics driver cleanly and undo any GPU overclock or undervolt: the driver logged an "
        L"error (" + driver + L") " + seconds + L" s before the crash." +
        (mod.empty() ? std::wstring{}
                     : (L" If it crashes in the same place again without a driver error, suspect " + mod + L" then.")))
    : (L"먼저 그래픽 드라이버를 깨끗이 다시 설치하고 GPU 오버클럭·언더볼트를 되돌려 보세요. 튕기기 " + seconds +
        L"초 전에 그래픽 드라이버 오류(" + driver + L")가 기록됐습니다." +
        (mod.empty() ? std::wstring{}
                     : (L" 드라이버 오류 없이도 같은 곳에서 또 튕기면 그때 " + mod + L"을(를) 의심하세요.")));
  answer.why_not_certain = en
    ? L"After a graphics driver error or reset the game's graphics device can be gone, and code that uses it, in any "
      L"mod, crashes next. Being close in time does not prove the driver error is the cause, though."
    : L"그래픽 드라이버가 오류를 내거나 재시작되면 게임의 그래픽 장치가 사라져, 그 뒤 그래픽을 쓰는 코드는 어느 모드의 것이든 "
      L"튕길 수 있습니다. 다만 시각이 가깝다는 것만으로 드라이버 오류가 원인이라고 단정할 수는 없습니다.";
}

// A freeze in the graphics driver or on the GPU, with a driver error around
// it: when the error came, and that waiting does not help if the device is gone
// when the engine was polling its query. That loop sleeps and asks again
// whenever GetData fails (SkyrimSE.exe+0xE46D60 in 1.6.1170, the same code in
// 1.7.104), so it never ends then. The dump does not tell whether it is gone.
void AddGpuDriverErrorNearFreeze(
  const AnalysisResult& r, const Lead& lead, const EvidenceBuildContext& ctx, bool en, QuickAnswer& answer)
{
  if (lead.type != LeadType::kGpuDriver || !ctx.gpuDriverErrorNearFreeze) {
    return;
  }
  answer.action = en
    ? L"If it freezes again, reinstall the graphics driver cleanly and undo any GPU overclock or undervolt. If that "
      L"does not help, turn frame generation and upscalers off and compare."
    : L"또 멈추면 그래픽 드라이버를 깨끗이 다시 설치하고 GPU 오버클럭·언더볼트를 되돌려 보세요. 그래도 멈추면 프레임 "
      L"생성과 업스케일러를 끄고 비교해 보세요.";
  if (r.main_thread_wait.engine_wait_detail == "gpu_query_poll") {
    answer.action = (en
      ? L"If the game stays frozen, close it and start it again: if the driver error cost it the graphics device, it "
        L"cannot recover on its own. "
      : L"게임이 계속 멈춰 있으면 강제 종료한 뒤 다시 시작하세요. 드라이버 오류로 그래픽 장치를 잃었다면 게임은 스스로 "
        L"회복하지 못합니다. ") + answer.action;
  }
  answer.why_not_certain = DescribeGpuDriverFreezeProblem(*ctx.gpuDriverErrorNearFreeze, en) + (en
    ? L" That does not show whether the driver itself, a graphics mod such as an upscaler or frame generation, or the "
      L"GPU caused the error."
    : L" 하지만 드라이버 자체의 문제인지, 업스케일러·프레임 생성 같은 그래픽 모드나 GPU가 일으킨 오류인지는 이 기록만으로 "
      L"알 수 없습니다.");
}

bool TryNonIncidentAnswer(const AnalysisResult& r, const EvidenceBuildContext& ctx, bool en, QuickAnswer& answer)
{
  if (ctx.isFilteredCleanExit) {
    answer.kind = "clean_exit";
    answer.case_id = "clean_exit";
    if (r.clean_exit_filter_context == "late_recovery") {
      answer.headline = en ? L"An error was recorded, but the game kept running afterwards, so this is not counted as "
                             L"a crash."
                           : L"오류가 기록됐지만 게임이 그 뒤에도 계속 실행됐으므로 튕긴 것으로 보지 않습니다.";
      if (r.clean_exit_unhandled_signal_left_set) {
        // ADR-0032: the logger's record that the game did not handle it was
        // never withdrawn; a crash handler that held the thread for minutes
        // looks the same, and then the game closes much later.
        answer.action = en ? L"Nothing to do, unless the game closed with an error later in the same session; then this "
                             L"error may be why, so share this report when asking for help."
                           : L"같은 세션에서 나중에 게임이 오류로 꺼진 것이 아니라면 따로 할 일은 없습니다. 꺼졌다면 이 오류가 원인일 "
                             L"수 있으니 도움을 요청할 때 이 리포트를 공유하세요.";
      } else {
        answer.action = en ? L"Nothing to do, unless the game closed right after; then share this report when asking "
                             L"for help."
                           : L"그 직후 게임이 꺼진 것이 아니라면 따로 할 일은 없습니다. 꺼졌다면 도움을 요청할 때 이 리포트를 공유하세요.";
      }
    } else {
      answer.headline = en ? L"The game closed normally; this is not a crash."
                           : L"게임이 정상적으로 종료됐습니다(튕긴 것이 아닙니다).";
      answer.action = en ? L"Nothing to do: no mod is blamed for a normal exit."
                         : L"따로 할 일은 없습니다. 정상 종료에는 원인 모드를 지목하지 않습니다.";
    }
    return true;
  }
  if (ctx.isForcedClose) {
    // ADR-0022: no lead and no "how it crashed" line; the detail is in the
    // report for mod authors.
    answer.kind = "forced_close";
    answer.case_id = "forced_close";
    answer.headline = ForcedCloseLead(r.forced_close, en) +
      (en ? L" Saves are usually unaffected." : L" 세이브에는 보통 영향이 없습니다.");
    answer.action = en ? L"Nothing to do." : L"따로 할 일은 없습니다.";
    return true;
  }
  if (r.process_exit.detected) {
    using Initiator = ProcessExitInfo::Initiator;
    const auto& exit = r.process_exit;
    answer.kind = "process_exit_crash";
    answer.case_id = "process_exit_crash";
    if (exit.initiator == Initiator::kModule) {
      const auto caller = NameWithFile(exit.initiator_mod, exit.initiator_module);
      answer.headline = en
        ? L"An error happened while the game was closing. The call to close it came from " + caller +
          L". It may have intercepted a request to quit."
        : L"게임이 종료되는 과정에서 오류가 났습니다. 종료를 호출한 곳은 " + caller +
          L"입니다. 다른 종료 요청을 가로챈 것일 수도 있습니다.";
      answer.action = en
        ? L"Check that mod's log, settings, and required versions. If it keeps happening, share this report."
        : L"그 모드의 로그와 설정, 필요한 버전을 확인해 보세요. 되풀이되면 이 리포트를 공유하세요.";
      return true;
    }

    const std::wstring unexpectedExit = en
      ? L"If you closed the game yourself, there is nothing to do. If it closed on its own, share this report."
      : L"직접 껐다면 따로 할 일은 없습니다. 끄지 않았는데 꺼졌다면 이 리포트를 공유하세요.";
    const std::wstring existingSkyrim = en
      ? L"If a Skyrim window is already open, return to it or save and close it before restarting. "
        L"If there is no window but SkyrimSE.exe is still in Task Manager, end it there."
      : L"이미 켜진 스카이림 창이 있으면 그쪽으로 돌아가거나, 저장하고 끈 뒤 다시 켜세요. "
        L"창이 없는데 작업 관리자에 SkyrimSE.exe가 남아 있으면 그때 끝내세요.";
    if (exit.initiator == Initiator::kUnknown) {
      answer.headline = en
        ? L"An error happened while the game was closing. This dump does not show why it closed."
        : L"게임이 종료되는 도중에 난 오류입니다. 종료된 이유는 이 덤프만으로 알 수 없습니다.";
      answer.action = unexpectedExit;
      if (exit.during_startup) {
        answer.action += (en ? L" One possibility is that Skyrim was already running. "
                             : L" 다른 스카이림이 이미 켜져 있었을 수 있습니다. ") + existingSkyrim;
      }
    } else if (exit.during_startup) {
      answer.headline = en
        ? L"The game closed on its own during startup and hit an error while closing. This was not a crash during play."
        : L"게임이 켜지는 도중에 스스로 종료되면서 난 오류입니다. 플레이 중에 튕긴 CTD가 아닙니다.";
      answer.action = (en ? L"If Skyrim is already running, a second launch closes right away. "
                          : L"스카이림이 이미 켜져 있으면 새로 켠 게임은 바로 꺼집니다. ") + existingSkyrim +
        (en ? L" If it keeps happening, share this report when asking for help."
            : L" 되풀이되면 도움을 요청할 때 이 리포트를 공유하세요.");
    } else {
      answer.headline = en
        ? L"An error happened while the game was closing. This was not a crash during play. Saves are usually unaffected."
        : L"게임이 종료되는 과정에서 난 오류입니다. 플레이 중에 튕긴 CTD가 아닙니다. 세이브에는 보통 영향이 없습니다.";
      answer.action = unexpectedExit;
    }
    return true;
  }
  if (ctx.isSlowShutdown) {
    // ADR-0035: no lead and no "how it crashed" line, as for a forced close.
    answer.kind = "slow_shutdown";
    answer.case_id = "freeze_after_quit";
    answer.headline = SlowShutdownLead(r.quit_before_freeze, en);
    answer.action = en
      ? L"Nothing to do. If closing the game takes minutes every time, share this report when you ask for help: it "
        L"shows what was still running while the game closed."
      : L"따로 할 일은 없습니다. 끌 때마다 몇 분씩 걸린다면, 게임이 닫히는 동안 무엇이 돌고 있었는지 이 리포트에 "
        L"나오니 도움을 요청할 때 공유해 주세요.";
    return true;
  }
  if (ctx.isSnapshotLike && ctx.isManualCapture && ctx.wct && ctx.wct->has_capture &&
      ctx.wct->secondsSinceHeartbeat >= internal::kNotHangHeartbeatAgeSec) {
    // The game had stopped answering when the snapshot was taken, so "not a
    // freeze, nothing to do" would be wrong for a player who pressed the
    // hotkey on a stuck game; a game paused in the background looks the same.
    const std::wstring age = FormatDecimal(ctx.wct->secondsSinceHeartbeat, 0);
    answer.kind = "snapshot";
    answer.case_id = "manual_snapshot_unresponsive";
    answer.headline = en
      ? (L"This is a snapshot you took. The game had not responded for " + age + L" seconds when it was taken.")
      : (L"직접 찍은 스냅샷입니다. 찍을 당시 게임이 " + age + L"초 동안 응답하지 않았습니다.");
    answer.action = en
      ? L"If the game was stuck (a freeze or an endless loading screen), take the snapshot again while it is stuck and "
        L"its window is in front. If it was only paused or in the background, there is nothing to do."
      : L"게임이 멈춰 있었다면(프리징, 끝나지 않는 로딩) 게임 창을 앞에 둔 채 멈춘 상태에서 다시 찍어 주세요. 일시정지 중이었거나 "
        L"백그라운드였다면 따로 할 일은 없습니다.";
    return true;
  }
  if (ctx.isSnapshotLike) {
    answer.kind = "snapshot";
    answer.case_id = ctx.isManualCapture ? "manual_snapshot" : "snapshot";
    answer.headline = en ? L"This is a snapshot, not a crash or a freeze." : L"스냅샷입니다(튕김이나 멈춤이 아닙니다).";
    answer.action = ctx.isManualCapture
      ? (en ? L"Nothing to do: this is a snapshot you took, and it does not mean anything is wrong by itself."
            : L"따로 할 일은 없습니다. 직접 찍은 스냅샷이라 그것만으로 문제가 있다는 뜻은 아닙니다.")
      : (en ? L"Nothing to do: a snapshot records the game's state and does not mean anything is wrong by itself."
            : L"따로 할 일은 없습니다. 스냅샷은 게임 상태를 남긴 기록이라 그것만으로 문제가 있다는 뜻은 아닙니다.");
    return true;
  }
  return false;
}

// ADR-0054: a deadlock whose threads gave no mod to name.
void ApplyDeadlockAnswer(const AnalysisResult& r, bool en, QuickAnswer& freeze)
{
  const auto mods = WaitCycleMods(r.wait_cycle, /*withCallPath=*/true);
  freeze.likelihood = LikelihoodId(i18n::ConfidenceLevel::kMedium);
  freeze.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kMedium, en);
  freeze.headline = KindPhrase(freeze.kind, en) +
    (en ? L" Some of the game's tasks were waiting for each other, so none of them could go on (a deadlock)."
        : L" 게임의 작업 몇 개가 서로를 기다리느라 더 진행하지 못했습니다(교착 상태).") +
    (mods.empty() ? (en ? std::wstring(L" No mod was seen in those tasks.")
                        : std::wstring(L" 그 작업들에서 모드는 보이지 않았습니다."))
                  : ((en ? L" Mods seen in those tasks: " : L" 그 작업들에서 보인 모드: ") + JoinList(mods, 3, L", ") + L"."));
  freeze.action = en
    ? L"Do not remove mods only because they appear in this report. If it keeps happening, share this report when "
      L"asking for help."
    : L"이 리포트에 보인다는 이유만으로 모드를 빼지는 마세요. 계속 반복되면 도움을 요청할 때 이 리포트를 공유하세요.";
  switch (r.wait_cycle.main_thread) {
    case WaitCycleInfo::MainThread::kInCycle:
    case WaitCycleInfo::MainThread::kBehindCycle:
      freeze.why_not_certain = en
        ? L"The dump shows directly that these tasks were waiting for each other and that the game was held up by "
          L"them, but not what made them wait that way."
        : L"이 작업들이 서로를 기다렸고 게임이 거기에 걸려 멈춘 것은 덤프에서 직접 보이지만, 무엇 때문에 서로를 기다리게 "
          L"됐는지는 보이지 않습니다.";
      break;
    case WaitCycleInfo::MainThread::kNotLinked:
    case WaitCycleInfo::MainThread::kUnknown:
      freeze.why_not_certain = en
        ? L"The dump shows directly that these tasks were waiting for each other, but not that the game froze because "
          L"of them."
        : L"이 작업들이 서로를 기다린 것은 덤프에서 직접 보이지만, 게임이 그 때문에 멈췄는지는 보이지 않습니다.";
      break;
  }
}

void ApplyFreezeAnswerOverrides(const AnalysisResult& r, const Lead& lead, bool en, QuickAnswer& freeze)
{
  if (lead.case_id == "deadlock") {
    ApplyDeadlockAnswer(r, en, freeze);
  }
  using MainThread = WaitCycleInfo::MainThread;
  if (lead.doubt == Doubt::kDeadlock && !r.wait_cycle.cycles.empty() &&
      (r.wait_cycle.main_thread == MainThread::kNotLinked || r.wait_cycle.main_thread == MainThread::kUnknown)) {
    freeze.why_not_certain += en ? L" The dump also does not show that the game froze because of them."
                                 : L" 게임이 그 때문에 멈췄는지도 덤프에서 보이지 않습니다.";
  }
  if (lead.case_id == "engine_spin_nan") {
    const auto& mods = r.engine_spin.call_path_modules;
    const auto callPath = JoinCommaSeparated(mods);
    freeze.likelihood = LikelihoodId(i18n::ConfidenceLevel::kMedium);
    freeze.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kMedium, en);
    freeze.headline = KindPhrase(freeze.kind, en) +
      (en ? L" A value the game was calculating became NaN (not a number), so the engine kept repeating the same "
            L"calculation and froze."
          : L" 게임 계산 값이 숫자가 아닌 값(NaN)이 되어, 엔진이 같은 계산을 끝없이 반복하다 멈췄습니다.");
    freeze.action = en
      ? (L"If you recently added or changed any combat, animation, AI/pathing, or actor-movement mods yourself, check "
          L"those changes first; if you are using an unmodified modlist, avoid disabling mods blindly and share this "
          L"report for help." +
          (callPath.empty() ? std::wstring{}
                            : (L" The mods seen on the stuck task (" + callPath +
                                L") only called into the game there, so there is no need to remove them for this.")))
      : (L"최근에 직접 추가하거나 바꾼 모드 중 전투·애니메이션·AI/길찾기 관련 모드가 있다면 그 변경을 먼저 점검하고, "
          L"모드팩 기본 상태라면 임의로 끄지 말고 이 리포트를 공유해 보세요." +
          (callPath.empty() ? std::wstring{}
                            : (L" 멈춘 작업에서 함께 보인 모드(" + callPath +
                                L")는 게임 기능을 불렀을 뿐이라 이것 때문에 뺄 필요는 없습니다.")));
    freeze.why_not_certain = en
      ? L"The endless loop on a NaN value is seen directly in the dump, but which mod produced that value is not."
      : L"NaN 값으로 끝없이 반복한 것은 덤프에서 직접 보이지만, 그 값을 어느 모드가 만들었는지는 보이지 않습니다.";
  }
  if (lead.case_id == "engine_lock_deadlock") {
    freeze.likelihood = LikelihoodId(i18n::ConfidenceLevel::kMedium);
    freeze.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kMedium, en);
    freeze.headline = KindPhrase(freeze.kind, en) +
      (en ? L" Game threads got stuck waiting on the game engine's own locks and could never go on (a deadlock)."
          : L" 게임 스레드들이 게임 엔진 자체 잠금을 기다리다 더 진행하지 못하고 멈췄습니다(교착 상태).");
    freeze.action = en
      ? L"No mod is shown to have caused this, so do not remove mods only because they appear in this report. If it "
        L"keeps happening, look for an engine fix mod for freezes like this one for your game version, and share this "
        L"report when asking for help."
      : L"어느 모드가 일으켰다는 근거는 없으니, 이 리포트에 보인다는 이유만으로 모드를 빼지는 마세요. 계속 반복되면 지금 게임 "
        L"버전에서 이런 프리징을 고치는 엔진 수정 모드가 있는지 찾아보고, 도움을 요청할 때 이 리포트를 공유하세요.";
    freeze.why_not_certain = en
      ? L"The threads waiting on each other are seen directly in the dump, but what made them take the locks in that "
        L"order is not."
      : L"스레드들이 서로를 기다린 것은 덤프에서 직접 보이지만, 무엇 때문에 그 순서로 잠금을 잡게 됐는지는 보이지 않습니다.";
    const auto& deadlock = r.engine_lock_deadlock;
    if (deadlock.kind == "confirmed_cycle") {
      const auto readLink = std::find_if(deadlock.cycle.begin(), deadlock.cycle.end(),
        [](const auto& link) { return link.evidence == "read_scope" && link.holder_frame.has_value(); });
      if (readLink != deadlock.cycle.end()) {
        const auto frame = GameLockHolderFrameText(*readLink->holder_frame);
        freeze.why_not_certain = en
          ? L"The lock functions and lock memory show the threads waiting on each other. The lock word keeps no "
            L"reader identity, so read ownership was inferred from the thread still being inside the function that "
            L"took the lock (" + frame + L"). The dump does not show what led to that lock order."
          : L"스레드들이 서로를 기다린 것은 잠금 메모리와 잠금 함수에서 직접 보이지만, 읽기로 쥔 스레드는 잠금 메모리에 "
            L"남지 않아 그 스레드가 잠금을 잡은 함수 안(" + frame +
            L")에 있다는 것으로 추정했습니다. 무엇 때문에 그 순서로 잠금을 잡게 됐는지는 보이지 않습니다.";
      }
    }
  }
  if (r.modal_dialog_wait.detected) {
    const auto& modal = r.modal_dialog_wait;
    const std::wstring title = modal.dialog_title.empty() ? std::wstring{} : (L"(\"" + modal.dialog_title + L"\")");
    const bool named = lead.doubt == Doubt::kModalNamed;
    std::wstring opener;
    if (named) {
      opener = L" " + SuspectPhrase(lead, en);
    } else if (lead.type != LeadType::kNone) {
      opener = en ? (L" Window opened by: " + Display(lead)) : (L" 창을 띄운 모드: " + Display(lead));
    } else if (const auto files = DescribeDialogNamedFiles(modal, en); !files.empty()) {
      opener = L" " + files;
    }
    freeze.headline = KindPhrase(freeze.kind, en) +
      (en ? (L" It is waiting for an error window it opened" + (title.empty() ? title : L" " + title) +
              L" to be closed.")
          : (L" 게임이 띄운 오류 창" + title + L"이 닫히기를 기다리고 있습니다.")) +
      opener;
    const bool versionIssue = !modal.address_library_issue.empty();
    if (modal.address_library_issue == "address_library_missing") {
      // The file the window asks for is missing: installing it is the fix,
      // not updating or disabling the mod that said so.
      const std::wstring who = named ? lead.name : (en ? std::wstring(L"the mod named in the window") : std::wstring(L"창에 적힌 모드"));
      freeze.action = en
        ? (L"Install or update Address Library for SKSE Plugins for your game version (the error window says its file "
            L"was not found). If it is already installed, " + who +
            L" was built for the other edition (SE 1.5.97 or AE 1.6+): install its matching file.")
        : (L"지금 게임 버전용 Address Library for SKSE Plugins를 설치하거나 업데이트하세요(오류 창은 그 파일을 찾지 못했다는 "
            L"내용입니다). 이미 설치되어 있다면 " + who + L"이(가) 다른 판(SE 1.5.97 / AE 1.6 이상)용이니 맞는 파일로 바꾸세요.");
    } else if (named || versionIssue) {
      freeze.action = en
        ? L"Read the window the game showed (it may be behind the game window)."
        : L"게임이 띄운 오류 창(게임 창 뒤에 있을 수 있음)에 적힌 내용을 먼저 확인하세요.";
      if (named) {
        freeze.action += modal.named_module_version_issue
          ? (en ? (L" Update " + lead.name + L" to a version made for your game version.")
                : (L" " + lead.name + L" 모드를 지금 게임 버전에 맞는 버전으로 업데이트하세요."))
          : (en ? (L" Check the version and requirements for " + lead.name + L".")
                : (L" " + lead.name + L" 모드의 버전과 선행 모드를 점검하세요."));
      } else {
        freeze.action += en
          ? L" The window says the mod named there does not support your game version. Update that mod to a compatible version."
          : L" 창에 적힌 모드가 지금 게임 버전을 지원하지 않으므로, 그 모드를 게임 버전에 맞는 버전으로 업데이트하세요.";
      }
      freeze.action += en
        ? L" If you are using a modlist, avoid disabling the mod blindly and share this report when asking for help."
        : L" 모드팩을 쓰는 중이라면 임의로 끄지 말고 이 리포트를 공유해 확인해 보세요.";
    } else {
      freeze.action = en
        ? L"Read the window the game showed (it may be behind the game window); it usually names the mod with the problem."
        : L"게임이 띄운 오류 창(게임 창 뒤에 있을 수 있음)을 읽어 보세요. 보통 어떤 모드가 왜 문제인지 적혀 있습니다.";
    }
  }
  AddFreezeObjectClue(r, en, freeze);
}

}  // namespace

std::wstring MemoryShortageAction(bool en)
{
  return en
    ? L"Close other programs and enlarge the Windows page file (or let Windows manage its size), then play again. "
      L"If it keeps happening, share this report when asking for help."
    : L"다른 프로그램을 닫고 Windows 페이지 파일을 늘리거나 시스템이 관리하도록 둔 뒤 다시 플레이해 보세요. "
      L"계속 반복되면 도움을 요청할 때 이 리포트를 함께 공유하세요.";
}

std::wstring DescribePapyrusCall(const AnalysisResult& r, const PapyrusNativeCall& call, bool en)
{
  auto name = PapyrusFunctionName(call);
  if (!call.name.empty()) {
    name = call.script + L"." + name;
  } else if (!name.empty()) {
    name.insert(0, en ? L"call path: " : L"호출 경로: ");
  }
  if (!name.empty()) {
    name = L"(" + name + L")";
  }
  return en
    ? L"A Papyrus script called a function in " + r.fault_module_filename + (name.empty() ? L"" : L" " + name) +
      L", and the crash occurred inside it while using an empty value. The script may have passed None."
    : L"Papyrus 스크립트가 " + r.fault_module_filename + L"의 함수를 호출했고" + name +
      L", 그 안에서 빈 값을 사용하다가 오류가 났습니다. 스크립트가 빈 값(None)을 넘겼을 수 있습니다.";
}

std::wstring DescribeConsoleCommand(const AnalysisResult& r, bool en)
{
  if (!r.console_command_frame) {
    return {};
  }
  const std::wstring how = en ? L", typed in the console or run by a mod."
                              : L" 콘솔에 직접 입력했거나 모드가 대신 실행한 명령입니다.";
  if (const auto& file = r.console_command_module; !file.empty()) {
    const auto* suspect = FindStackSuspectForModule(r, file);
    const auto mod = NameWithFile(suspect ? suspect->inferred_mod_name : std::wstring{}, file);
    return (en ? L"The game was running a console command of " + mod
               : L"게임이 " + mod + L"의 콘솔 명령을 실행하던 중이었습니다.") + how;
  }
  const auto& command = r.console_command;
  if (command.name.empty()) {
    return (en ? L"The game was carrying out a console command" : L"게임이 콘솔 명령을 처리하던 중이었습니다.") + how;
  }
  auto name = WidenBytes(command.name);
  if (!command.alias.empty() && command.alias != command.name) {
    name += (en ? L" (" : L"(") + WidenBytes(command.alias) + L")";
  }
  return (en ? L"The game was carrying out the console command " + name
             : L"게임이 콘솔의 " + name + L" 명령을 처리하던 중이었습니다.") + how;
}

namespace {

void AddConsoleCommandNote(const AnalysisResult& r, bool en, QuickAnswer& answer)
{
  const auto note = DescribeConsoleCommand(r, en);
  if (!note.empty()) {
    answer.context_note = answer.context_note.empty() ? note : note + L" " + answer.context_note;
  }
}

// What to try for a crash inside a script call: the mods found to use the
// function, or the kind of mod to look for when the search named none.
std::wstring PapyrusCallAction(const AnalysisResult& r, const std::wstring& suspect, bool en)
{
  const auto& mods = r.script_callers.mods;
  std::wstring text;
  if (mods.empty()) {
    text = en
      ? L"Also check mods whose scripts use " + suspect + L", starting with those you recently added or updated."
      : suspect + L"의 기능을 스크립트에서 쓰는 다른 모드도 확인하세요. 최근에 추가하거나 업데이트한 모드부터 보면 됩니다.";
  } else if (mods.size() > 3) {
    const auto count = std::to_wstring(mods.size());
    text = en
      ? L"The scripts of " + count + L" installed mods call this function. Check those you recently added or updated first."
      : L"이 함수를 호출하는 스크립트가 들어 있는 모드가 " + count + L"개 있습니다. 최근에 추가하거나 업데이트한 모드부터 확인하세요.";
  } else {
    std::vector<std::wstring> names;
    for (const auto& mod : mods) names.push_back(mod.name);
    const auto list = JoinList(names, names.size(), L", ");
    text = en
      ? L"Check " + list + L" first. " + (mods.size() == 1 ? L"Its" : L"Their") + L" scripts call this function."
      : L"이 함수를 호출하는 스크립트가 들어 있는 " + list + L"부터 확인하세요.";
  }
  return text + (en
    ? L" If it came with a modlist, avoid disabling it blindly and share this report when asking for help."
    : L" 모드팩 기본 모드라면 임의로 끄지 말고 이 리포트를 공유해 확인해 보세요.");
}

}  // namespace

QuickAnswer BuildQuickAnswer(const AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  const bool en = lang == i18n::Language::kEnglish;
  QuickAnswer answer;

  if (r.crash_logger_freeze_dump_exception) {
    if (r.second_fault_lead) {
      return SecondFaultAnswer(r, en);
    }
    answer.kind = "snapshot";
    answer.case_id = "crash_logger_freeze_dump_exception";
    answer.headline = en
      ? L"This looks like an exception Crash Logger raised on its own thread while writing an automatic freeze dump. "
        L"It is most likely not a crash in game code."
      : L"Crash Logger가 자동 프리징 덤프를 쓰는 중에 자기 스레드에서 일으킨 예외로 보입니다. "
        L"게임 코드가 튕긴 기록은 아닐 가능성이 큽니다.";
    answer.action = en
      ? L"The game may have been frozen. If there is a separate freeze report, check it for what the game was waiting on. "
        L"If the game closed right after this, Crash Logger may have stalled while handling this exception; "
        L"share Crash Logger's log from the same time (crash-*.log) as well."
      : L"당시 게임은 멈춰 있었을 수 있습니다. 별도 프리징 리포트가 있다면 게임이 어디서 멈췄는지 확인하세요. "
        L"이 직후 게임이 꺼졌다면 Crash Logger가 이 예외를 처리하다 멈췄을 수 있으니, "
        L"같은 시각의 Crash Logger 로그(crash-*.log)를 함께 공유하세요.";
    return answer;
  }

  if (TryNonIncidentAnswer(r, ctx, en, answer)) {
    return answer;
  }

  // B's own dump says more than a Crash Logger log of it.
  if (r.second_fault_lead) {
    return SecondFaultAnswer(r, en);
  }
  if (r.crash_logger_later_crash) {
    return LaterCrashAnswer(r, en);
  }
  // ADR-0045: Crash Logger's own fault while it wrote an automatic freeze
  // dump; it ends the game itself when its handler then stalls.
  if (r.crash_logger_freeze_dump_fault) {
    answer.kind = "crash";
    answer.case_id = "crash_logger_freeze_dump_fault";
    answer.headline = en
      ? L"This looks like a fault Crash Logger hit on its own thread while writing an automatic freeze dump. "
        L"It is most likely not a crash in game code or another mod."
      : L"Crash Logger가 자동 프리징 덤프를 쓰는 동안 자기 스레드에서 낸 오류로 보입니다. "
        L"게임 코드나 다른 모드가 튕긴 것은 아닐 가능성이 큽니다.";
    answer.action = en
      ? L"If Crash Logger then stalls, it ends the game itself about two minutes later. Update Crash Logger to its "
        L"latest version; if this keeps happening, turn off its automatic freeze detection with "
        L"Enable Freeze Detection = false in CrashLogger.ini."
      : L"이 오류 뒤 Crash Logger가 멈추면 약 2분 뒤 스스로 게임을 끝냅니다. Crash Logger를 최신 버전으로 "
        L"업데이트하고, 계속되면 CrashLogger.ini에서 Enable Freeze Detection = false로 자동 프리징 감지를 끄세요.";
    return answer;
  }

  const bool freezePath = !ctx.hasModule && ctx.isHangLike && !r.hook_stub_race.detected;
  std::string kind = "unknown";
  if (freezePath) {
    kind = (r.freeze_analysis.state_id == "loader_stall_likely" || r.freeze_analysis.blackbox_context.loading_window)
      ? "loading"
      : "freeze";
  } else if (ctx.isCrashLike || ctx.hasModule || r.hook_stub_race.detected) {
    kind = "crash";
  } else if (ctx.isHangLike) {
    kind = "freeze";
  }

  // A known root cause with its own fix comes first, as in the summary.
  if (r.signature_match.has_value() && r.signature_match->scope == "root_cause" &&
      !r.signature_match->recommendations.empty()) {
    Lead lead;
    lead.case_id = "known_issue";
    QuickAnswer known = Finish(kind, lead, en);
    const auto level = r.signature_match->confidence_level == i18n::ConfidenceLevel::kUnknown
      ? i18n::ConfidenceLevel::kMedium
      : r.signature_match->confidence_level;
    known.likelihood = LikelihoodId(level);
    known.likelihood_text = LikelihoodText(level, en);
    // A signature may say it in its own words (a known freeze does).
    known.headline = KindPhrase(kind, en) + L" " +
      (!r.signature_match->headline.empty()
          ? r.signature_match->headline
          : (en ? L"It matches a known problem that has a known fix." : L"해결 방법이 알려진 문제와 일치합니다."));
    known.action = FirstSentenceWithoutTag(r.signature_match->recommendations.front());
    if (level != i18n::ConfidenceLevel::kHigh) {
      Lead doubt;
      doubt.doubt = Doubt::kKnownIssue;
      known.why_not_certain =
        !r.signature_match->why_not_certain.empty() ? r.signature_match->why_not_certain : WhyFor(doubt, kind, en);
    }
    if (freezePath) {
      AddFreezeObjectClue(r, en, known);
    } else {
      AddFaultInstructionClue(r, en, known);
    }
    return known;
  }

  if (r.hook_stub_race.detected) {
    const auto& race = r.hook_stub_race;
    Lead lead = ModLead(r, race.target_module, race.target_mod_name, i18n::ConfidenceLevel::kHigh);
    lead.case_id = "hook_stub_race";
    return Finish(kind, lead, en);
  }

  // ADR-0025: one save that keeps failing to load, in different places, says
  // more than the mods this one dump shows.
  if (ctx.isDamagedSaveSuspected && !freezePath) {
    Lead lead;
    lead.case_id = "damaged_save";
    QuickAnswer save = Finish(kind, lead, en);
    save.likelihood = LikelihoodId(i18n::ConfidenceLevel::kMedium);
    save.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kMedium, en);
    save.headline = KindPhrase(kind, en) + L" " + DamagedSaveLead(r.save_load, en);
    save.action = DamagedSaveAction(en);
    // Another save loading fine leans further toward this save, but a mod may
    // still fail only on its data.
    const std::wstring otherLoaded = OtherSaveLoadedSentence(r.save_load, en);
    save.why_not_certain = !otherLoaded.empty()
      ? (otherLoaded + (en ? L" A mod may still fail only on this save's data, so it is not certain."
                           : L" 그래도 어떤 모드가 이 세이브의 데이터에서만 실패하는 것일 수 있어 단정할 수는 없습니다."))
      : (en ? L"There is no record of another save loading fine, so whether only this save fails is not known."
            : L"다른 세이브를 정상적으로 불러온 기록이 없어서, 이 세이브에서만 실패하는지는 알 수 없습니다.");
    AddFaultInstructionClue(r, en, save);
    return save;
  }

  if (!freezePath) {
    if (ctx.inputOrigin != InputOrigin::kNone) {
      const auto& origin = r.actionable_candidates.front();
      if (ctx.inputOrigin == InputOrigin::kCastingSpell || ctx.inputOrigin == InputOrigin::kEffectMesh) {
        const bool mesh = ctx.inputOrigin == InputOrigin::kEffectMesh;
        const auto lead = ModLead(r, mesh ? ctx.effectMesh : ctx.spellSource, origin.mod_name, i18n::ConfidenceLevel::kLow);
        QuickAnswer crash = Finish(kind, lead, en);
        crash.case_id = mesh ? "effect_mesh" : "casting_spell";
        crash.headline = KindPhrase(kind, en) + (en ? L" Check " + Display(lead) + L" first."
                                                   : L" 먼저 확인할 모드는 " + Display(lead) + L"입니다.");
        if (mesh) {
          crash.context_note = en ? L"The game ran out of slots for transparent shapes. A shape in memory used " + ctx.effectMesh + L"."
                                  : L"게임의 반투명 도형 처리 한도를 넘었습니다. 메모리에서 확인된 도형에 " + ctx.effectMesh + L" 파일이 연결돼 있습니다.";
          crash.action = en ? L"Check this effect and other effects visible at the same time."
                            : L"이 이펙트와 동시에 화면에 표시된 다른 이펙트를 확인하세요.";
          crash.why_not_certain = en ? L"The provider was checked at analysis time and may have changed. Several effects together can exceed the limit."
                                    : L"분석 시점에 찾은 공급 모드가 사고 당시와 다를 수 있습니다. 여러 이펙트가 겹쳐 한도에 도달했을 수도 있습니다.";
        } else {
          crash.context_note = en ? L"The game crashed while finishing a cast. A spell from " + ctx.spellSource + L" was in a register."
                                  : L"게임에서 시전을 마치던 중 오류가 났습니다. 레지스터에 " + ctx.spellSource + L"의 주문이 있었습니다.";
          crash.action = en ? L"Check the spell's magic effects, projectiles and patches."
                            : L"해당 주문의 마법 효과와 발사체 설정, 관련 패치를 확인하세요.";
          crash.why_not_certain = en ? L"The register may hold another spell."
                                    : L"레지스터에 남은 주문이 실제로 시전한 주문과 다를 수 있습니다.";
        }
        AddFaultInstructionClue(r, en, crash);
        return crash;
      }
      const auto lead = ModLead(r, origin.module_filename, origin.mod_name, i18n::ConfidenceLevel::kLow);
      const auto& site = r.fault_module_filename;
      const bool event = ctx.inputOrigin == InputOrigin::kEventCaller;
      QuickAnswer crash = Finish(kind, lead, en);
      crash.case_id = event ? "event_caller" : "spell_source";
      crash.headline = KindPhrase(kind, en) + (en ? L" Check " + Display(lead) + L" first."
                                                  : L" 먼저 확인할 모드는 " + Display(lead) + L"입니다.");
      if (event) {
        crash.context_note = en
          ? lead.file + L" called the event handler in " + site + L". The crash occurred in that handler while checking a game object."
          : lead.file + L"에서 " + site + L"의 이벤트 처리 함수를 호출했습니다. 오류는 " + site + L"에서 게임 오브젝트를 확인하다가 났습니다.";
        crash.action = en
          ? L"Check whether the same action triggers the crash again and report both files together."
          : L"같은 동작에서 다시 튕기는지 확인하고, 제보할 때 두 파일 이름을 함께 적어 주세요.";
        crash.why_not_certain = en
          ? L"The event may have lacked data, or the handler may have mishandled it."
          : L"이벤트에 필요한 정보가 빠졌거나, 받는 쪽에서 정보를 잘못 처리했을 수 있습니다.";
      } else {
        crash.context_note = en
          ? L"The crash occurred in " + site + L" while casting. A spell from " + ctx.spellSource +
            L" was in memory and the matching " + lead.file + L" was on the call path."
          : L"주문 시전 중 " + site + L"에서 오류가 났습니다. " + ctx.spellSource +
            L"의 주문이 보였고, 같은 이름의 " + lead.file + L"도 호출 경로에 있었습니다.";
        crash.action = en
          ? L"Check the spell effects in " + ctx.spellSource + L" and any patches that change them."
          : ctx.spellSource + L"의 주문 효과와 이 효과를 바꾸는 패치를 확인하세요.";
        crash.why_not_certain = en
          ? L"The spell may be unrelated. The code handling it could also have failed."
          : L"발견된 주문이 이번 오류와 무관하거나 시전 처리 코드에 문제가 있을 수 있습니다.";
      }
      AddFaultInstructionClue(r, en, crash);
      return crash;
    }
    QuickAnswer crash = Finish(kind, CrashLead(r, ctx), en);
    if (!ctx.directCaller.empty() && crash.case_id == "candidate" && SameFile(crash.suspect_file, r.fault_module_filename)) {
      crash.context_note = en
        ? L"The recovered calls lead from " + ctx.directCaller + L" into " + r.fault_module_filename +
          L", where the crash occurred. Call order alone cannot identify the cause."
        : L"복원된 호출 순서를 보면 " + ctx.directCaller + L"에서 " + r.fault_module_filename +
          L"로 넘어간 뒤 오류가 났습니다. 호출 순서만으로 원인을 확정할 수 없습니다.";
    }
    if (ctx.papyrusCall && crash.context_note.empty()) {
      crash.context_note = DescribePapyrusCall(r, *ctx.papyrusCall, en);
      // Another suspect, or a second one with an equal claim, keeps its advice.
      if (SameFile(crash.suspect_file, r.fault_module_filename) &&
          (r.actionable_candidates.empty() || r.actionable_candidates.front().status_id != "conflicting")) {
        crash.case_id = "papyrus_call";
        crash.action = PapyrusCallAction(r, crash.suspect_mod, en);
        if (!crash.why_not_certain.empty()) {
          crash.why_not_certain = en
            ? crash.suspect_mod + L" may also have failed to find a value it needed. The dump does not hold the name of the script."
            : crash.suspect_mod + L" 쪽에서 필요한 값을 찾지 못했을 수도 있습니다. 호출한 스크립트의 이름은 덤프에 남지 않습니다.";
          if (!r.script_callers.mods.empty()) {
            crash.why_not_certain += en
              ? L" The scripts that call the function were found among the installed files, so another one may have made this call."
              : L" 이 함수를 호출하는 스크립트는 설치된 파일에서 찾은 것이라, 이번에 호출한 것은 다른 스크립트일 수 있습니다.";
          }
        }
      }
    }
    // A driver error moments before the crash comes first (ADR-0029); a
    // mechanism headline would not fit its action.
    if (!ctx.gpuDriverErrorSecBeforeCrash) {
      AddMechanismWithoutLead(r, en, crash);
    }
    AddConsoleCommandNote(r, en, crash);
    AddFaultInstructionClue(r, en, crash);
    AddGpuDriverErrorBeforeCrash(ctx, en, crash);
    AddMemoryPressureWithoutLead(r, en, crash);
    return crash;
  }

  const Lead lead = FreezeLead(r, ctx);
  QuickAnswer freeze = Finish(kind, lead, en);
  AddGpuDriverErrorNearFreeze(r, lead, ctx, en, freeze);
  ApplyFreezeAnswerOverrides(r, lead, en, freeze);
  AddConsoleCommandNote(r, en, freeze);
  AddMemoryPressureWithoutLead(r, en, freeze);
  return freeze;
}

void MarkSecondFaultDumpAnswer(QuickAnswer& answer, bool en)
{
  const std::wstring note = en
    ? L"This is the separate dump of an exception that reached the top-level exception filter unhandled while "
      L"Tullius was checking an earlier exception."
    : L"이 덤프는 Tullius가 앞선 예외를 확인하던 동안 처리되지 않은 채 최상위 예외 필터에 닿은 예외의 보조 덤프입니다.";
  const auto kind = KindPhrase(answer.kind, en);
  if (answer.headline.starts_with(kind)) {
    answer.headline.insert(kind.size(), L" " + note);
  } else {
    answer.headline = answer.headline.empty() ? note : note + L" " + answer.headline;
  }
}

bool MarkFreezeInHandlerAnswer(QuickAnswer& answer, bool en)
{
  const auto crashed = KindPhrase("crash", en);
  if (!answer.headline.starts_with(crashed)) {
    return false;
  }
  answer.headline.replace(0, crashed.size(), en
    ? L"The game froze while it was handling an error that can crash it."
    : L"게임이 튕길 수 있는 오류를 처리하다가 멈췄습니다(프리징).");
  // The other sentences describe the error, in a crash's words.
  const std::wstring note = en
    ? L"Where this report says the game crashed, it means the moment of that error."
    : L"이 리포트에서 튕겼다는 말은 그 오류가 난 순간을 뜻합니다.";
  answer.context_note = answer.context_note.empty() ? note : note + L" " + answer.context_note;
  return true;
}

}  // namespace skydiag::dump_tool::internal
