#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace skydiag::dump_tool {

struct AnalysisResult;

namespace internal {

// The engine function that runs every native function a script calls, as the
// game's address table labels its frame. The frames below it are the script
// engine's.
inline constexpr std::wstring_view kPapyrusNativeCallLabel = L"BSScript::NF_util::NativeFunctionBase::Call+0x";

// A Papyrus script called a native function that the faulting DLL registered,
// and the crash occurred inside that call. The dump holds neither the name of
// the calling script nor the argument values.
struct PapyrusNativeCall
{
  std::wstring name;       // registered function name; empty in dumps that do not hold it
  std::wstring script;     // the script that declares it, with `name`
  std::wstring function;   // the DLL's C++ function on the call path; empty without symbols
  std::wstring arguments;  // "Actor, TESObjectARMO"; empty when the types are unknown
  bool symbolized = false;  // the running method was named, not only an object on the stack
};

std::optional<PapyrusNativeCall> FindPapyrusNativeCall(const AnalysisResult& r);

// The name to look for in scripts: the registered one, else the C++ name
// without its scope, which is usually the same word.
std::wstring PapyrusFunctionName(const PapyrusNativeCall& call);

}  // namespace internal
}  // namespace skydiag::dump_tool
