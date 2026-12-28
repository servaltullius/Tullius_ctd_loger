#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace skydiag::dump_tool {

struct ConsoleCommandInfo
{
  std::string name;   // "CenterOnCell"
  std::string alias;  // "COC"; empty when the command has none
};

struct ConsoleCommandMatch
{
  std::size_t index = 0;  // which of the functions asked for
  ConsoleCommandInfo command;
};

// ADR-0050: the first of functions (their starts, as offsets in SkyrimSE.exe)
// that carries out a console command, and which one. The game keeps its
// commands in a table in its data, one entry per command with its names and
// that function, and the table is readable in the file although the code is
// encrypted there. image is the game's file as it is laid out in memory
// (sections at their RVAs). A function that more than one entry has does not
// count: a few commands share one, which then does not say which of them ran.
std::optional<ConsoleCommandMatch> FindConsoleCommand(
  std::span<const std::uint8_t> image, std::span<const std::uint64_t> functions);

// ADR-0050: whether the function may carry out a console command of the game: the
// table has it, for several commands too, or image is not the game's file.
bool MayCarryOutConsoleCommand(std::span<const std::uint8_t> image, std::uint64_t function);

// ADR-0050: whether a return address in SkyrimSE.exe is the one of the call that
// carries out a console command. The table in memory can hold functions of mods,
// which the file does not show; the game calls all of them from one place.
// function: the Address Library ID of the function the address lies in, in the
// numbering of libraryFormat (AddressLibrary::Format). offset: from its start.
bool ReturnsFromConsoleCommand(std::int32_t libraryFormat, std::uint64_t function, std::uint64_t offset);

}  // namespace skydiag::dump_tool
