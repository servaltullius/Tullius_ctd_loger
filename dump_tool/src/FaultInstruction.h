#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace skydiag::dump_tool {

// ADR-0019: what the instruction at an access violation was doing, in plain
// words ("it read 8 bytes from [rcx+0x24] and rcx was 0").
//
// A small x64 decoder for the instruction forms game and plugin code faults
// on: integer moves, loads and stores (mov, movzx, movsx, movsxd), string
// copies/fills (rep movs/stos), compares, tests and arithmetic with a memory
// operand, SSE and VEX AVX/AVX2 moves and scalar or packed math (movss,
// movups, movaps, vmovdqu, vmovaps, vaddps, ...), call/jmp through memory,
// push and pop. Legacy prefixes, REX, 2/3-byte VEX (0F map), ModRM, SIB,
// disp8, disp32 and RIP-relative operands are decoded; EVEX, 0F 38/0F 3A,
// 32-bit addressing (67) and FS/GS operands are not. An instruction it does
// not know decodes to nothing: nothing is guessed.

// The longest x64 instruction.
inline constexpr std::size_t kMaxX64InstructionBytes = 15;

// EXCEPTION_ACCESS_VIOLATION ExceptionInformation[0].
inline constexpr std::uint64_t kAccessViolationRead = 0;
inline constexpr std::uint64_t kAccessViolationWrite = 1;
inline constexpr std::uint64_t kAccessViolationExecute = 8;
// ExceptionInformation[1] when the CPU raised a general-protection fault (a
// non-canonical address, a misaligned SSE operand), not a page fault.
inline constexpr std::uint64_t kAccessViolationNoAddress = ~0ull;
// Windows never maps the first 64 KB: an address below it is a null pointer
// plus an offset.
inline constexpr std::uint64_t kNullPageEnd = 0x10000;

enum class X64MemoryAccess : std::uint8_t
{
  kNone,
  kRead,
  kWrite,
  kReadWrite,
};

// [base + index*scale + displacement], or [rip + displacement].
struct X64MemoryOperand
{
  bool rip_relative = false;
  int base = -1;   // general-purpose register 0..15 (rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8..r15); -1 none
  int index = -1;
  std::uint8_t scale = 1;
  std::int64_t displacement = 0;
};

struct X64Instruction
{
  std::size_t length = 0;
  std::string mnemonic;  // "mov", "movzx", "cmp", "movups", "call", ...
  // The instruction reads or writes memory through `memory`. False for lea,
  // nop, prefetch and register-only forms.
  bool has_memory = false;
  X64MemoryOperand memory;
  // Dual-memory string ops (movsb/movsw/movsd/movsq): memory is the read
  // source [rsi], second_memory is the write destination [rdi].
  bool has_second_memory = false;
  X64MemoryOperand second_memory;
  X64MemoryAccess access = X64MemoryAccess::kNone;
  std::uint8_t access_size = 0;  // bytes the memory operand covers
  // Legacy SSE (16 bytes) or AVX aligned moves (vmovaps/vmovapd/vmovdqa: 16 or
  // 32 bytes) that fault when the operand is not aligned to access_size.
  bool requires_alignment = false;
  // call / jmp through memory: the value read there is where the CPU goes next.
  bool branch_through_memory = false;
  // push / pop of a register: the memory is the stack slot ([rsp-8] / [rsp]).
  bool stack_slot = false;
  // Any call (rel32, register or memory); the target of the first two.
  bool is_call = false;
  int call_register = -1;
  std::int64_t call_relative = 0;
  bool call_is_relative = false;
};

// Decodes the instruction at code[0]; nullopt when its form is not one of
// those above or the bytes end before it does.
std::optional<X64Instruction> DecodeX64Instruction(const std::uint8_t* code, std::size_t size);

// "rax" .. "r15"; empty when reg is out of range.
std::string X64RegisterName(int reg);

// "qword ptr [rcx+0x24]", "byte ptr [r8+r9*8-0x10]", "dword ptr [rip+0x1a2b]".
std::string FormatX64MemoryOperand(const X64Instruction& insn);

// "call qword ptr [rax+0x18]", "call rax", "call 0x7FF71FB5F000" (a rel32
// call's target, from the return address after it).
std::string FormatX64Call(const X64Instruction& call, std::uint64_t returnAddress);

// The general-purpose registers of a thread context, in register-number order.
using X64Registers = std::array<std::uint64_t, 16>;

