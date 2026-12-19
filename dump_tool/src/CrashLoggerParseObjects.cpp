#include "CrashLoggerParseCore.h"
#include "CrashLoggerParseCorePriv.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>

namespace skydiag::dump_tool {
namespace crashlogger_core {

using detail::NextLineAscii;

bool IsVanillaDlcEspAsciiLower(std::string_view espLower)
{
  if (espLower == "skyrim.esm" || espLower == "update.esm" ||
      espLower == "dawnguard.esm" || espLower == "hearthfires.esm" ||
      espLower == "dragonborn.esm") {
    return true;
  }
  // Creation Club content (ccbgssse001-fish.esm, ccqdrsse001-survivalmode.esl):
  // a master or light master, as PluginRules' IsCreationClubPluginName has
  // it. A mod's plugin can start with "cc" too (CC's Enhanced Ore Veins.esp).
  const bool masterOrLight = espLower.size() > 4u &&
    (espLower.substr(espLower.size() - 4u) == ".esm" || espLower.substr(espLower.size() - 4u) == ".esl");
  return masterOrLight && espLower[0] == 'c' && espLower[1] == 'c';
}

std::uint32_t LocationWeight(std::string_view loc)
{
  const std::string lower = AsciiLower(loc);
  if (lower == "rcx" || lower == "rdx" || lower == "r8" || lower == "r9") return 12;
  if (lower == "rdi" || lower == "rsi") return 10;
  if (lower == "rax" || lower == "rbx") return 8;
  if (lower.size() == 3 && lower[0] == 'r' && lower[1] == '1' &&
      lower[2] >= '0' && lower[2] <= '5') return 6;
  if (lower.size() >= 4 && lower.substr(0, 3) == "rsp") {
    auto plusPos = lower.find('+');
    if (plusPos != std::string::npos && plusPos + 1 < lower.size()) {
      unsigned long offset = 0;
      try {
        offset = std::stoul(lower.substr(plusPos + 1), nullptr, 16);
      } catch (...) {
        return 3;
      }
      if (offset <= 0xFF) return 5;
      if (offset <= 0x3FF) return 3;
      return 1;
    }
    return 5;
  }
  return 3;
}

std::uint32_t TypeWeight(std::string_view objType)
{
  const std::string lower = AsciiLower(objType);
  if (lower.find("character") != std::string::npos ||
      lower.find("actor") != std::string::npos ||
      lower.find("tesnpc") != std::string::npos) return 8;
  if (lower.find("tesobjectrefr") != std::string::npos ||
      lower.find("tescell") != std::string::npos ||
      lower.find("tesworldspace") != std::string::npos) return 6;
  if (lower.find("tes") != std::string::npos) return 4;
  if (lower.find("bsfadenode") != std::string::npos ||
      lower.find("ninode") != std::string::npos) return 2;
  return 1;
}

bool LooksLikePluginExtension(std::string_view s)
{
  if (s.size() < 5) return false;
  const std::string lower = AsciiLower(s);
  return lower.size() >= 4 &&
    (lower.substr(lower.size() - 4) == ".esp" ||
     lower.substr(lower.size() - 4) == ".esm" ||
     lower.substr(lower.size() - 4) == ".esl");
}

std::string ExtractFormIdBefore(std::string_view line, std::size_t pos)
{
  // "[0x0001ABCD]" with some spaces fits in this; looking further back for the
  // '[' made a line of many references quadratic.
  constexpr std::size_t kMaxFormIdText = 64;
  if (pos == 0) return {};
  std::size_t p = pos;
  while (p > 0 && (line[p - 1] == ' ' || line[p - 1] == '\t')) --p;
  if (p == 0 || line[p - 1] != ']') return {};
  --p;
  const std::size_t windowStart = p > kMaxFormIdText ? p - kMaxFormIdText : 0;
  auto bracket = line.substr(windowStart, p - windowStart).rfind('[');
  if (bracket == std::string_view::npos) return {};
  bracket += windowStart;
  std::string_view inside = line.substr(bracket + 1, p - bracket - 1);
  while (!inside.empty() && (inside.front() == ' ' || inside.front() == '\t')) inside.remove_prefix(1);
  while (!inside.empty() && (inside.back() == ' ' || inside.back() == '\t')) inside.remove_suffix(1);
  if (inside.size() < 3 || inside[0] != '0' || (inside[1] != 'x' && inside[1] != 'X')) return {};
  for (std::size_t i = 2; i < inside.size(); ++i) {
    if (!std::isxdigit(static_cast<unsigned char>(inside[i]))) return {};
  }
  return std::string(inside);
}

namespace {

// The next occurrence of a needle at or after a position that only grows: the
// last answer is reused while it still lies ahead, and "none" stays none. A
// line is then scanned once per needle; searching again for every '(' made a
// crafted line of one megabyte of '(' take hours.
class ForwardFinder
{
public:
  ForwardFinder(std::string_view text, std::string_view needle) : text_(text), needle_(needle) {}

