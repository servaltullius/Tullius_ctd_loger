#include "ScriptEvidence.h"

#include "Analyzer.h"
#include "Mo2Index.h"
#include "SkyrimDiagStringUtil.h"

#include <Windows.h>
#include <lz4frame.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <fstream>
#include <unordered_set>

namespace skydiag::dump_tool {

bool IsScriptOverwrite(const AnalysisResult& r)
{
  const auto& f = r.fault_instruction;
  return r.signature_match && r.signature_match->id == "PAPYRUS_SCRIPT_LOAD" &&
    r.exc_code == 0xc0000005u && !r.is_second_fault_capture && !r.second_fault_lead &&
    !r.earlier_exception.detected && f.verdict == "noncanonical" && f.access == "write" &&
    f.address_matches && f.access_size == 1 && f.mnemonic == "mov" && f.scale == 1 &&
    !f.index_register.empty() && f.index_register == f.overwritten_text_register &&
    f.overwritten_text.size() == 8 && f.base_value >= 4104 && f.base_value <= 65535;
}

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr std::size_t kMaxBytes = 4u << 20;

bool Upper(char c) { return c >= 'A' && c <= 'Z'; }
bool Lower(char c) { return c >= 'a' && c <= 'z'; }

struct Token {
  std::string_view name;
  unsigned files = 0;
};

std::vector<Token> NearbyNames(std::string_view stack, std::string_view overwritten)
{
  std::vector<Token> result;
  const auto pos = stack.find(overwritten);
  if (pos == stack.npos) return result;
  // Require the same eight overwritten bytes nearby. Dead stack space
  // alone is not evidence. Use distinct identifier prefixes, never prose.
  for (std::size_t i = 0; i < stack.size();) {
    const auto start = i;
    while (i < stack.size() && (Upper(stack[i]) || Lower(stack[i]))) ++i;
    const auto name = stack.substr(start, i - start);
    ++i;
    if (start + 512 < pos || start > pos + 512 || name.size() < 8 || name.size() > 96 ||
        !Upper(name[0]) || !Lower(name[1])) continue;
    std::size_t j = 2;
    while (j < name.size() && Lower(name[j])) ++j;
    if (j == name.size() || std::ranges::any_of(result, [&](const Token& t) {
          return name.starts_with(t.name.substr(0, 8));
        })) continue;
    if (result.size() == 16) return {};
    result.push_back({name});
  }
  return result;
}

// The SE BSA frame includes its uncompressed size before the LZ4 frame.
// Never allocate from the LZ4 header, and reject trailing or short data.
bool Decode(std::string_view source, std::string& dest, std::size_t& budget)
{
  if (source.size() < 8) return false;
  std::uint32_t size = 0;
  std::memcpy(&size, source.data(), sizeof(size));
  if (!size || size > kMaxBytes || size > budget) return false;
  budget -= size;
  dest.resize(size);
  source.remove_prefix(4);
  LZ4F_dctx* context = nullptr;
  if (LZ4F_isError(LZ4F_createDecompressionContext(&context, LZ4F_VERSION))) return false;
  auto in = source.size();
  auto out = dest.size();
  const auto rc = LZ4F_decompress(context, dest.data(), &out, source.data(), &in, nullptr);
  LZ4F_freeDecompressionContext(context);
  return !rc && out == size && in == source.size();
}

struct Match {
  std::wstring file;
  BsaProvider owner;
  std::uint32_t prefixes = 0;
  std::uint32_t full = 0;
  bool exact = false;
};

class Scanner final : public ScriptVisitor
{
public:
  Scanner(std::string_view stack, const FaultInstructionInfo& fault, ScriptEvidence& result) :
    stack_(stack), fault_(fault), result_(result), tokens_(NearbyNames(stack, fault.overwritten_text)) {}

  void Loose(const fs::path& root, const std::wstring& mod) override
  {
    if (result_.limited) return;
    const auto dir = root / L"scripts";
    const auto attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
      ++result_.skipped;
      return;
    }
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
      if (++entries_ > 250000 || Expired()) {
        result_.limited = true;
        break;
      }
      const auto& file = it->path();
      auto leaf = file.filename().wstring();
      if (!Claim(leaf)) continue;
      const auto flags = GetFileAttributesW(file.c_str());
      const auto size = it->file_size(ec);
      if (ec || (flags & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || size > kMaxBytes) {
        ++result_.skipped;
        ec.clear();
        continue;
      }
      std::ifstream input(file, std::ios::binary);
      if (!Read(input, static_cast<std::size_t>(size), false, false, leaf, {mod, {}, {}})) ++result_.skipped;
    }
    if (ec) ++result_.skipped;
  }

  void Member(std::istream& input, const BsaProvider& provider, std::wstring leaf, std::uint32_t offset,
              std::uint32_t size, bool embedded, bool compressed) override
  {
    if (!Claim(leaf)) return;
    input.clear();
    input.seekg(offset);
    if (!Read(input, size, embedded, compressed, leaf, provider)) ++result_.skipped;
  }

  void Finish()
  {
    if (result_.limited) return;
    std::uint32_t unique = 0;
    for (std::size_t i = 0; i < tokens_.size(); ++i) {
      if (tokens_[i].files == 1) unique |= 1u << i;
    }
    const Match* best = nullptr;
    const bool anyExact = std::ranges::any_of(hits_, [](const Match& m) { return m.exact; });
    for (const auto& hit : hits_) {
      const auto count = std::popcount(unique & hit.prefixes);
      if (anyExact ? !hit.exact : (count < 2 || !(unique & hit.full))) continue;
      if (best) {
        result_.ambiguous = true;
        return;
      }
      best = &hit;
    }
    if (!best) return;
    // Identifier remnants alone cannot distinguish a vanilla loader's
    // scripts from other game activity. Do not send users after Data.
    if (!best->exact && skydiag::WideLower(best->owner.mod) == L"data") return;
    result_.file = best->file;
    result_.provider = best->owner;
    if (result_.provider.archive.empty()) result_.provider.mod = CleanMo2ModFolderName(best->owner.mod);
    result_.exact = best->exact;
    result_.identifiers = std::popcount(unique & best->prefixes);
  }

private:
  bool Expired()
  {
    if (seen_.size() >= 100000 || Clock::now() >= deadline_) result_.limited = true;
    return result_.limited;
  }