// The address the memory operand covers first, from the registers at the
// instruction; nullopt without a memory operand. instructionAddress is where
// the instruction starts (RIP-relative operands count from its end).
std::optional<std::uint64_t> X64EffectiveAddress(
  const X64Instruction& insn,
  std::uint64_t instructionAddress,
  const X64Registers& registers);

// The 48-bit canonical form x64 requires of every address.
bool IsCanonicalX64Address(std::uint64_t address);

// What ExplainFaultInstruction reads from the dump.
struct FaultRecord
{
  std::uint64_t exception_address = 0;  // MINIDUMP_EXCEPTION.ExceptionAddress
  std::uint64_t access_kind = 0;        // ExceptionInformation[0]
  std::uint64_t address = 0;            // ExceptionInformation[1]
  // The faulting thread's context from the exception stream, when it holds
  // the exception address as its RIP.
  bool has_registers = false;
  X64Registers registers{};
};

// What the faulting instruction of an access violation did (ADR-0019).
struct FaultInstructionInfo
{
  // verdict values:
  //   null_pointer   the operand's base register held 0 or an address below 64 KB
  //   bad_pointer    the base register held an address with no (readable/writable) memory
  //   bad_index      the address was a base plus an index, and the index was large
  //   noncanonical   the address cannot exist (a pointer overwritten with other data)
  //   misaligned     movaps-like SSE on an address not aligned to 16 bytes
  //   fixed_address  an absolute or RIP-relative operand (no register)
  //   stack          push / pop on a broken stack pointer
  //   address_only   decoded, but the registers do not give the faulting address:
  //                  only the read/write and the address are stated
  //   null_jump      the CPU was sent to run code below 64 KB (a null function pointer)
  //   bad_jump       the CPU was sent to run code where there is none
  // empty: nothing to say (no code bytes, an unknown instruction, not an AV).
  std::string verdict;
  std::string access;          // read / write / execute (the exception record's)
  std::uint64_t address = 0;   // the exception record's faulting address
  // The decoded instruction (empty for null_jump / bad_jump).
  std::string mnemonic;
  std::string operand;         // FormatX64MemoryOperand
  std::string bytes;           // the instruction's own bytes, "48 8B 41 24"
  std::uint8_t access_size = 0;
  bool branch_through_memory = false;
  // The operand's address from the registers equals the faulting address
  // (or, for a general-protection fault, explains it).
  bool address_matches = false;
  std::uint64_t effective_address = 0;
  std::string base_register;   // only with address_matches
  std::uint64_t base_value = 0;
  std::string index_register;
  std::uint64_t index_value = 0;
  std::uint8_t scale = 1;
  std::int64_t displacement = 0;
  // null_jump / bad_jump: the call that went there ("SkyrimSE.exe+0x1234")
  // and its instruction ("call qword ptr [rax+0x18]"); empty when the return
  // address on the stack does not show one.
  std::wstring call_site;
  std::string call_instruction;
  // null_jump / bad_jump by a call in the game's code that takes the function
  // from the table (vtable) the object points to, when that table's address
  // was in data memory of no module (ADR-0050): the register that held it.
  // The tables of the game's objects are in a module, so the object was
  // probably freed or overwritten.
  std::string object_table_register;
  std::uint64_t object_table_address = 0;
  // bad_jump: the target's memory in the dump's memory-info stream
  // (ProbeFaultInstruction): "freed" (MEM_FREE, e.g. a removed hook stub),
  // "reserved", "not_executable" (committed without execute access) or
  // "executable"; empty when the dump does not say.
  std::string target_state;
  // bad_jump into freed code: whose hook stub the target was, from the
  // helper's record while the game ran (ADR-0024). freed_hook_owner is the
  // module; freed_hook_stub_target is "Foo.dll+0x1234" when a recorded stub
  // started at the target, empty when only the page's stubs point there.
  std::wstring freed_hook_owner;
  std::wstring freed_hook_stub_target;
  // bad_pointer whose base register held the FormID of a form in the game's
  // FormID table (ADR-0033): that form, as DescribeDumpObjectTarget names it
  // ('TESObjectARMO "Iron Shield" (FormID 0x00012EB6, Skyrim.esm)'); empty
  // otherwise. Set by the analyzer from what the helper added to the dump.
  std::wstring base_value_form;
  // noncanonical whose base register (else index register) held text: its
  // 8 bytes, in memory order, are 8 printable ASCII characters or 4 UTF-16
  // ones ("lls are " for 0x2065726120736C6C), so a string overwrote the
  // pointer (ADR-0034). The text is as it is in memory (searchable as is);
  // both are empty otherwise.
  std::string overwritten_text_register;
  std::string overwritten_text;
};

