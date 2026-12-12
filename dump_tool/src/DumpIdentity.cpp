#include "DumpIdentity.h"

#include <Windows.h>
#include "SkyrimDiagSha256.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <utility>

namespace skydiag::dump_tool {
namespace {

using skydiag::sha256::HashBytes;
using skydiag::sha256::SetError;

struct DumpHandleMetadata
{
  std::uint64_t size_bytes = 0;
  std::uint64_t last_write_time_utc_100ns = 0;
  std::uint64_t file_index = 0;
  DWORD volume_serial_number = 0;
};

bool ReadDumpHandleMetadata(
  void* dumpFileHandle,
  DumpHandleMetadata* metadata,
  std::wstring* err)
{
  const HANDLE dumpFile = static_cast<HANDLE>(dumpFileHandle);
  if (!metadata || !dumpFile || dumpFile == INVALID_HANDLE_VALUE) {
    SetError(err, L"Invalid file handle while reading dump identity");
    return false;
  }

  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(dumpFile, &info)) {
    SetError(err, L"GetFileInformationByHandle failed while reading dump identity: " +
                    std::to_wstring(GetLastError()));
    return false;
  }

  ULARGE_INTEGER size{};
  size.HighPart = info.nFileSizeHigh;
  size.LowPart = info.nFileSizeLow;
  ULARGE_INTEGER modified{};
  modified.HighPart = info.ftLastWriteTime.dwHighDateTime;
  modified.LowPart = info.ftLastWriteTime.dwLowDateTime;
  ULARGE_INTEGER fileIndex{};
  fileIndex.HighPart = info.nFileIndexHigh;
  fileIndex.LowPart = info.nFileIndexLow;
  if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u ||
      size.QuadPart == 0u ||
      modified.QuadPart == 0u) {
    SetError(err, L"Dump identity metadata is incomplete");
    return false;
  }

  metadata->size_bytes = size.QuadPart;
  metadata->last_write_time_utc_100ns = modified.QuadPart;
  metadata->file_index = fileIndex.QuadPart;
  metadata->volume_serial_number = info.dwVolumeSerialNumber;
  if (err) {
    err->clear();
  }
  return true;
}

bool IsSameFileGeneration(
  const DumpHandleMetadata& before,
  const DumpHandleMetadata& after) noexcept
{
  return before.volume_serial_number == after.volume_serial_number &&
         before.file_index == after.file_index &&
         before.size_bytes == after.size_bytes &&
         before.last_write_time_utc_100ns == after.last_write_time_utc_100ns;
}

}  // namespace

std::string DumpIdentity::StorageMetadataKey() const
{
  if (!IsValid()) {
    return {};
  }

  std::ostringstream out;
  out << std::hex << std::nouppercase << std::setfill('0')
      << std::setw(16) << size_bytes
      << '.'
      << std::setw(16) << last_write_time_utc_100ns;
  return out.str();
}

std::string ContentSha256(std::string_view bytes)
{
  std::string digest;
  HashBytes(bytes.data(), bytes.size(), &digest, nullptr);
  return digest;
}

bool ComputeDumpIdentity(
  void* dumpFileHandle,
  const void* mappedBytes,
  std::uint64_t mappedSize,
  DumpIdentity* out,
  std::wstring* err)
{
  const HANDLE dumpFile = static_cast<HANDLE>(dumpFileHandle);
  if (!out || !dumpFile || dumpFile == INVALID_HANDLE_VALUE ||
      !mappedBytes || mappedSize == 0u ||
      mappedSize > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)())) {
    SetError(err, L"Invalid mapped dump while computing identity");
    return false;
  }

  *out = DumpIdentity{};
  DumpHandleMetadata metadataBefore{};
  if (!ReadDumpHandleMetadata(dumpFileHandle, &metadataBefore, err)) {
    return false;
  }
  if (metadataBefore.size_bytes != mappedSize) {
    SetError(err, L"Dump size changed before identity hashing");
    return false;
  }

  std::string digest;
  if (!HashBytes(mappedBytes, mappedSize, &digest, err)) {
    return false;
  }

  DumpHandleMetadata metadataAfter{};
  if (!ReadDumpHandleMetadata(dumpFileHandle, &metadataAfter, err)) {
    return false;
  }
  if (!IsSameFileGeneration(metadataBefore, metadataAfter)) {
    SetError(err, L"Dump changed while computing identity");
    return false;
  }

  out->sha256 = std::move(digest);
  out->size_bytes = metadataBefore.size_bytes;
  out->last_write_time_utc_100ns = metadataBefore.last_write_time_utc_100ns;
  if (err) {
    err->clear();
  }
  return true;
}

}  // namespace skydiag::dump_tool