  std::size_t Next(std::size_t from)
  {
    if (!valid_ || from < from_ || (found_ != std::string_view::npos && found_ < from)) {
      found_ = text_.find(needle_, from);
      from_ = from;
      valid_ = true;
    }
    return found_;
  }

private:
  std::string_view text_;
  std::string_view needle_;
  std::size_t from_ = 0;
  std::size_t found_ = std::string_view::npos;
  bool valid_ = false;
};

}  // namespace

std::vector<EspRefEntry> ExtractEspRefsFromLine(std::string_view line)
{
  std::vector<EspRefEntry> results;
  std::size_t pos = 0;
  ForwardFinder fileUpper(line, "File:");
  ForwardFinder fileLower(line, "file:");
  ForwardFinder quote(line, "\"");
  ForwardFinder closeParen(line, ")");
  ForwardFinder quoteCloseParen(line, "\")");

  while (pos < line.size()) {
    auto nextParen = line.find('(', pos);
    auto nextFile = fileUpper.Next(pos);
    if (nextFile == std::string_view::npos) nextFile = fileLower.Next(pos);

    if (nextParen == std::string_view::npos && nextFile == std::string_view::npos) break;

    // Handle File: pattern if it comes before next paren
    if (nextFile != std::string_view::npos &&
        (nextParen == std::string_view::npos || nextFile < nextParen)) {
      auto fq = quote.Next(nextFile + 5);
      if (fq == std::string_view::npos) { pos = nextFile + 5; continue; }
      auto fqe = quote.Next(fq + 1);
      if (fqe == std::string_view::npos) { pos = fq + 1; continue; }
      std::string_view name = line.substr(fq + 1, fqe - (fq + 1));
      // Quoting already gives us an exact filename boundary. Spaces are valid
      // in Skyrim plugin filenames (for example "JK's Skyrim.esp").
      if (LooksLikePluginExtension(name)) {
        EspRefEntry entry;
        entry.esp_name = std::string(name);
        entry.form_id = ExtractFormIdBefore(line, nextFile);
        results.push_back(std::move(entry));
      }
      pos = fqe + 1;
      continue;
    }

    // Handle paren pattern
    auto cp = closeParen.Next(nextParen + 1);
    if (cp == std::string_view::npos) { pos = nextParen + 1; continue; }

    if (nextParen + 1 < line.size() && line[nextParen + 1] == '"') {
      auto endq = quoteCloseParen.Next(nextParen + 2);
      if (endq != std::string_view::npos) {
        std::string_view name = line.substr(nextParen + 2, endq - (nextParen + 2));
        if (LooksLikePluginExtension(name)) {
          EspRefEntry entry;
          entry.esp_name = std::string(name);
          entry.form_id = ExtractFormIdBefore(line, nextParen);
          results.push_back(std::move(entry));
        }
        pos = endq + 2;
      } else {
        pos = nextParen + 2;
      }
      continue;
    }

    // Unquoted
    std::string_view inside = line.substr(nextParen + 1, cp - (nextParen + 1));
    while (!inside.empty() && (inside.front() == ' ' || inside.front() == '\t')) inside.remove_prefix(1);
    while (!inside.empty() && (inside.back() == ' ' || inside.back() == '\t')) inside.remove_suffix(1);
    if (LooksLikePluginExtension(inside) && inside.find(' ') == std::string_view::npos) {
      EspRefEntry entry;
      entry.esp_name = std::string(inside);
      entry.form_id = ExtractFormIdBefore(line, nextParen);
      results.push_back(std::move(entry));
    }
    pos = cp + 1;
  }

  return results;
}

std::vector<std::string> ExtractEspNamesFromLine(std::string_view line)
{
  auto refs = ExtractEspRefsFromLine(line);
  std::vector<std::string> results;
  results.reserve(refs.size());
  for (auto& r : refs) {
    results.push_back(std::move(r.esp_name));
  }
  return results;
}

std::string_view ObjectPayloadAfterLocation(std::string_view line)
{
  const auto colon = line.find(':');
  if (colon != std::string_view::npos) {
    line = line.substr(colon + 1);
  }
  return TrimLeftAscii(line);
}

std::string ExtractObjectType(std::string_view line)
{
  auto open = line.find('(');
  while (open != std::string_view::npos) {
    auto close = line.find(')', open + 1);
    if (close == std::string_view::npos) break;
    std::string_view inside = line.substr(open + 1, close - (open + 1));
    if (!inside.empty() && inside.back() == '*') {
      if (!LooksLikePluginExtension(inside)) {
        return std::string(inside);
      }
    }
    open = line.find('(', close + 1);
  }

  std::string_view payload = ObjectPayloadAfterLocation(line);
  if (payload.empty() || payload.front() == '(' || payload.front() == '[' || payload.front() == '"') {
    return {};
  }

  const auto typeEnd = payload.find_first_of(" \t\"[({");
  std::string_view typeName = typeEnd == std::string_view::npos ? payload : payload.substr(0, typeEnd);
  typeName = TrimAscii(typeName);
  if (typeName.empty() || LooksLikePluginExtension(typeName)) {
    return {};
  }
  return std::string(typeName);
}

std::string ExtractSimplifiedObjectName(std::string_view line)
{
  std::string_view payload = ObjectPayloadAfterLocation(line);
  if (payload.empty() || payload.front() == '(' || payload.front() == '[') {
    return {};
  }

  const auto quote = payload.find('"');
  if (quote == std::string_view::npos) {
    return {};
  }

  const auto bracket = payload.find('[');
  if (bracket != std::string_view::npos && bracket < quote) {
    return {};
  }

  const auto paren = payload.find('(');
  if (paren != std::string_view::npos && paren < quote) {
    return {};
  }

  const auto endq = payload.find('"', quote + 1);
  if (endq == std::string_view::npos) {
    return {};
  }

  return std::string(payload.substr(quote + 1, endq - quote - 1));
}

std::string ExtractObjectName(std::string_view line)
{
  auto typeEnd = line.find("*) ");
  if (typeEnd == std::string_view::npos) {
    return ExtractSimplifiedObjectName(line);
  }
  auto afterType = line.substr(typeEnd + 3);
  if (afterType.empty() || afterType[0] != '"') return {};
  auto endq = afterType.find('"', 1);
  if (endq == std::string_view::npos) return {};
  return std::string(afterType.substr(1, endq - 1));
}

std::string ExtractLocation(std::string_view trimmed)
{
  auto colon = trimmed.find(':');
  if (colon == std::string_view::npos || colon == 0) return {};
  std::string_view loc = trimmed.substr(0, colon);
  while (!loc.empty() && (loc.back() == ' ' || loc.back() == '\t')) loc.remove_suffix(1);
  return std::string(loc);
}

std::vector<std::string> ParseCrashLoggerObjectTypesAscii(std::string_view logUtf8)
{
  std::vector<std::string> types;
  std::string_view remaining = logUtf8;
  std::string_view line;
  enum class Section { kOther, kObjects, kRegisters, kCppException };
  Section section = Section::kOther;
  while (NextLineAscii(remaining, line)) {
    const bool isHeader = !line.empty() && line.front() != '\t' && line.front() != ' ' && line.back() == ':';
    if (isHeader) {
      section = ContainsCaseInsensitiveAscii(line, "POSSIBLE RELEVANT OBJECTS") ? Section::kObjects
                : ContainsCaseInsensitiveAscii(line, "REGISTERS")               ? Section::kRegisters
                : ContainsCaseInsensitiveAscii(line, "C++ EXCEPTION")           ? Section::kCppException
                                                                                : Section::kOther;
      continue;
    }
    std::string type;
    if (section == Section::kCppException) {
      // The thrown object's type: "Type: (std::bad_alloc*)" (Crash Logger
      // 1.25), "Type: std::bad_alloc" (older). It is in no other section.
      const std::string_view trimmed = TrimAscii(line);
      if (!StartsWithCaseInsensitiveAscii(trimmed, "Type:")) {
        continue;
      }
      std::string_view value = TrimAscii(trimmed.substr(5));
      if (!value.empty() && value.front() == '(' && value.back() == ')') {
        value = TrimAscii(value.substr(1, value.size() - 2));
      }
      for (const std::string_view prefix : { std::string_view("class "), std::string_view("struct ") }) {
        if (StartsWithCaseInsensitiveAscii(value, prefix)) {
          value = TrimAscii(value.substr(prefix.size()));
        }
      }
      type.assign(value.begin(), value.end());
    } else if (section == Section::kObjects) {
      type = ExtractObjectType(TrimAscii(line));
    } else if (section == Section::kRegisters) {
      // Only a pointer type in parentheses ("RCX 0x... (NiTriShape*)"); the
      // fallback would take the register name of "RAX 0x0 (size_t) [0]".
      type = ExtractObjectType(TrimAscii(line));
      if (type.empty() || type.back() != '*') {
        continue;
      }
    } else {
      continue;
    }
    while (!type.empty() && (type.back() == '*' || type.back() == ' ')) {
      type.pop_back();
    }
    if (!type.empty() && std::find(types.begin(), types.end(), type) == types.end()) {
      types.push_back(std::move(type));
    }
  }
  return types;
}

namespace {

// Leading tabs (or groups of four spaces) before a Crash Logger log line.
std::size_t IndentDepth(std::string_view line)
{
  std::size_t depth = 0;
  std::size_t spaces = 0;
  for (const char c : line) {
    if (c == '\t') {
      ++depth;
      spaces = 0;
    } else if (c == ' ') {
      if (++spaces == 4) {
        ++depth;
        spaces = 0;
      }
    } else {
      break;
    }
  }
  return depth;
}

// "RBP 0x...", "R9  0x...", or the older "RDI: (...)": the register's name.
std::optional<std::string> RegisterNameAtLineStart(std::string_view trimmed)
{
  const auto end = trimmed.find_first_of(" \t:");
  const std::string name = AsciiLower(trimmed.substr(0, end));
  static constexpr std::string_view kRegisters[] = {
    "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "rip",
    "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
  };
  for (const auto reg : kRegisters) {
    if (name == reg) {
      std::string upper(trimmed.substr(0, end));
      for (auto& c : upper) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      }
      return upper;
    }
  }
  return std::nullopt;
}

}  // namespace

// Only relative Data assets can be looked up in the MO2 index. Crash Logger
// often prints a bare script or a mesh path relative to meshes.
static std::string RegisterAssetPath(std::string_view value)
{
  if (value.size() <= 4 || value.size() > 240 || value.find_first_of(":*?\"<>|") != value.npos ||
      std::ranges::any_of(value, [](unsigned char ch) { return ch < 32; })) return {};
  std::string path(value);
  std::replace(path.begin(), path.end(), '/', '\\');
  if (AsciiLower(path).starts_with("data\\")) path.erase(0, 5);
  auto rest = std::string_view(path);
  for (;;) {
    const auto slash = rest.find('\\');
    const auto part = rest.substr(0, slash);
    if (part.empty() || part.front() == ' ' || part.back() == ' ' || part.back() == '.') return {};
    if (slash == rest.npos) break;
    rest.remove_prefix(slash + 1);
  }
  if (rest.size() <= 4) return {};
  const auto lower = AsciiLower(path);
  if (lower.ends_with(".pex")) {
    if (lower.starts_with("scripts\\")) return path;
    return lower.find('\\') == lower.npos ? "scripts\\" + path : std::string{};
  }
  if (lower.ends_with(".nif")) return lower.starts_with("meshes\\") ? path : "meshes\\" + path;
  if (lower.ends_with(".dds") && lower.starts_with("textures\\")) return path;
  return {};
}

std::vector<RegisterAsset> ParseRegisterAssetsAscii(std::string_view logUtf8)
{
  std::vector<RegisterAsset> result;
  std::string reg;
  std::string_view line;
  bool registers = false;
  while (result.size() < 12 && NextLineAscii(logUtf8, line)) {
    const auto row = TrimAscii(line);
    if (!registers) {
      registers = row == "REGISTERS:";
      continue;
    }
    if (row == "STACK:" || row == "MODULES:" || row == "PLUGINS:" ||
        row == "SKSE PLUGINS:" || row.starts_with("CALL STACK") || row.starts_with("PROBABLE CALL STACK")) break;
    if (row.empty() || row.size() > 2048) continue;
    if (auto location = RegisterNameAtLineStart(row)) {
      reg = *location;
    } else if (reg.empty() || !(row.starts_with("File:") || row.starts_with("EffectTexture[") ||
                                row.starts_with("Texture:") || row.starts_with("Model:"))) {
      continue;
    }
    auto fields = row;
    while (result.size() < 12) {
      const auto open = fields.find('"');
      if (open == fields.npos) break;
      fields.remove_prefix(open + 1);
      const auto close = fields.find('"');
      if (close == fields.npos) break;
      const auto path = RegisterAssetPath(fields.substr(0, close));
      if (!path.empty() && std::ranges::none_of(result, [&](const auto& item) {
            return item.location == reg && AsciiLower(item.path) == AsciiLower(path);
          })) {
        result.push_back({ reg, path });
      }
      fields.remove_prefix(close + 1);
    }
  }
  return result;
}

std::vector<CrashLoggerObjectRef> ParseCrashLoggerObjectRefsAscii(
  std::string_view logUtf8, bool* ambiguousSpellArgument)
{
  if (ambiguousSpellArgument) *ambiguousSpellArgument = false;
  bool sawSpellArgument = false;
  bool inSpellArgument = false;
  std::vector<CrashLoggerObjectRef> results;
  if (logUtf8.empty()) return results;

  std::string_view remaining = logUtf8;
  std::string_view line;

  enum class Section { kNone, kPossibleObjects, kRegisters };
  Section section = Section::kNone;
  std::string currentRegister;
  std::size_t registerDepth = 0;
  std::string registerType;
  std::string registerName;
  std::string registerFormId;
  std::size_t registerRefStart = 0;
  std::size_t registerBlockRefStart = 0;
  bool inRegisterUserData = false;
  std::unordered_map<std::string, std::size_t> registerRefIndexByEspLower;

  const auto appendRegisterRef = [&](const EspRefEntry& entry) {
    const std::string espLower = AsciiLower(entry.esp_name);
    if (IsVanillaDlcEspAsciiLower(espLower)) {
      return;
    }
    const std::string resolvedFormId = entry.form_id.empty() ? registerFormId : entry.form_id;
    if (const auto it = registerRefIndexByEspLower.find(espLower); it != registerRefIndexByEspLower.end()) {
      auto& existing = results[it->second];
      if (existing.form_id.empty() && !resolvedFormId.empty()) {
        existing.form_id = resolvedFormId;
      }
      if (existing.object_name.empty() && !registerName.empty()) {
        existing.object_name = registerName;
      }
      return;
    }
    CrashLoggerObjectRef ref;
    ref.location = currentRegister;
    ref.object_type = registerType;
    ref.esp_name = entry.esp_name;
    ref.object_name = registerName;
    ref.form_id = resolvedFormId;
    ref.relevance_score = LocationWeight(currentRegister) + TypeWeight(registerType);
    registerRefIndexByEspLower.emplace(espLower, results.size());
    results.push_back(std::move(ref));
  };

  while (NextLineAscii(remaining, line)) {

    // Section detection
    if (ContainsCaseInsensitiveAscii(line, "POSSIBLE RELEVANT OBJECTS")) {
      section = Section::kPossibleObjects;
      inRegisterUserData = false;
      continue;
    }
    if (ContainsCaseInsensitiveAscii(line, "REGISTERS:")) {
      section = Section::kRegisters;
      currentRegister.clear();
      inRegisterUserData = false;
      continue;
    }
    // End of sections
    if (section != Section::kNone) {
      if (ContainsCaseInsensitiveAscii(line, "MODULES:") ||
          ContainsCaseInsensitiveAscii(line, "PROBABLE CALL STACK") ||
          ContainsCaseInsensitiveAscii(line, "CALL STACK") ||
          ContainsCaseInsensitiveAscii(line, "STACK:") ||
          ContainsCaseInsensitiveAscii(line, "C++ EXCEPTION:")) {
        section = Section::kNone;
        continue;
      }
    }

    if (section == Section::kPossibleObjects) {
      const std::string_view trimmed = TrimLeftAscii(line);
      if (trimmed.empty()) continue;

      if (StartsWithCaseInsensitiveAscii(trimmed, "Modified by:")) {
        continue;
      }

      std::string location = ExtractLocation(trimmed);
      if (location.empty()) continue;

      std::string objType = ExtractObjectType(trimmed);
      std::string objName = ExtractObjectName(trimmed);

      auto espRefs = ExtractEspRefsFromLine(trimmed);
      if (espRefs.empty()) continue;

      for (const auto& entry : espRefs) {
        const std::string lower = AsciiLower(entry.esp_name);
        if (IsVanillaDlcEspAsciiLower(lower)) continue;

        CrashLoggerObjectRef ref;
        ref.location = location;
        ref.object_type = objType;
        ref.esp_name = entry.esp_name;
        ref.object_name = objName;
        ref.form_id = entry.form_id;
        ref.relevance_score = LocationWeight(location) + TypeWeight(objType);
        results.push_back(std::move(ref));
      }
    } else if (section == Section::kRegisters) {
      const std::string_view trimmed = TrimLeftAscii(line);
      if (trimmed.empty()) {
        section = Section::kNone;
        inRegisterUserData = false;
        continue;
      }

      // Real logs indent register lines one tab ("\tRBP 0x... (TESObjectBOOK*)")
      // and the object's own fields one tab deeper ("\t\tFile: \"X.esp\"").
      // NiAVObject/mesh nodes (BSTriShape*, NiNode*, BSFadeNode*, ...) attach
      // their owning TESObjectREFR one tab deeper again under
      // "\t\tChecking User Data:" / "\t\tChecking TESObjectREFR:", while deeper
      // lines such as "ParentCell:" or "Checking Parent:" describe other
      // objects (where the player stood, parent scene nodes) and are ignored.
      const std::size_t depth = IndentDepth(line);
      if (const auto reg = RegisterNameAtLineStart(trimmed)) {
        currentRegister = *reg;
        registerDepth = depth;
        registerType = ExtractObjectType(trimmed);
        // Check before filtering official plugins or aggregating by ESP.
        // Older logs omit the pointer suffix and sometimes the RE prefix.
        inSpellArgument = (*reg == "RCX" || *reg == "RDX" || *reg == "R8" || *reg == "R9") &&
          (registerType == "SpellItem" || registerType == "RE::SpellItem" ||
           registerType == "SpellItem*" || registerType == "RE::SpellItem*");
        if (inSpellArgument) {
          if (ambiguousSpellArgument && sawSpellArgument) *ambiguousSpellArgument = true;
          sawSpellArgument = true;
        }
        registerName = ExtractObjectName(trimmed);
        registerFormId.clear();
        registerRefStart = results.size();
        registerBlockRefStart = results.size();
        inRegisterUserData = false;
        registerRefIndexByEspLower.clear();
        for (const auto& entry : ExtractEspRefsFromLine(trimmed)) {
          appendRegisterRef(entry);
        }
        continue;
      }
      if (currentRegister.empty()) {
        continue;
      }
      if (depth == registerDepth + 1) {
        if (StartsWithCaseInsensitiveAscii(trimmed, "Checking User Data:") ||
            StartsWithCaseInsensitiveAscii(trimmed, "Checking TESObjectREFR:")) {
          inRegisterUserData = true;
          registerFormId.clear();
          registerBlockRefStart = results.size();
          continue;
        }
        inRegisterUserData = false;
      } else if (!(inRegisterUserData && depth == registerDepth + 2)) {
        continue;
      }
      if (StartsWithCaseInsensitiveAscii(trimmed, "Modified by:")) {
        if (inSpellArgument && ambiguousSpellArgument) *ambiguousSpellArgument = true;
        continue;
      }
      if (StartsWithCaseInsensitiveAscii(trimmed, "FormID:")) {
        registerFormId = std::string(TrimAscii(trimmed.substr(7)));
        const std::size_t backfillStart = inRegisterUserData ? registerBlockRefStart : registerRefStart;
        for (std::size_t i = backfillStart; i < results.size(); ++i) {
          if (results[i].form_id.empty()) {
            results[i].form_id = registerFormId;
          }
        }
        continue;
      }
      if (StartsWithCaseInsensitiveAscii(trimmed, "Name:")) {
        std::string_view value = TrimAscii(trimmed.substr(5));
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
          value = value.substr(1, value.size() - 2);
        }
        if (depth == registerDepth + 1 || registerName.empty()) {
          registerName = std::string(value);
          for (std::size_t i = registerRefStart; i < results.size(); ++i) {
            if (results[i].object_name.empty()) {
              results[i].object_name = registerName;
            }
          }
        }
        continue;
      }
      for (const auto& entry : ExtractEspRefsFromLine(trimmed)) {
        appendRegisterRef(entry);
      }
    }
  }

