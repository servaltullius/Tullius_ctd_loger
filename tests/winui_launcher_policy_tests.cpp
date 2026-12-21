// When the launcher treats an ended viewer as a crash at startup, and which
// analyzer it waits for before it offers the text report.
#include "WinuiLauncherPolicy.h"

#include <cstdint>
#include <iostream>
#include <string>

namespace {

using skydiag::dump_tool::launcher::IsViewerStartupCrash;
using skydiag::dump_tool::launcher::kViewerStartupWindowMs;
using skydiag::dump_tool::launcher::ParseAnalysisPid;

int failures = 0;

void Check(bool ok, const std::string& what)
{
  if (!ok) {
    std::cerr << "winui-launcher-policy-test failure: " << what << "\n";
    ++failures;
  }
}

void TestCrashCodes()
{
  // Seen on 2026-12-22 with the viewer's commit limited to 100 MB or less.
  for (const std::uint32_t code : {0xC0000005u, 0xC000041Du, 0xC00000FDu, 0x8898008Du, 1653u}) {
    Check(IsViewerStartupCrash(code, 500), "a viewer without memory is a startup crash: " + std::to_string(code));
  }
  for (const std::uint32_t code : {0xC0000409u, 0xC0000017u, 0xC000012Du, 0xE0434352u, 0x8007000Eu, 0x80131506u}) {
    Check(IsViewerStartupCrash(code, 500), "crash code: " + std::to_string(code));
  }
}

void TestOtherExits()
{
  // Closed by the user, a reported failure, Task Manager, taskkill, sign-out.
  for (const std::uint32_t code : {0u, 1u, 2u, 3u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0xCFFFFFFFu, 0xC000013Au}) {
    Check(!IsViewerStartupCrash(code, 500), "not a crash of the viewer: " + std::to_string(code));
  }
}

void TestOnlyAtStartup()
{
  Check(IsViewerStartupCrash(0xC0000005u, 0), "a crash at once");
  Check(IsViewerStartupCrash(0xC0000005u, kViewerStartupWindowMs - 1), "a crash just inside the window");
  Check(!IsViewerStartupCrash(0xC0000005u, kViewerStartupWindowMs), "a crash after the window");
}

void TestAnalysisPid()
{
  Check(ParseAnalysisPid(L"1234") == 1234u, "a pid");
  Check(ParseAnalysisPid(L"4294967295") == 4294967295u, "the largest pid");
  for (const wchar_t* text : {L"", L"0", L"-1", L"+5", L" 5", L"5 ", L"0x10", L"4294967296", L"99999999999999999999999"}) {
    Check(!ParseAnalysisPid(text).has_value(), "not a pid");
  }
}

}  // namespace

int main()
{
  TestCrashCodes();
  TestOtherExits();
  TestOnlyAtStartup();
  TestAnalysisPid();
  return failures == 0 ? 0 : 1;
}