  bool Claim(const std::wstring& leaf)
  {
    if (Expired() || leaf.size() > 255 || leaf.size() < 5 || leaf.find_first_of(L"\\/:<>\r\n") != leaf.npos) return false;
    auto key = skydiag::WideLower(leaf);
    return key.ends_with(L".pex") && seen_.insert(std::move(key)).second;
  }

  bool LongStringMatch(std::string_view value)
  {
    if (value.size() != fault_.base_value || value.substr(4096, 8) != fault_.overwritten_text) return false;
    if (stack_.find(value.substr(4080, 24)) != stack_.npos) return true;
    // The loader may leave disjoint chunks of the suffix on the stack.
    // Require two distinct, non-overlapping fragments beyond the boundary,
    // in addition to the length and the overwritten eight bytes.
    std::string_view first;
    std::size_t firstOffset = 0;
    for (std::size_t offset = 4112; offset + 16 <= value.size() && offset < 8192; offset += 16) {
      const auto fragment = value.substr(offset, 16);
      if (fragment == first || fragment.find_first_not_of(fragment.front()) == fragment.npos) continue;
      if (!fragmentBudget_) {
        result_.limited = true;
        return false;
      }
      --fragmentBudget_;
      const auto found = stack_.find(fragment);
      if (found == stack_.npos) continue;
      if (first.empty()) {
        first = fragment;
        firstOffset = found;
      } else if (found + 16 <= firstOffset || firstOffset + 16 <= found) {
        return true;
      }
    }
    return false;
  }

  bool Read(std::istream& input, std::size_t size, bool embedded, bool compressed,
            const std::wstring& leaf, const BsaProvider& owner)
  {
    if (!size || size > kMaxBytes) return false;
    if (size > budget_) {
      result_.limited = true;
      return false;
    }
    budget_ -= size;
    bytes_.resize(size);
    if (!input.read(bytes_.data(), static_cast<std::streamsize>(size))) return false;
    std::string_view data(bytes_);
    if (embedded) {
      const std::size_t skip = 1u + static_cast<unsigned char>(data.front());
      if (skip > data.size()) return false;
      data.remove_prefix(skip);
    }
    if (compressed) {
      if (!Decode(data, decoded_, budget_)) return false;
      data = decoded_;
    }
    if (data.size() < 24 || !data.starts_with("\xfa\x57\xc0\xde")) return false;
    data.remove_prefix(16);
    const auto word = [&]() -> int {
      if (data.size() < 2) return -1;
      const int value = 256 * static_cast<unsigned char>(data[0]) + static_cast<unsigned char>(data[1]);
      data.remove_prefix(2);
      return value;
    };
    Match hit;
    int count = 0;
    for (int i = -3; i < count; ++i) {
      const int length = word();
      if (length < 0 || static_cast<std::size_t>(length) > data.size()) return false;
      const auto value = data.substr(0, length);
      data.remove_prefix(length);
      if (i == -1) {
        count = word();
        if (count <= 0) return false;
      }
      if (i < 0 || length < 8) continue;
      if (LongStringMatch(value)) hit.exact = true;
      for (std::size_t j = 0; j < tokens_.size(); ++j) {
        const auto name = tokens_[j].name;
        if (!value.starts_with(name.substr(0, 8)) || value.size() > 96 ||
            !std::ranges::all_of(value, [](char c) { return Upper(c) || Lower(c); })) continue;
        hit.prefixes |= 1u << j;
        if (value == name) hit.full |= 1u << j;
      }
    }
    ++result_.examined;
    for (std::size_t i = 0; i < tokens_.size(); ++i) {
      if (hit.prefixes & (1u << i)) ++tokens_[i].files;
    }
    if (hit.exact || (hit.full && std::popcount(hit.prefixes) >= 2)) {
      hit.file = leaf;
      hit.owner = owner;
      hits_.push_back(std::move(hit));
    }
    return true;
  }

  std::string_view stack_;
  const FaultInstructionInfo& fault_;
  ScriptEvidence& result_;
  std::vector<Token> tokens_;
  std::unordered_set<std::wstring> seen_;
  std::vector<Match> hits_;
  std::size_t entries_ = 0;
  std::size_t fragmentBudget_ = 16384;
  std::size_t budget_ = 768u << 20;
  Clock::time_point deadline_ = Clock::now() + std::chrono::seconds(20);
  std::string bytes_, decoded_;
};

}  // namespace

void TraceScriptEvidence(const Mo2Index& index, const fs::path& game, const std::vector<BsaQuery>& queries,
                         std::string_view stack, AnalysisResult& r)
{
  if (!IsScriptOverwrite(r) || stack.size() != 4096 || stack.find(r.fault_instruction.overwritten_text) == stack.npos) {
    r.bsa_scan = TraceBsaProviders(index, game, queries);
    return;
  }
  Scanner scanner(stack, r.fault_instruction, r.script_evidence);
  r.bsa_scan = TraceBsaProviders(index, game, queries, &scanner);
  if (r.bsa_scan.limited) r.script_evidence.limited = true;
  scanner.Finish();
}

}  // namespace skydiag::dump_tool
