#pragma once

#include "SkyrimDiagHelper/PluginScanner.h"

namespace skydiag::helper::internal {

void StripUtf8BomInPlace(std::string& s);
void TrimAsciiInPlace(std::string& s);
bool ExistsNoThrow(const std::filesystem::path& path);
std::string AnsiToUtf8IfNeeded(const std::string& text);
std::string PathToUtf8(const std::filesystem::path& path);
std::filesystem::path Utf8ToPath(const std::string& utf8);

std::vector<Mo2InstanceCandidate> CollectPortableMo2Inis(
  const std::filesystem::path& gameExeDir,
  const std::vector<std::wstring>* modulePaths);
std::filesystem::path FindGlobalMo2InstanceIni();

}  // namespace skydiag::helper::internal
