#pragma once

#include <cstddef>
#include <filesystem>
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

// Local MO2 roots and game directory have already passed the dump path checks.
// Walk the profile once for all register and recent resource paths.
BsaScan TraceBsaProviders(const Mo2Index& index, const std::filesystem::path& gameDir,
                          const std::vector<BsaQuery>& queries);

}  // namespace skydiag::dump_tool