// value's 8 bytes in memory order (little-endian) as text: 8 printable ASCII
// characters (0x20..0x7E), or 4 UTF-16 code units in that range each followed
// by a zero byte. The characters come back as they are, so the text can be
// searched for in files; a control character (tab, line feed) makes it no
// text. nullopt for any other value.
std::optional<std::string> RegisterValueAsText(std::uint64_t value);

// Reads read/write AVs from the code bytes at the exception address (code,
// codeSize; codeSize may be shorter than an instruction when the dump holds
// fewer). Execute AVs (and fetches that faulted on the exception address
// itself) need no code bytes. Returns an empty verdict when there is nothing
// to say.
FaultInstructionInfo ExplainFaultInstruction(const FaultRecord& fault, const std::uint8_t* code, std::size_t codeSize);

// For null_jump / bad_jump: the call instruction that ends at returnAddress
// and whose target, from the registers at the fault, is target. before holds
// the bytes just below returnAddress (before[size-1] is at returnAddress-1).
// readQword reads 8 bytes of the dump (for call [mem]); rsp is the value at
// the fault (the call pushed the return address there). Sets *outLength to
// the call's length.
std::optional<X64Instruction> FindCallTo(
  const std::uint8_t* before,
  std::size_t size,
  std::uint64_t returnAddress,
  std::uint64_t target,
  const X64Registers& registers,
  const std::function<std::optional<std::uint64_t>(std::uint64_t)>& readQword,
  std::size_t* outLength);

// The call that ends at the end of before when it takes its target from a
// table the code just before it had loaded from the start of an object, as a
// call of a virtual function does: mov rax, [rdx] ... call qword ptr
// [rax+0x60]. The call's base register is the table's, unchanged since the
// load. nullopt for any other code, and for instructions in between that this
// does not know to leave the register alone. Sets *outLength to the call's
// length.
std::optional<X64Instruction> FindCallThroughObjectTable(
  const std::uint8_t* before, std::size_t size, std::size_t* outLength);

// Whether a call instruction ends at the end of before (the bytes just
// below a return address; before[size-1] is at returnAddress-1).
bool EndsWithCall(const std::uint8_t* before, std::size_t size);

// Where the walk of a null_jump's thread resumes. Its RIP is an address with
// no code and no unwind data, so nothing unwinds from there; but the call
// that sent the CPU there pushed its return address at rsp, so the caller's
// frame resumes at that address with rsp 8 higher, as its ret would have
// done. The value at rsp counts as that return address only when it is in
// code (isCode) and a call ends right before it (codeBefore: the bytes up to
// it, empty when they could not be read). nullopt otherwise, and when the
// slot cannot be read.
// What the two checks cannot tell: a jmp that went there (a tail call, a
// hook stub whose original function pointer was null) pushed nothing, so the
// slot holds the return address of whoever called the code that jumped. It
// passes, the stack walked from it is a real one, and the code that jumped
// is not on it. Only a jmp from the middle of a function leaves another
// value there, which is refused unless it is an old return address.
struct ResumedCallerFrame
{
  std::uint64_t pc = 0;
  std::uint64_t sp = 0;
};

struct NullJumpCallerChecks
{
  std::function<std::optional<std::uint64_t>(std::uint64_t)> readQword;
  std::function<bool(std::uint64_t)> isCode;
  std::function<std::vector<std::uint8_t>(std::uint64_t)> codeBefore;
};

std::optional<ResumedCallerFrame> ResumeAtCallerOfNullJump(std::uint64_t rsp, const NullJumpCallerChecks& checks);

// The evidence sentence; location is the fault's Module+Offset (may be empty).
std::wstring DescribeFaultInstruction(const FaultInstructionInfo& info, std::wstring_view location, bool en);

// The same in everyday words for the quick answer; empty for the verdicts
// that need the detail to make sense.
std::wstring DescribeFaultInstructionPlain(const FaultInstructionInfo& info, bool en);

// The report line: "mov qword ptr [rcx+0x24] (48 8B 41 24); rcx=0x0".
std::string FaultInstructionReportText(const FaultInstructionInfo& info);

}  // namespace skydiag::dump_tool
