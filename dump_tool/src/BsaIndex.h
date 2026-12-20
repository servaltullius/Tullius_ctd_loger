#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <string>
#include <string_view>
#include <vector>

namespace skydiag::dump_tool {

struct Mo2Index;

// An exact member of a visible archive on disk, not a loose-file override
// or proof that this archive supplied the bytes at crash time.
struct BsaProvider
{
  std::wstring mod;
  std::wstring archive;
  std::wstring mod_folder;
};

struct BsaScan
{
  std::size_t indexed = 0;
  std::size_t skipped = 0;
  bool limited = false;
  bool incomplete_folders = false;
};

struct BsaQuery
{
  std::wstring_view path;
  std::vector<BsaProvider>& matches;
};

// Only the script loader diagnostic opts in to reading script members.
struct ScriptVisitor
{
  virtual ~ScriptVisitor() = default;
  virtual void Loose(const std::filesystem::path& root, const std::wstring& mod) = 0;
  virtual void Member(std::istream& input, const BsaProvider& provider, std::wstring leaf,
                      std::uint32_t offset, std::uint32_t size, bool embedded, bool compressed) = 0;
};

// Local MO2 roots and game directory have already passed the dump path checks.
// Walk the profile once for all register and recent resource paths.
BsaScan TraceBsaProviders(const Mo2Index& index, const std::filesystem::path& gameDir,
                          const std::vector<BsaQuery>& queries, ScriptVisitor* scripts = nullptr);

}  // namespace skydiag::dump_tool
