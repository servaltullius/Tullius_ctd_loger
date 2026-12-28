#include "ConsoleCommand.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

namespace skydiag::dump_tool {
namespace {

// The game's SCRIPT_FUNCTION (CommonLibSSE-NG, RE/C/CommandTable.h).
constexpr std::uint64_t kEntrySize = 0x50;
constexpr std::uint64_t kAliasAt = 0x08;
constexpr std::uint64_t kOpcodeAt = 0x10;
constexpr std::uint64_t kParameterCountAt = 0x22;
constexpr std::uint64_t kExecuteAt = 0x30;
constexpr std::uint16_t kMaxParameters = 16;
constexpr std::size_t kMaxNameLength = 64;

class ImageReader
{
public:
  explicit ImageReader(std::span<const std::uint8_t> image) : image_(image) {}

  template <typename T>
  std::optional<T> At(std::uint64_t offset) const
  {
    static_assert(std::is_trivially_copyable_v<T>);
    if (offset > image_.size() || image_.size() - offset < sizeof(T)) {
      return std::nullopt;
    }
    T value{};
    std::memcpy(&value, image_.data() + offset, sizeof(T));
    return value;
  }

  // The printable text a pointer in the image points to; it may be empty.
  std::optional<std::string> TextAt(std::uint64_t pointerOffset, std::uint64_t imageBase) const
  {
    const auto pointer = At<std::uint64_t>(pointerOffset);
    if (!pointer || *pointer < imageBase) {
      return std::nullopt;
    }
    std::string text;
    for (std::uint64_t at = *pointer - imageBase; text.size() <= kMaxNameLength; ++at) {
      const auto c = At<std::uint8_t>(at);
      if (!c || (*c != 0u && (*c < 0x20u || *c > 0x7Eu))) {
        return std::nullopt;
      }
      if (*c == 0u) {
        return text;
      }
      text.push_back(static_cast<char>(*c));
    }
    return std::nullopt;
  }

private:
  std::span<const std::uint8_t> image_;
};

// The entry at offset, when it looks like one: both names are text, the first
// not empty, and the parameter count is small.
std::optional<ConsoleCommandInfo> EntryAt(const ImageReader& image, std::uint64_t imageBase, std::uint64_t offset)
{
  auto name = image.TextAt(offset, imageBase);
  auto alias = image.TextAt(offset + kAliasAt, imageBase);
  const auto parameters = image.At<std::uint16_t>(offset + kParameterCountAt);
  if (!name || name->empty() || !alias || !parameters || *parameters > kMaxParameters) {
    return std::nullopt;
  }
  return ConsoleCommandInfo{ std::move(*name), std::move(*alias) };
}

// Entries stand in the order of their opcodes, so a real one has a neighbor
// with the next opcode or the one before.
bool HasTableNeighbor(const ImageReader& image, std::uint64_t imageBase, std::uint64_t offset)
{
  const auto opcode = image.At<std::uint32_t>(offset + kOpcodeAt);
  const auto follows = [&](std::uint64_t neighbor, std::uint32_t expected) {
    return image.At<std::uint32_t>(neighbor + kOpcodeAt) == expected && EntryAt(image, imageBase, neighbor);
  };
  return opcode && (follows(offset + kEntrySize, *opcode + 1u) ||
                     (offset >= kEntrySize && *opcode != 0u && follows(offset - kEntrySize, *opcode - 1u)));
}

// The entries of the table that have a function, and the first one's names.
struct CommandEntries
{
  std::size_t count = 0;
  ConsoleCommandInfo first;
};

// One result per function; none when bytes is not a 64-bit PE image.
std::optional<std::vector<CommandEntries>> FindCommandEntries(
  std::span<const std::uint8_t> bytes, std::span<const std::uint64_t> functions)
{
  const ImageReader image(bytes);
  const auto pe = image.At<std::uint32_t>(0x3C);
  if (image.At<std::uint16_t>(0) != 0x5A4Du || !pe || image.At<std::uint32_t>(*pe) != 0x4550u ||
      image.At<std::uint16_t>(*pe + 24u) != 0x20Bu) {
    return std::nullopt;
  }
  const auto sections = image.At<std::uint16_t>(*pe + 6u);
  const auto optionalHeaderSize = image.At<std::uint16_t>(*pe + 20u);
  const auto imageBase = image.At<std::uint64_t>(*pe + 24u + 24u);
  if (!sections || !optionalHeaderSize || !imageBase) {
    return std::nullopt;
  }

  // One pass over the data for all of them.
  std::vector<CommandEntries> found(functions.size());
  for (std::uint64_t i = 0; i < *sections; ++i) {
    const std::uint64_t header = *pe + 24u + *optionalHeaderSize + i * 40u;
    const auto rva = image.At<std::uint32_t>(header + 12u);
    const auto fileSize = image.At<std::uint32_t>(header + 16u);
    const auto flags = image.At<std::uint32_t>(header + 36u);
    constexpr std::uint32_t kWritable = 0x80000000u;
    constexpr std::uint32_t kExecutable = 0x20000000u;
    if (!rva || !fileSize || !flags || (*flags & (kWritable | kExecutable)) != kWritable) {
      continue;
    }
    const std::uint64_t begin = *rva;
    const std::uint64_t end = begin + *fileSize;
    for (std::uint64_t at = (begin + 7u) & ~7ull; at + 8u <= end; at += 8u) {
      const auto value = image.At<std::uint64_t>(at);
      if (!value) {
        break;
      }
      if (*value <= *imageBase || *value - *imageBase >= bytes.size() || at < kExecuteAt) {
        continue;  // no function of the game
      }
      const auto asked = std::ranges::find(functions, *value - *imageBase);
      if (asked == functions.end()) {
        continue;
      }
      auto entry = EntryAt(image, *imageBase, at - kExecuteAt);
      if (!entry || !HasTableNeighbor(image, *imageBase, at - kExecuteAt)) {
        continue;
      }
      auto& match = found[static_cast<std::size_t>(asked - functions.begin())];
      if (++match.count == 1u) {
        match.first = std::move(*entry);
      }
    }
  }
  return found;
}

}  // namespace

std::optional<ConsoleCommandMatch> FindConsoleCommand(
  std::span<const std::uint8_t> bytes, std::span<const std::uint64_t> functions)
{
  auto found = FindCommandEntries(bytes, functions);
  if (!found) {
    return std::nullopt;
  }
  const auto match = std::ranges::find(*found, std::size_t{ 1 }, &CommandEntries::count);
  if (match == found->end()) {
    return std::nullopt;
  }
  return ConsoleCommandMatch{ static_cast<std::size_t>(match - found->begin()), std::move(match->first) };
}

bool MayCarryOutConsoleCommand(std::span<const std::uint8_t> bytes, std::uint64_t function)
{
  const auto found = FindCommandEntries(bytes, std::span(&function, 1));
  return !found || found->front().count != 0u;
}

bool ReturnsFromConsoleCommand(std::int32_t libraryFormat, std::uint64_t function, std::uint64_t offset)
{
  // Read in SkyrimSE.exe 1.5.97, 1.6.1170 and 1.7.104: the function takes
  // SCRIPT_FUNCTION::executeFunction (+30h) into r10 and has one "call r10".
  const bool se = libraryFormat == 1;
  const std::uint64_t runner = se ? 22879u : 23329u;
  const std::uint64_t returnsTo = se ? 0x762u : 0x774u;
  // A hook writes a five-byte jump there. It covers the call and the two-byte
  // test after it, and the hook's code goes back to what follows.
  constexpr std::uint64_t kTestSize = 2;
  return (se || libraryFormat == 2 || libraryFormat == 5) && function == runner &&
         (offset == returnsTo || offset == returnsTo + kTestSize);
}

}  // namespace skydiag::dump_tool
