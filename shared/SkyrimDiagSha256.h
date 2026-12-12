#pragma once

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// Hash the original bytes on Windows. The dump analyzer and helper must
// agree on the report digest, including any BOM and line endings.
namespace skydiag::sha256 {

class BCryptAlgorithm final
{
public:
  BCryptAlgorithm() = default;
  BCryptAlgorithm(const BCryptAlgorithm&) = delete;
  BCryptAlgorithm& operator=(const BCryptAlgorithm&) = delete;
  ~BCryptAlgorithm()
  {
    if (handle_) {
      BCryptCloseAlgorithmProvider(handle_, 0);
    }
  }

  BCRYPT_ALG_HANDLE* Put() noexcept { return &handle_; }
  BCRYPT_ALG_HANDLE Get() const noexcept { return handle_; }

private:
  BCRYPT_ALG_HANDLE handle_ = nullptr;
};

class BCryptHash final
{
public:
  BCryptHash() = default;
  BCryptHash(const BCryptHash&) = delete;
  BCryptHash& operator=(const BCryptHash&) = delete;
  ~BCryptHash()
  {
    if (handle_) {
      BCryptDestroyHash(handle_);
    }
  }

  BCRYPT_HASH_HANDLE* Put() noexcept { return &handle_; }
  BCRYPT_HASH_HANDLE Get() const noexcept { return handle_; }

private:
  BCRYPT_HASH_HANDLE handle_ = nullptr;
};

inline bool BCryptSucceeded(NTSTATUS status) noexcept
{
  return status >= 0;
}

inline std::string HexLower(const std::vector<std::uint8_t>& bytes)
{
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.resize(bytes.size() * 2u);
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    out[i * 2u] = kHex[(bytes[i] >> 4u) & 0x0fu];
    out[i * 2u + 1u] = kHex[bytes[i] & 0x0fu];
  }
  return out;
}

inline void SetError(std::wstring* err, std::wstring message)
{
  if (err) {
    *err = std::move(message);
  }
}

inline bool HashBytes(const void* mappedBytes, std::uint64_t mappedSize, std::string* output, std::wstring* err)
{
  BCryptAlgorithm algorithm;
  if (!BCryptSucceeded(BCryptOpenAlgorithmProvider(
        algorithm.Put(),
        BCRYPT_SHA256_ALGORITHM,
        nullptr,
        0))) {
    SetError(err, L"BCryptOpenAlgorithmProvider(SHA256) failed");
    return false;
  }

  DWORD objectLength = 0;
  DWORD resultLength = 0;
  if (!BCryptSucceeded(BCryptGetProperty(
        algorithm.Get(),
        BCRYPT_OBJECT_LENGTH,
        reinterpret_cast<PUCHAR>(&objectLength),
        sizeof(objectLength),
        &resultLength,
        0)) ||
      objectLength == 0u) {
    SetError(err, L"BCrypt SHA256 object length query failed");
    return false;
  }

  DWORD hashLength = 0;
  if (!BCryptSucceeded(BCryptGetProperty(
        algorithm.Get(),
        BCRYPT_HASH_LENGTH,
        reinterpret_cast<PUCHAR>(&hashLength),
        sizeof(hashLength),
        &resultLength,
        0)) ||
      hashLength != 32u) {
    SetError(err, L"BCrypt SHA256 hash length query failed");
    return false;
  }

  std::vector<std::uint8_t> hashObject(objectLength);
  BCryptHash hash;
  if (!BCryptSucceeded(BCryptCreateHash(
        algorithm.Get(),
        hash.Put(),
        hashObject.data(),
        static_cast<ULONG>(hashObject.size()),
        nullptr,
        0,
        0))) {
    SetError(err, L"BCryptCreateHash(SHA256) failed");
    return false;
  }

  const auto* bytes = static_cast<const std::uint8_t*>(mappedBytes);
  std::uint64_t offset = 0;
  constexpr std::uint64_t kHashChunkBytes = 64ull * 1024ull * 1024ull;
  while (offset < mappedSize) {
    const auto take64 = (std::min)(kHashChunkBytes, mappedSize - offset);
    const auto take = static_cast<ULONG>(take64);
    if (!BCryptSucceeded(BCryptHashData(
          hash.Get(),
          const_cast<PUCHAR>(bytes + static_cast<std::size_t>(offset)),
          take,
          0))) {
      SetError(err, L"BCryptHashData(SHA256) failed");
      return false;
    }
    offset += take64;
  }

  std::vector<std::uint8_t> digest(hashLength);
  if (!BCryptSucceeded(BCryptFinishHash(
        hash.Get(),
        digest.data(),
        static_cast<ULONG>(digest.size()),
        0))) {
    SetError(err, L"BCryptFinishHash(SHA256) failed");
    return false;
  }

  *output = HexLower(digest);
  return true;
}

}  // namespace skydiag::sha256
