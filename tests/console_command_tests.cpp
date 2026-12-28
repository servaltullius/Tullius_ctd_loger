#include <cassert>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "ConsoleCommand.h"

using skydiag::dump_tool::ConsoleCommandInfo;
using skydiag::dump_tool::FindConsoleCommand;
using skydiag::dump_tool::MayCarryOutConsoleCommand;

namespace {

constexpr std::uint64_t kImageBase = 0x140000000ull;
constexpr std::uint32_t kCodeAt = 0x1000;
constexpr std::uint32_t kNamesAt = 0x2000;
constexpr std::uint32_t kDataAt = 0x3000;
constexpr std::uint32_t kDataFileSize = 0x800;
constexpr std::uint32_t kEntrySize = 0x50;

// The game's file laid out as in memory: code, read-only names, and data that
// starts with a table of commands, as SkyrimSE.exe has it.
struct Image
{
  std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(0x5000);
  std::uint32_t nextName = kNamesAt;

  template <typename T>
  void Put(std::uint32_t at, T value)
  {
    std::memcpy(bytes.data() + at, &value, sizeof(value));
  }

  std::uint64_t Text(const std::string& text)
  {
    const auto at = nextName;
    std::memcpy(bytes.data() + at, text.c_str(), text.size() + 1u);
    nextName += static_cast<std::uint32_t>(text.size() + 1u);
    return kImageBase + at;
  }

  void Section(int index, std::uint32_t rva, std::uint32_t fileSize, std::uint32_t flags)
  {
    const std::uint32_t header = 0x80u + 24u + 0xF0u + static_cast<std::uint32_t>(index) * 40u;
    Put(header + 8u, 0x1000u);
    Put(header + 12u, rva);
    Put(header + 16u, fileSize);
    Put(header + 36u, flags);
  }

  // One command; handler 0: a word of the script language, with no function.
  void Entry(std::uint32_t at, const std::string& name, const std::string& alias, std::uint32_t opcode, std::uint64_t handler)
  {
    Put(at, Text(name));
    Put(at + 0x08u, Text(alias));
    Put(at + 0x10u, opcode);
    Put(at + 0x22u, std::uint16_t{ 1 });
    Put(at + 0x30u, handler == 0u ? handler : kImageBase + handler);
  }