  std::stable_sort(results.begin(), results.end(), [](const CrashLoggerObjectRef& a, const CrashLoggerObjectRef& b) {
    return a.relevance_score > b.relevance_score;
  });

  return results;
}

std::vector<CrashLoggerObjectRef> AggregateCrashLoggerObjectRefs(
    const std::vector<CrashLoggerObjectRef>& refs)
{
  struct Group {
    std::string canonical_esp;
    std::string best_object_type;
    std::string best_location;
    std::string object_name;
    std::string best_form_id;
    std::uint32_t ref_count = 0;
    std::uint32_t max_score = 0;
    bool best_is_location = false;
  };

  std::unordered_map<std::string, std::size_t> indexByLower;
  std::vector<Group> groups;

  for (const auto& ref : refs) {
    const std::string lower = AsciiLower(ref.esp_name);
    const bool refIsLocation = IsLocationObjectTypeAscii(ref.object_type);
    auto it = indexByLower.find(lower);
    if (it == indexByLower.end()) {
      indexByLower[lower] = groups.size();
      Group g;
      g.canonical_esp = ref.esp_name;
      g.best_object_type = ref.object_type;
      g.best_location = ref.location;
      g.object_name = ref.object_name;
      g.best_form_id = ref.form_id;
      g.ref_count = 1;
      g.max_score = ref.relevance_score;
      g.best_is_location = refIsLocation;
      groups.push_back(std::move(g));
    } else {
      auto& g = groups[it->second];
      g.ref_count++;
      // Never let a location-context ref (TESObjectCELL/TESWorldSpace/BGSLocation/TESRegion)
      // hide a real non-location object ref (e.g. Character*, TESObjectREFR*) from the same ESP.
      const bool replaceBest =
        (g.best_is_location && !refIsLocation) ||
        (g.best_is_location == refIsLocation && ref.relevance_score > g.max_score);
      if (replaceBest) {
        g.max_score = ref.relevance_score;
        g.best_object_type = ref.object_type;
        g.best_location = ref.location;
        g.best_is_location = refIsLocation;
        if (!ref.object_name.empty() || g.object_name.empty()) {
          g.object_name = ref.object_name;
        }
        if (!ref.form_id.empty()) g.best_form_id = ref.form_id;
      }
      if (g.object_name.empty() && !ref.object_name.empty()) {
        g.object_name = ref.object_name;
      }
      if (g.best_form_id.empty() && !ref.form_id.empty()) {
        g.best_form_id = ref.form_id;
      }
    }
  }

  std::stable_sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) {
    if (a.best_is_location != b.best_is_location) {
      return !a.best_is_location;
    }
    return a.max_score > b.max_score;
  });

  std::vector<CrashLoggerObjectRef> result;
  result.reserve(std::min<std::size_t>(groups.size(), 8));
  for (const auto& g : groups) {
    if (result.size() >= 8) break;
    CrashLoggerObjectRef r;
    r.location = g.best_location;
    r.object_type = g.best_object_type;
    r.esp_name = g.canonical_esp;
    r.object_name = g.object_name;
    r.form_id = g.best_form_id;
    r.relevance_score = g.max_score;
    result.push_back(std::move(r));
  }
  return result;
}

