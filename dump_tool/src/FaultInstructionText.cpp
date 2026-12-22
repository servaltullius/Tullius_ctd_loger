#include "FaultInstruction.h"
#include "FaultInstructionPriv.h"
#include "Utf.h"

namespace skydiag::dump_tool {
namespace {

using fault_instruction::Hex;

std::wstring HexW(std::uint64_t value)
{
  return WidenBytes(Hex(value));
}

// "[rax+0x10]" from "qword ptr [rax+0x10]".
std::wstring Bracket(const FaultInstructionInfo& info)
{
  const auto at = info.operand.find('[');
  return WidenBytes(at == std::string::npos ? info.operand : info.operand.substr(at));
}

std::wstring Bytes(std::uint8_t size, bool en)
{
  if (en) {
    return std::to_wstring(size) + (size == 1u ? L" byte" : L" bytes");
  }
  return std::to_wstring(size) + L"바이트";
}

// "r8 (0x21509A50000) + r9 (0x689AC) × 8 + 0x10".
std::wstring AddressExpression(const FaultInstructionInfo& info)
{
  std::wstring text;
  if (!info.base_register.empty()) {
    text = WidenBytes(info.base_register) + L" (" + HexW(info.base_value) + L")";
  }
  if (!info.index_register.empty()) {
    text += (text.empty() ? L"" : L" + ") + WidenBytes(info.index_register) + L" (" + HexW(info.index_value) + L")";
    if (info.scale != 1u) {
      text += L" × " + std::to_wstring(info.scale);
    }
  }
  if (info.displacement != 0) {
    const bool negative = info.displacement < 0;
    const auto magnitude = negative ? (0ull - static_cast<std::uint64_t>(info.displacement))
                                    : static_cast<std::uint64_t>(info.displacement);
    text += (text.empty() ? (negative ? L"-" : L"") : (negative ? L" - " : L" + ")) + HexW(magnitude);
  }
  return text;
}

// ADR-0034: the text that overwrote the pointer, and where to look for it.
std::wstring OverwrittenTextSentence(const FaultInstructionInfo& info, bool en)
{
  if (info.overwritten_text.empty()) {
    return {};
  }
  const std::wstring reg = WidenBytes(info.overwritten_text_register);
  const std::wstring text = WidenBytes(info.overwritten_text);
  return en ? (L" Read as bytes, the value of " + reg + L" is the text \"" + text +
                L"\": a string seems to have overwritten the pointer. Searching the mods' files for this text can find "
                L"the file it came from (a script, a settings file).")
            : (L" " + reg + L" 값을 바이트로 읽으면 글자 \"" + text +
                L"\"입니다. 글(문자열)이 포인터 자리를 덮어쓴 것으로 보입니다. 모드 폴더의 파일에서 이 글을 찾으면 그 글이 "
                L"나온 파일(스크립트, 설정 파일 등)을 알 수 있습니다.");
}

// ADR-0050: what a function table outside every module says of its object.
std::wstring ObjectTableSentence(const FaultInstructionInfo& info, bool en)
{
  if (info.object_table_register.empty()) {
    return {};
  }
  const std::wstring table = WidenBytes(info.object_table_register) + L"=" + HexW(info.object_table_address);
  return en ? (L" That call takes the function from the table (vtable) its object points to. The tables of the game's "
               L"objects are in the game's or a mod's file, but this address (" + table +
                L") was in data memory of no file: the object had probably been freed already or overwritten with other "
                L"data.")
            : (L" 이 호출은 오브젝트가 가리키는 함수 표(vtable)에서 부를 함수를 꺼냅니다. 게임 오브젝트의 함수 표는 게임이나 "
               L"모드의 파일 안에 있는데, 이 주소(" + table +
                L")는 어느 파일에도 속하지 않는 데이터 메모리였습니다. 이미 지워졌거나 다른 데이터로 덮어써진 오브젝트를 썼을 "
                L"가능성이 큽니다.");
}

}  // namespace

std::wstring DescribeFaultInstruction(const FaultInstructionInfo& info, std::wstring_view location, bool en)
{
  if (info.verdict.empty()) {
    return {};
  }
  const std::wstring loc(location);
  const std::wstring address = HexW(info.address);
  const std::wstring callSite = info.call_site.empty()
    ? std::wstring{}
    : (en ? (L" The call was made at " + info.call_site + L" (" + WidenBytes(info.call_instruction) + L").")
          : (L" 호출한 곳은 " + info.call_site + L"(" + WidenBytes(info.call_instruction) + L")입니다.")) +
      ObjectTableSentence(info, en);
  if (info.verdict == "null_jump" && !info.object_table_register.empty()) {
    return (en ? (L"The code tried to run instructions at " + address +
                   L": it called a function through an empty (null) pointer.")
               : (L"코드가 " + address + L" 주소의 명령을 실행하려 했습니다. 비어 있는(null) 함수 포인터로 함수를 불렀다는 "
                   L"뜻입니다.")) +
      callSite;
  }
  if (info.verdict == "null_jump") {
    return (en ? (L"The code tried to run instructions at " + address +
                   L": it called a function through an empty (null) pointer, for example a function of an object that "
                   L"was already gone or never created.")
               : (L"코드가 " + address + L" 주소의 명령을 실행하려 했습니다. 비어 있는(null) 함수 포인터로 함수를 불렀다는 "
                   L"뜻입니다. 예를 들어 이미 사라졌거나 만들어진 적 없는 오브젝트의 함수입니다.")) +
      callSite;
  }
  if (info.verdict == "bad_jump" && info.target_state == "freed") {
    // The caller may only have used the address, possibly another plugin's
    // hook it kept as the original function. Whose hook it was comes only
    // from the helper's record while the game ran (ADR-0024), which cannot
    // tell whether that plugin or the caller needs the fix.
    std::wstring callerNote;
    if (!info.freed_hook_stub_target.empty()) {
      callerNote = en
        ? (L" The helper had recorded that address while the game ran: a hook jump that went to " +
           info.freed_hook_stub_target + L", so the freed code was " + info.freed_hook_owner +
           L"'s hook, called after it was freed. The record does not show whether that plugin or the caller "
           L"needs the fix.")
        : (L" Helper가 게임 중에 그 주소를 기록해 두었습니다. " + info.freed_hook_stub_target +
           L"(으)로 가는 후킹 점프 코드였으므로, 해제된 코드는 " + info.freed_hook_owner +
           L"의 후킹이고, 해제된 뒤에 호출됐습니다. 그 플러그인과 호출한 쪽 중 어느 쪽을 고쳐야 하는지는 기록으로 알 수 "
           L"없습니다.");
    } else if (!info.freed_hook_owner.empty()) {
      callerNote = en
        ? (L" The helper had recorded that memory while the game ran: its hook jumps went to " + info.freed_hook_owner +
           L", so the freed code was most likely " + info.freed_hook_owner + L"'s hook.")
        : (L" Helper가 게임 중에 그 메모리를 기록해 두었습니다. 그 안의 후킹 점프 코드가 " + info.freed_hook_owner +
           L"(으)로 갔으므로, 해제된 코드는 " + info.freed_hook_owner + L"의 후킹일 가능성이 높습니다.");
    } else if (!info.call_site.empty()) {
      callerNote = en
        ? L" The caller may only have used that address (for example another plugin's hook it kept as the original "
          L"function); the dump does not show who freed the code."
        : L" 호출한 쪽은 그 주소(예: 다른 플러그인이 건 훅을 원래 함수로 알고 저장해 둔 주소)를 불렀을 뿐일 수 있고, 누가 "
          L"코드를 해제했는지는 덤프로 알 수 없습니다.";
    }
    return (en ? (L"The code tried to run instructions at " + address +
                   L", but no memory was allocated there: it jumped into memory that had been freed (for example a "
                   L"hook stub that was removed).")
               : (L"코드가 " + address + L" 주소의 명령을 실행하려 했지만 그곳에는 할당된 메모리가 없었습니다. 해제된 "
                   L"메모리(예: 제거된 후킹 코드)로 이동했다는 뜻입니다.")) +
      callSite + callerNote;
  }
  if (info.verdict == "bad_jump" && info.target_state == "not_executable") {
    return (en ? (L"The code tried to run instructions at " + address +
                   L", which is memory holding data, not code (it is not executable): it called or jumped through a "
                   L"function pointer or return address that pointed at data.")
               : (L"코드가 " + address + L" 주소의 명령을 실행하려 했지만 그곳은 실행할 수 없는 데이터 메모리입니다. "
                   L"데이터를 가리키는 잘못된 함수 포인터나 반환 주소로 호출하거나 이동했다는 뜻입니다.")) +
      callSite;
  }
  if (info.verdict == "bad_jump") {
    return (en ? (L"The code tried to run instructions at " + address +
                   L", which is not code: it called or jumped through a function pointer or return address that was "
                   L"wrong (freed or corrupted).")
               : (L"코드가 " + address + L" 주소의 명령을 실행하려 했지만 그곳은 코드가 아닙니다. 잘못된(해제됐거나 "
                   L"망가진) 함수 포인터나 반환 주소로 호출하거나 이동했다는 뜻입니다.")) +
      callSite;
  }

  const bool write = info.access == "write";
  if (info.verdict == "address_only") {
    std::wstring text = en
      ? ((loc.empty() ? L"The code" : (L"The code at " + loc)) + (write ? L" tried to write" : L" tried to read") +
          L" memory at " + address + L" and could not.")
      : ((loc.empty() ? L"코드가 " : (loc + L"의 코드가 ")) + address + (write ? L" 주소에 메모리를 쓰려다" : L" 주소의 메모리를 읽으려다") +
          L" 실패했습니다.");
    if (info.address < kNullPageEnd) {
      text += en ? L" An address this close to 0 usually means a null pointer: an object that was already gone or never "
                   L"created."
                 : L" 0에 가까운 주소는 보통 null 포인터, 즉 이미 사라졌거나 만들어진 적 없는 오브젝트를 썼다는 뜻입니다.";
    }
    return text;
  }

  const std::wstring mnemonic = WidenBytes(info.mnemonic);
  const std::wstring subject = en ? ((loc.empty() ? L"The instruction" : (L"The instruction at " + loc)) + L" (" + mnemonic + L")")
                                  : ((loc.empty() ? L"예외가 난 명령어" : (loc + L"의 명령어")) + L"(" + mnemonic + L")");
  const std::wstring bracket = Bracket(info);
  const std::wstring ea = HexW(info.effective_address);
  const std::wstring base = WidenBytes(info.base_register);
  const std::wstring size = Bytes(info.access_size, en);
  const bool call = info.mnemonic == "call";

  if (info.verdict == "misaligned") {
    const std::wstring align = std::to_wstring(info.access_size >= 32u ? 32u : 16u);
    return en ? (subject + L" needs an address aligned to " + align + L" bytes, but " + bracket + L" was " + ea +
                  L": the data was not aligned.")
              : (subject + L"는 " + align + L"바이트 단위로 정렬된 주소가 필요한데 " + bracket + L"의 주소가 " + ea +
                  L"였습니다(정렬되지 않은 데이터).");
  }
  if (info.verdict == "stack") {
    return en ? (subject + L" tried to use the stack at " + ea + L" (rsp was " + HexW(info.base_value) +
                  L"), where there was no memory: the stack pointer was broken.")
              : (subject + L"가 스택 " + ea + L"(rsp " + HexW(info.base_value) +
                  L")를 쓰려 했지만 메모리가 없었습니다. 스택 포인터가 망가졌다는 뜻입니다.");
  }

  // What the instruction tried to do with the operand.
  std::wstring tried;
  if (info.branch_through_memory) {
    tried = en ? (L" tried to read the address " + std::wstring(call ? L"of the function to call" : L"to jump to") +
                   L" from " + bracket)
               : (L"가 " + bracket + (call ? L"에서 호출할 함수 주소를 읽으려 했는데" : L"에서 이동할 주소를 읽으려 했는데"));
  } else if (write) {
    tried = en ? (L" tried to write " + size + L" to " + bracket) : (L"가 " + bracket + L"에 " + size + L"를 쓰려 했는데");
  } else {
    tried = en ? (L" tried to read " + size + L" from " + bracket) : (L"가 " + bracket + L"에서 " + size + L"를 읽으려 했는데");
  }
  if (info.verdict == "fixed_address") {
    return en ? (subject + (write ? L" tried to write " + size + L" to" : L" tried to read " + size + L" from") +
                  L" the fixed address " + ea + (write ? L"; that memory could not be written." : L"; there was no readable memory there."))
              : (subject + L"가 고정 주소 " + ea + (write ? L"에 " + size + L"를 쓰려 했지만 쓸 수 있는 메모리가 없었습니다."
                                                             : L"에서 " + size + L"를 읽으려 했지만 그곳에 읽을 수 있는 메모리가 없었습니다."));
  }
  if (info.verdict == "null_pointer") {
    const bool zero = info.base_value == 0u;
    if (en) {
      return subject + tried + L", and " + base + (zero ? L" was 0" : (L" was " + HexW(info.base_value) + L", an address near 0")) +
        (call ? L": it called a function of an object that was already gone or never created (a null pointer)."
              : L": it used an object that was already gone or never created (a null pointer).");
    }
    return subject + tried + L" " + base + (zero ? L"가 0이었습니다." : (L"가 0에 가까운 " + HexW(info.base_value) + L"였습니다.")) +
      (call ? L" 이미 사라졌거나 만들어진 적 없는 오브젝트의 함수를 부르려 했다는 뜻입니다(null 포인터)."
            : L" 이미 사라졌거나 만들어진 적 없는 오브젝트를 썼다는 뜻입니다(null 포인터).");
  }
  if (info.verdict == "noncanonical") {
    const bool baseIsBad = !info.base_register.empty() && !IsCanonicalX64Address(info.base_value);
    if (en) {
      const std::wstring what = baseIsBad ? (base + L" was " + HexW(info.base_value))
                                          : (L"the address was " + ea + L" (" + AddressExpression(info) + L")");
      return subject + tried + L", and " + what +
        L", which cannot be a memory address: the pointer had been overwritten with other data (corrupted memory)." +
        OverwrittenTextSentence(info, en);
    }
    const std::wstring what = baseIsBad ? (base + L"가 " + HexW(info.base_value))
                                        : (L"주소가 " + ea + L"(" + AddressExpression(info) + L")");
    return subject + tried + L" " + what +
      L"였습니다. 이 값은 메모리 주소가 될 수 없으므로 포인터 자리가 다른 데이터로 덮어써졌다는 뜻입니다(메모리 손상)." +
      OverwrittenTextSentence(info, en);
  }
  const std::wstring noMemory = en
    ? (write ? (L"memory at " + ea + L" could not be written (read-only or not there)")
             : (L"there was no readable memory at " + ea))
    : (write ? (ea + L"에는 쓸 수 있는 메모리가 없었습니다(읽기 전용이거나 없는 메모리).")
             : (ea + L"에는 읽을 수 있는 메모리가 없었습니다."));
  if (info.verdict == "bad_index") {
    const std::wstring index = WidenBytes(info.index_register);
    return en ? (subject + tried + L"; the address is " + AddressExpression(info) + L", and " + noMemory +
                  L": the index (" + index + L") was probably out of range, or the pointer was wrong.")
              : (subject + tried + L" 주소는 " + AddressExpression(info) + L"이고 " + noMemory +
                  L" 인덱스(" + index + L")가 범위를 벗어났거나 포인터가 잘못됐을 가능성이 큽니다.");
  }
  // bad_pointer
  if (!info.base_value_form.empty()) {
    // ADR-0033: the value is no address but a form's FormID.
    return en ? (subject + tried + L", and " + base + L" was " + HexW(info.base_value) + L"; " + noMemory +
                  L". That value is the FormID of a form in this game, " + info.base_value_form +
                  L": a FormID may have been used where a pointer to a form belongs.")
              : (subject + tried + L" " + base + L"가 " + HexW(info.base_value) + L"였고 " + noMemory +
                  L" 이 값은 이 게임에 있는 폼 " + info.base_value_form +
                  L"의 FormID와 같습니다. 폼을 가리키는 포인터 자리에 FormID가 들어갔을 수 있습니다.");
  }
  return en ? (subject + tried + L", and " + base + L" was " + HexW(info.base_value) + L"; " + noMemory +
                L": the object was probably freed already, or the pointer is corrupted.")
            : (subject + tried + L" " + base + L"가 " + HexW(info.base_value) + L"였고 " + noMemory +
                L" 오브젝트가 이미 해제됐거나 포인터가 망가졌을 가능성이 큽니다.");
}

std::wstring DescribeFaultInstructionPlain(const FaultInstructionInfo& info, bool en)
{
  const auto& v = info.verdict;
  if (v == "null_pointer") {
    if (info.mnemonic == "call") {
      return en ? L"It crashed calling a function of an object that was already gone or never created (a null pointer)."
                : L"이미 사라졌거나 만들어진 적 없는 오브젝트의 함수를 부르다가 튕겼습니다(null 포인터).";
    }
    return en ? L"It crashed while using an object that was already gone or never created (a null pointer)."
              : L"이미 사라졌거나 만들어진 적 없는 오브젝트를 쓰다가 튕겼습니다(null 포인터).";
  }
  if (v == "bad_pointer" && !info.base_value_form.empty()) {
    return en ? L"It seems to have crashed using a form's FormID (its number) as if it were a pointer."
              : L"폼의 번호(FormID)를 포인터처럼 쓰다가 튕긴 것으로 보입니다.";
  }
  if (v == "bad_pointer") {
    return en ? L"It crashed while using memory that was already freed, or a broken pointer."
              : L"이미 해제된 메모리나 망가진 포인터를 쓰다가 튕겼습니다.";
  }
  if (v == "bad_index") {
    return en ? L"It crashed using a position outside a list or table (a wrong index), or a broken pointer."
              : L"목록이나 표의 범위를 벗어난 위치(잘못된 인덱스)나 망가진 포인터를 쓰다가 튕겼습니다.";
  }
  if (v == "noncanonical" && !info.overwritten_text.empty()) {
    const std::wstring text = WidenBytes(info.overwritten_text);
    return en ? (L"It crashed on a pointer that text (\"" + text + L"\") had overwritten (corrupted memory).")
              : (L"포인터 자리를 글(\"" + text + L"\")이 덮어썼고, 그 값을 주소로 쓰다가 튕겼습니다(메모리 손상).");
  }
  if (v == "noncanonical") {
    return en ? L"It crashed on a pointer that had been overwritten with other data (corrupted memory)."
              : L"다른 데이터로 덮어써진 포인터를 쓰다가 튕겼습니다(메모리 손상).";
  }
  if (!info.object_table_register.empty() && info.target_state != "freed") {
    return en ? L"It seems to have crashed calling a function of an object that was already freed or overwritten with "
                L"other data."
              : L"이미 지워졌거나 다른 데이터로 덮어써진 오브젝트의 함수를 부르다가 튕긴 것으로 보입니다.";
  }
  if (v == "null_jump") {
    return en ? L"It crashed calling a function through an empty (null) pointer."
              : L"비어 있는(null) 함수 포인터로 함수를 부르다가 튕겼습니다.";
  }
  if (v == "bad_jump" && info.target_state == "freed") {
    if (!info.freed_hook_owner.empty()) {
      return en ? (L"It crashed jumping into a hook of " + info.freed_hook_owner + L" that had been freed.")
                : (L"해제된 " + info.freed_hook_owner + L"의 후킹 코드로 이동하다가 튕겼습니다.");
    }
    return en ? L"It crashed jumping into memory that had been freed (for example a hook stub that was removed)."
              : L"해제된 메모리(예: 제거된 후킹 코드)로 이동하다가 튕겼습니다.";
  }
  if (v == "bad_jump" && info.target_state == "not_executable") {
    return en ? L"It crashed jumping to data instead of code (a broken function pointer)."
              : L"코드가 아닌 데이터 주소로 이동하다가 튕겼습니다(망가진 함수 포인터).";
  }
  if (v == "bad_jump") {
    return en ? L"It crashed jumping to an address that is not code (a broken function pointer)."
              : L"코드가 아닌 주소로 이동하다가 튕겼습니다(망가진 함수 포인터).";
  }
  return {};
}

std::string FaultInstructionReportText(const FaultInstructionInfo& info)
{
  if (info.verdict.empty()) {
    return {};
  }
  std::string text;
  if (info.mnemonic.empty()) {
    text = "execute " + Hex(info.address);
    if (!info.target_state.empty()) {
      text += " (" + info.target_state + ")";
    }
    if (!info.call_instruction.empty()) {
      text += ", from " + info.call_instruction;
    }
    if (!info.object_table_register.empty()) {
      text += ", " + info.object_table_register + "=" + Hex(info.object_table_address) + " (no module)";
    }
  } else {
    text = info.mnemonic + " " + info.operand + " (" + info.bytes + "), " + info.access + " " + Hex(info.address);
    if (!info.base_register.empty()) {
      text += ", " + info.base_register + "=" + Hex(info.base_value);
    }
    if (!info.index_register.empty()) {
      text += ", " + info.index_register + "=" + Hex(info.index_value);
    }
  }
  return text + " -> " + info.verdict;
}

}  // namespace skydiag::dump_tool