  Image()
  {
    Put(0u, std::uint16_t{ 0x5A4D });
    Put(0x3Cu, 0x80u);
    Put(0x80u, 0x4550u);
    Put(0x86u, std::uint16_t{ 3 });
    Put(0x94u, std::uint16_t{ 0xF0 });
    Put(0x98u, std::uint16_t{ 0x20B });
    Put(0x98u + 24u, kImageBase);
    Section(0, kCodeAt, 0x1000, 0x60000020u);
    Section(1, kNamesAt, 0x1000, 0x40000040u);
    Section(2, kDataAt, kDataFileSize, 0xC0000040u);
    Entry(kDataAt, "Begin", "", 16, 0);
    Entry(kDataAt + kEntrySize, "CenterOnCell", "COC", 17, 0x1100);
    Entry(kDataAt + 2u * kEntrySize, "ShowSubtitle", "", 18, 0x1200);
    Entry(kDataAt + 3u * kEntrySize, "ShowDialogSubtitles", "", 19, 0x1200);
    Entry(kDataAt + 4u * kEntrySize, "QuitGame", "QQQ", 20, 0x1300);
  }
};

std::optional<ConsoleCommandInfo> CommandOf(std::span<const std::uint8_t> image, std::uint64_t function)
{
  auto match = FindConsoleCommand(image, std::span(&function, 1));
  assert(!match || match->index == 0u);
  return match ? std::optional(std::move(match->command)) : std::nullopt;
}

void TestNamesTheCommandOfAHandler()
{
  const Image image;
  const auto coc = CommandOf(image.bytes, 0x1100);
  assert(coc && coc->name == "CenterOnCell" && coc->alias == "COC");
  const auto quit = CommandOf(image.bytes, 0x1300);
  assert(quit && quit->name == "QuitGame" && quit->alias == "QQQ");
  assert(!CommandOf(image.bytes, 0x1110) && !CommandOf(image.bytes, 0));
  // Two commands with one function: it does not say which of them ran.
  assert(!CommandOf(image.bytes, 0x1200));
}

// The frames of a call stack, innermost first.
void TestTheFirstOfSeveralFunctionsCounts()
{
  const Image image;
  const auto find = [&](std::initializer_list<std::uint64_t> functions) {
    return FindConsoleCommand(image.bytes, std::vector<std::uint64_t>(functions));
  };
  const auto inner = find({ 0x1110, 0x1300, 0x1100, 0x1300 });
  assert(inner && inner->index == 1u && inner->command.name == "QuitGame");
  // A shared function names no command, and the search goes on below it.
  const auto below = find({ 0x1200, 0x1100 });
  assert(below && below->index == 1u && below->command.name == "CenterOnCell");
  assert(!find({ 0x1200, 0x1110 }) && !find({}));
}

// Whether a mod between the game's call and this function handed a command on.
void TestWhichFunctionsMayCarryOutACommand()
{
  const Image image;
  assert(MayCarryOutConsoleCommand(image.bytes, 0x1100));
  assert(MayCarryOutConsoleCommand(image.bytes, 0x1200));  // of two commands
  assert(!MayCarryOutConsoleCommand(image.bytes, 0x1110));
  assert(MayCarryOutConsoleCommand({}, 0x1110));  // no table to look it up in
}

// A pointer to a game function is common in the game's data. Only an entry of
// the table counts.
void TestOtherPointersToTheFunctionAreNoCommand()
{
  constexpr std::uint32_t kElsewhere = kDataAt + 0x400u;
  {
    Image image;  // a callback next to it, no entry around it
    image.Put(kElsewhere + 0x30u, kImageBase + 0x1400u);
    assert(!CommandOf(image.bytes, 0x1400));
  }
  {
    Image image;  // shaped like an entry, but alone
    image.Entry(kElsewhere, "Lonely", "", 40, 0x1400);
    assert(!CommandOf(image.bytes, 0x1400));
    image.Entry(kElsewhere + kEntrySize, "Next", "", 41, 0x1500);
    assert(CommandOf(image.bytes, 0x1400));
  }
  {
    Image image;  // a name that is no text
    image.Put(kDataAt + kEntrySize, kImageBase + kDataAt + kEntrySize + 0x10u);
    assert(!CommandOf(image.bytes, 0x1100));
    image.Put(kDataAt + kEntrySize, std::uint64_t{ 0x1234 });
    assert(!CommandOf(image.bytes, 0x1100));
    image.Put(kDataAt + kEntrySize, ~std::uint64_t{ 0 });
    assert(!CommandOf(image.bytes, 0x1100));
  }
  {
    Image image;  // another pointer to a real command's function changes nothing
    image.Put(kElsewhere + 0x30u, kImageBase + 0x1100u);
    assert(CommandOf(image.bytes, 0x1100));
  }
}

void TestDamagedImages()
{
  assert(!CommandOf({}, 0x1100));
  const Image whole;
  for (const std::size_t size : { 1u, 0x40u, 0x90u, 0x1A0u, 0x3000u, 0x3051u, 0x3080u }) {
    assert(!CommandOf(std::span(whole.bytes).first(size), 0x1100));
  }
  Image pe32;
  pe32.Put(0x98u, std::uint16_t{ 0x10B });
  assert(!CommandOf(pe32.bytes, 0x1100));
  Image wild;
  wild.Put(0x3Cu, ~std::uint32_t{ 0 });
  assert(!CommandOf(wild.bytes, 0x1100));
  Image huge;  // a section that claims more than the file has
  huge.Section(2, kDataAt, ~std::uint32_t{ 0 }, 0xC0000040u);
  assert(CommandOf(huge.bytes, 0x1100));
}

// The offsets are the ones after "call r10" in SkyrimSE.exe 1.5.97, 1.6.1170
// and 1.7.104.
void TestTheReturnFromACommandIsRecognized()
{
  using skydiag::dump_tool::ReturnsFromConsoleCommand;
  assert(ReturnsFromConsoleCommand(1, 22879, 0x762));
  assert(ReturnsFromConsoleCommand(2, 23329, 0x774));
  assert(ReturnsFromConsoleCommand(5, 23329, 0x774));
  // A five-byte jump over the call covers the two-byte test after it as well.
  assert(ReturnsFromConsoleCommand(1, 22879, 0x764));
  assert(ReturnsFromConsoleCommand(2, 23329, 0x776));
  // Another call in the same function (it reads the line's parameters), the
  // same ID in the other numbering, another function, no library.
  assert(!ReturnsFromConsoleCommand(2, 23329, 0x722));
  assert(!ReturnsFromConsoleCommand(1, 22879, 0x774));
  assert(!ReturnsFromConsoleCommand(1, 23329, 0x774));
  assert(!ReturnsFromConsoleCommand(2, 22879, 0x762));
  assert(!ReturnsFromConsoleCommand(2, 23326, 0x774));
  assert(!ReturnsFromConsoleCommand(0, 23329, 0x774));
}

}  // namespace

int main()
{
  TestTheReturnFromACommandIsRecognized();
  TestNamesTheCommandOfAHandler();
  TestTheFirstOfSeveralFunctionsCounts();
  TestWhichFunctionsMayCarryOutACommand();
  TestOtherPointersToTheFunctionAreNoCommand();
  TestDamagedImages();
  return 0;
}