bool IsLocationObjectTypeAscii(std::string_view objType)
{
  std::string lower = AsciiLower(TrimAscii(objType));
  while (!lower.empty() && (lower.back() == '*' || lower.back() == ' ')) {
    lower.pop_back();
  }
  return lower.find("tesobjectcell") != std::string::npos ||
         lower.find("tesworldspace") != std::string::npos ||
         lower == "bgslocation" ||
         lower == "tesregion";
}

std::vector<CrashLoggerObjectRef> ParseCrashLoggerUnattributedObjectsAscii(std::string_view logUtf8)
{
  std::vector<CrashLoggerObjectRef> out;
  const std::size_t sectionStart = logUtf8.find("POSSIBLE RELEVANT OBJECTS:");
  if (sectionStart == std::string_view::npos) {
    return out;
  }
  const std::size_t sectionEnd = logUtf8.find('\n', sectionStart);
  if (sectionEnd == std::string_view::npos) {
    return out;
  }
  logUtf8.remove_prefix(sectionEnd + 1);
  std::string_view line;
  while (NextLineAscii(logUtf8, line)) {
    if (line.empty() || (line[0] != '\t' && line[0] != ' ')) {
      break;  // end of the section
    }
    const std::string_view trimmed = TrimLeftAscii(line);
    if (trimmed.empty() || StartsWithCaseInsensitiveAscii(trimmed, "Modified by:") || !ExtractEspRefsFromLine(trimmed).empty()) {
      continue;
    }
    const std::string location = ExtractLocation(trimmed);
    if (location.empty()) {
      continue;
    }
    CrashLoggerObjectRef ref;
    ref.location = location;
    ref.object_type = ExtractObjectType(trimmed);
    ref.object_name = ExtractObjectName(trimmed);
    const std::size_t formStart = trimmed.find("[0x");
    if (formStart != std::string_view::npos) {
      const std::size_t formEnd = trimmed.find(']', formStart);
      if (formEnd != std::string_view::npos) {
        ref.form_id = std::string(trimmed.substr(formStart + 1, formEnd - formStart - 1));
      }
    }
    if ((ref.object_name.empty() && ref.form_id.empty()) || IsLocationObjectTypeAscii(ref.object_type)) {
      continue;  // a bare pointer type, or only where the player was
    }
    ref.relevance_score = LocationWeight(location) + TypeWeight(ref.object_type);
    out.push_back(std::move(ref));
  }
  std::stable_sort(out.begin(), out.end(), [](const CrashLoggerObjectRef& a, const CrashLoggerObjectRef& b) {
    return a.relevance_score > b.relevance_score;
  });
  if (out.size() > 6) {
    out.resize(6);
  }
  return out;
}

}  // namespace crashlogger_core
}  // namespace skydiag::dump_tool
