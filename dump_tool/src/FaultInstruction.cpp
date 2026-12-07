#include "FaultInstruction.h"
#include "FaultInstructionPriv.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <initializer_list>
#include <utility>

namespace skydiag::dump_tool {
namespace {

using fault_instruction::kRsp;

std::string BytesText(const std::uint8_t* code, std::size_t length)
{
  std::string text;
  std::array<char, 4> buf{};
  for (std::size_t i = 0; i < length; ++i) {
    std::snprintf(buf.data(), buf.size(), "%02X", static_cast<unsigned>(code[i]));
    text += (i == 0 ? "" : " ");
    text += buf.data();
  }
  return text;
}

bool Reads(X64MemoryAccess access)
{
  return access == X64MemoryAccess::kRead || access == X64MemoryAccess::kReadWrite;
}

bool Writes(X64MemoryAccess access)
{
  return access == X64MemoryAccess::kWrite || access == X64MemoryAccess::kReadWrite;
}

}  // namespace

FaultInstructionInfo ExplainFaultInstruction(const FaultRecord& fault, const std::uint8_t* code, std::size_t codeSize)
{
  FaultInstructionInfo info{};
  const auto kind = fault.access_kind;
  if (kind != kAccessViolationRead && kind != kAccessViolationWrite && kind != kAccessViolationExecute) {
    return info;
  }
  info.address = fault.address;

  // Fetching the instruction itself faulted: the CPU was sent somewhere that
  // is not code. The exception record says so; no code bytes are needed.
  if (kind != kAccessViolationWrite && fault.address == fault.exception_address) {
    info.access = "execute";
    info.verdict = fault.address < kNullPageEnd ? "null_jump" : "bad_jump";
    return info;
  }
  if (kind == kAccessViolationExecute) {
    return FaultInstructionInfo{};
  }

  const auto insn = DecodeX64Instruction(code, codeSize);
  if (!insn || !insn->has_memory) {
    return FaultInstructionInfo{};  // unknown, or nothing it could have faulted on
  }
  const bool noAddressGp = fault.address == kAccessViolationNoAddress;
  X64Instruction effectiveInsn = *insn;
  // A general-protection fault carries no address and Windows always reports
  // ExceptionInformation[0] as read (0) even for stores (mov [rbx+rax], 0 or
  // a misaligned movaps store), so pure stores take write from the instruction.
  bool write = noAddressGp
    ? (effectiveInsn.access == X64MemoryAccess::kWrite)
    : (kind == kAccessViolationWrite);
  if (effectiveInsn.has_second_memory) {
    if (!noAddressGp) {
      if (write) {
        effectiveInsn.memory = effectiveInsn.second_memory;
      }
    } else if (fault.has_registers) {
      const std::uint64_t span = std::max<std::uint64_t>(effectiveInsn.access_size, 1u);
      const auto eaSrc = X64EffectiveAddress(effectiveInsn, fault.exception_address, fault.registers);
      X64Instruction dstInsn = effectiveInsn;
      dstInsn.memory = effectiveInsn.second_memory;
      const auto eaDst = X64EffectiveAddress(dstInsn, fault.exception_address, fault.registers);
      const bool srcBad = eaSrc && (!IsCanonicalX64Address(*eaSrc) || !IsCanonicalX64Address(*eaSrc + span - 1u));
      const bool dstBad = eaDst && (!IsCanonicalX64Address(*eaDst) || !IsCanonicalX64Address(*eaDst + span - 1u));
      if (!srcBad && dstBad) {
        write = true;
        effectiveInsn.memory = effectiveInsn.second_memory;
      }
    }
  }
  info.access = write ? "write" : "read";
  info.mnemonic = effectiveInsn.mnemonic;
  info.operand = FormatX64MemoryOperand(effectiveInsn);
  info.bytes = BytesText(code, effectiveInsn.length);
  info.access_size = effectiveInsn.access_size;
  info.branch_through_memory = effectiveInsn.branch_through_memory;
  info.displacement = effectiveInsn.memory.displacement;
  info.verdict = "address_only";

  const auto unexplained = [&]() {
    // A general-protection fault has no address to state.
    return noAddressGp ? FaultInstructionInfo{} : info;
  };
  // A general-protection fault carries no address and is reported as a read
  // whatever the instruction does (a movaps store to a misaligned stack slot
  // too), so its kind is not held against the instruction.
  const bool kindFits = noAddressGp ||
    (write ? Writes(effectiveInsn.access) : Reads(effectiveInsn.access));
  if (!fault.has_registers || !kindFits) {
    return unexplained();
  }
  const auto ea = X64EffectiveAddress(effectiveInsn, fault.exception_address, fault.registers);
  if (!ea) {
    return unexplained();
  }
  const std::uint64_t span = std::max<std::uint64_t>(effectiveInsn.access_size, 1u);
  const std::uint64_t alignBytes = effectiveInsn.access_size >= 32u ? 32u : 16u;
  std::string verdict;
  if (fault.address == kAccessViolationNoAddress) {
    if (!IsCanonicalX64Address(*ea) || !IsCanonicalX64Address(*ea + span - 1u)) {
      verdict = "noncanonical";
    } else if (effectiveInsn.requires_alignment && (*ea % alignBytes) != 0u) {
      verdict = "misaligned";
    } else {
      return FaultInstructionInfo{};
    }
  } else if (fault.address < *ea || fault.address - *ea >= span) {
    return unexplained();
  }

  info.address_matches = true;
  info.effective_address = *ea;
  const auto& m = effectiveInsn.memory;
  if (m.base >= 0) {
    info.base_register = X64RegisterName(m.base);
    info.base_value = fault.registers[static_cast<std::size_t>(m.base)];
  }
  if (m.index >= 0) {
    info.index_register = X64RegisterName(m.index);
    info.index_value = fault.registers[static_cast<std::size_t>(m.index)];
    info.scale = m.scale;
  }
  if (verdict.empty()) {
    const std::uint64_t scaledIndex = m.index >= 0 ? info.index_value * m.scale : 0u;
    const bool bigIndex = m.index >= 0 && scaledIndex >= kNullPageEnd && (0ull - scaledIndex) >= kNullPageEnd;
    // An rsp operand with a large index is a wrong index into a local array,
    // not a broken stack; an index with no base (a table at a fixed address)
    // is the index's address, not a fixed one.
    if (insn->stack_slot || (m.base == kRsp && !bigIndex)) {
      verdict = "stack";
    } else if (m.base >= 0 && info.base_value < kNullPageEnd && bigIndex && m.scale == 1u) {
      // [small + large], unscaled: which register is the pointer is only the
      // encoding's order, and the address is not near 0. State the address.
      verdict = "address_only";
    } else if (m.base >= 0 && info.base_value < kNullPageEnd) {
      verdict = "null_pointer";
    } else if (bigIndex || (m.base < 0 && m.index >= 0)) {
      verdict = "bad_index";
    } else if (m.base >= 0) {
      verdict = "bad_pointer";
    } else {
      verdict = "fixed_address";
    }
  }
  if (verdict == "noncanonical") {
    // ADR-0034: a register holding text says what overwrote the pointer.
    const std::pair<const std::string*, std::uint64_t> registers[] = {
      { &info.base_register, info.base_value },
      { &info.index_register, info.index_value },
    };
    for (const auto& [name, value] : registers) {
      if (name->empty()) {
        continue;
      }
      if (auto text = RegisterValueAsText(value)) {
        info.overwritten_text_register = *name;
        info.overwritten_text = std::move(*text);
        break;
      }
    }
  }
  info.verdict = std::move(verdict);
  return info;
}

std::optional<std::string> RegisterValueAsText(std::uint64_t value)
{
  const auto byteAt = [value](std::size_t i) { return static_cast<std::uint8_t>(value >> (8u * i)); };
  const auto isText = [](std::uint8_t c) { return c >= 0x20u && c <= 0x7Eu; };
  // 8 ASCII characters, else 4 UTF-16 ones (each followed by a zero byte).
  for (const std::size_t stride : { std::size_t{ 1 }, std::size_t{ 2 } }) {
    std::string text;
    for (std::size_t i = 0; i < 8u; i += stride) {
      if (!isText(byteAt(i)) || (stride == 2u && byteAt(i + 1u) != 0u)) {
        text.clear();
        break;
      }
      text.push_back(static_cast<char>(byteAt(i)));
    }
    if (!text.empty()) {
      return text;
    }
  }
  return std::nullopt;
}

namespace {

// Every call instruction that ends at the end of before (before[size-1] is
// the byte just below a return address), shortest first, until visit
// returns true. Returns whether a visit did.
template <typename Visit>
bool AnyCallEndingAt(const std::uint8_t* before, std::size_t size, Visit&& visit)
{
  if (!before) {
    return false;
  }
  const std::size_t longest = std::min(size, kMaxX64InstructionBytes);
  for (std::size_t length = 2; length <= longest; ++length) {
    const auto insn = DecodeX64Instruction(before + (size - length), length);
    if (insn && insn->is_call && insn->length == length && visit(*insn, length)) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool EndsWithCall(const std::uint8_t* before, std::size_t size)
{
  return AnyCallEndingAt(before, size, [](const X64Instruction&, std::size_t) { return true; });
}

std::optional<ResumedCallerFrame> ResumeAtCallerOfNullJump(std::uint64_t rsp, const NullJumpCallerChecks& checks)
{
  if (rsp == 0 || rsp > ~std::uint64_t{ 0 } - 8u || !checks.readQword || !checks.isCode || !checks.codeBefore) {
    return std::nullopt;
  }
  const auto returnAddress = checks.readQword(rsp);
  if (!returnAddress || *returnAddress < kNullPageEnd || !checks.isCode(*returnAddress)) {
    return std::nullopt;
  }
  const auto before = checks.codeBefore(*returnAddress);
  if (!EndsWithCall(before.data(), before.size())) {
    return std::nullopt;
  }
  return ResumedCallerFrame{ *returnAddress, rsp + 8u };
}

std::optional<X64Instruction> FindCallTo(
  const std::uint8_t* before,
  std::size_t size,
  std::uint64_t returnAddress,
  std::uint64_t target,
  const X64Registers& registers,
  const std::function<std::optional<std::uint64_t>(std::uint64_t)>& readQword,
  std::size_t* outLength)
{
  if (!before) {
    return std::nullopt;
  }
  // The call pushed the return address: at the call, rsp was 8 higher.
  X64Registers atCall = registers;
  atCall[kRsp] += 8u;
  // The shortest call that goes there, unless a longer one ending at the same
  // byte reads differently and also goes there (41 FF D0 is call r8, its tail
  // FF D0 call rax): then the bytes do not say which call it was. A longer one
  // that reads the same (a redundant REX) does not count.
  std::optional<X64Instruction> found;
  std::size_t foundLength = 0;
  const bool ambiguous = AnyCallEndingAt(before, size, [&](const X64Instruction& insn, std::size_t length) {
    std::optional<std::uint64_t> went;
    if (insn.call_is_relative) {
      went = returnAddress + static_cast<std::uint64_t>(insn.call_relative);
    } else if (insn.call_register >= 0) {
      went = atCall[static_cast<std::size_t>(insn.call_register)];
    } else if (const auto slot = X64EffectiveAddress(insn, returnAddress - length, atCall); slot && readQword) {
      went = readQword(*slot);
    }
    if (!went || *went != target) {
      return false;
    }
    if (!found) {
      found = insn;
      foundLength = length;
      return false;
    }
    return FormatX64Call(insn, returnAddress) != FormatX64Call(*found, returnAddress);
  });
  if (ambiguous) {
    return std::nullopt;
  }
  if (found && outLength) {
    *outLength = foundLength;
  }
  return found;
}

}  // namespace skydiag::dump_tool
