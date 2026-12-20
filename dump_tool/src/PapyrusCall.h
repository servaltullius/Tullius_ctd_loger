#pragma once

#include <optional>
#include <string>

namespace skydiag::dump_tool {

struct AnalysisResult;

namespace internal {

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
