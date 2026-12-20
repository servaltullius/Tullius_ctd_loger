#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <Windows.h>
#endif

#include "AddressResolver.h"
#include "CrashHistory.h"
#include "SkyrimDiagSaveLoad.h"
#include "SignatureDatabase.h"

#include "SourceGuardTestUtils.h"

using skydiag::tests::source_guard::ReadAllText;
using skydiag::tests::source_guard::ReadSplitAwareText;

using skydiag::dump_tool::AddressResolver;
using skydiag::dump_tool::CrashHistory;
using skydiag::dump_tool::CrashHistoryEntry;
using skydiag::dump_tool::ModuleStats;
using skydiag::dump_tool::BucketStats;
using skydiag::dump_tool::SignatureDatabase;
using skydiag::dump_tool::SignatureMatchInput;

namespace {

std::filesystem::path ProjectRoot()
{
  const char* root = std::getenv("SKYDIAG_PROJECT_ROOT");
  assert(root && "SKYDIAG_PROJECT_ROOT must be set");
  return std::filesystem::path(root);
}

std::string ReadJoinedText(std::initializer_list<std::filesystem::path> paths)
{
  std::ostringstream ss;
  for (const auto& path : paths) {
    ss << ReadAllText(path) << "\n";
  }
  return ss.str();
}

std::string ReadEvidenceBuilderEvidenceText(const std::filesystem::path& root)
{
  return ReadJoinedText({
    root / "dump_tool" / "src" / "EvidenceBuilderEvidence.cpp",
    root / "dump_tool" / "src" / "EvidenceBuilderEvidence.Context.cpp",
    root / "dump_tool" / "src" / "EvidenceBuilderEvidence.Crash.cpp",
    root / "dump_tool" / "src" / "EvidenceBuilderEvidence.Freeze.cpp",
  });
}

std::string ReadCrashLoggerFrameFixture(const char* filename)
{
  return ReadAllText(ProjectRoot() / "tests" / "data" / "crashlogger_frame_cases" / filename);
}

void AssertContains(const std::string& haystack, const char* needle, const char* message)
{
  assert(haystack.find(needle) != std::string::npos && message);
}

void AssertNotContains(const std::string& haystack, const char* needle, const char* message)
{
  assert(haystack.find(needle) == std::string::npos && message);
}

void AssertOrdered(const std::string& haystack, const char* first, const char* second, const char* message)
{
  const auto firstPos = haystack.find(first);
  assert(firstPos != std::string::npos && message);
  assert(haystack.find(second, firstPos) != std::string::npos && message);
}

const ModuleStats* FindModule(const std::vector<ModuleStats>& stats, const std::string& name)
{
  for (const auto& s : stats) {
    if (s.module_name == name) {
      return &s;
    }
  }
  return nullptr;
}

void TestSignatureDatabaseRuntime()
{
  SignatureDatabase db;
  const auto jsonPath = ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json";
  const bool loaded = db.LoadFromJson(jsonPath);
  assert(loaded);
  assert(db.Size() > 0);

  SignatureMatchInput input{};
  input.exc_code = 0xC0000005u;
  input.game_version = "1.5.97.0";
  input.fault_module = L"SkyrimSE.exe";
  input.fault_offset = 0xD6DDDAull;
  input.fault_module_is_system = false;
  input.callstack_modules = { L"SkyrimSE.exe!BSBatchRenderer::Draw+0x2F" };

  const auto matched = db.Match(input, /*useKorean=*/false);
  assert(matched.has_value());
  assert(matched->id == "D6DDDA_1597_AV");
  assert(matched->scope == "mechanism");

  input.game_version = "1.6.640.0";
  assert(!db.Match(input, /*useKorean=*/false).has_value());

  input.game_version = "1.5.97.0";
  input.fault_offset = 0xD6DDD9ull;
  assert(!db.Match(input, /*useKorean=*/false).has_value());
  input.fault_offset = 0xD6DDDBull;
  assert(!db.Match(input, /*useKorean=*/false).has_value());

  input.game_version.clear();
  input.fault_offset = 0xD6DDDAull;
  assert(!db.Match(input, /*useKorean=*/false).has_value());
}

void TestNullAccessViolationSignatureRuntime()
{
  SignatureDatabase db;
  const auto jsonPath = ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json";
  const bool loaded = db.LoadFromJson(jsonPath);
  assert(loaded);

  SignatureMatchInput input{};
  input.exc_code = 0xC0000005u;
  input.fault_module = L"ExampleMod.dll";
  input.fault_offset = 0x1234ull;

  assert(!input.access_violation_address.has_value());
  assert(!db.Match(input, /*useKorean=*/false).has_value());

  input.access_violation_address = 0x20ull;
  const auto nearNull = db.Match(input, /*useKorean=*/false);
  assert(nearNull.has_value());
  assert(nearNull->id == "ACCESS_VIOLATION_NULL");

  input.access_violation_address = 0x140001234ull;
  assert(!db.Match(input, /*useKorean=*/false).has_value());
}

void TestLegacyNullAddressFieldFailsClosedRuntime()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_signature_legacy_null_test.json";
  {
    std::ofstream out(tempPath, std::ios::binary);
    out <<
      "{\n"
      "  \"version\": 1,\n"
      "  \"signatures\": [{\n"
      "    \"id\": \"LEGACY_NULL\",\n"
      "    \"match\": {\"exc_code\": \"0xC0000005\", \"exc_address_near_zero\": true},\n"
      "    \"diagnosis\": {\"cause_ko\": \"test\", \"cause_en\": \"test\", "
      "\"confidence\": \"low\", \"recommendations_ko\": [], \"recommendations_en\": []}\n"
      "  }]\n"
      "}\n";
  }

  SignatureDatabase db;
  const bool loaded = db.LoadFromJson(tempPath);
  assert(loaded);

  SignatureMatchInput input{};
  input.exc_code = 0xC0000005u;
  assert(!db.Match(input, /*useKorean=*/false).has_value());
  input.access_violation_address = 0x10ull;
  const auto matched = db.Match(input, /*useKorean=*/false);
  assert(matched.has_value());
  assert(matched->id == "LEGACY_NULL");

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

void TestSignatureDatabaseRejectsUnknownFutureSchemaRuntime()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_signature_future_schema_test.json";
  {
    std::ofstream out(tempPath, std::ios::binary);
    out <<
      "{\n"
      "  \"version\": 999,\n"
      "  \"signatures\": [{\n"
      "    \"id\": \"FUTURE_NARROW_RULE\",\n"
      "    \"match\": {\"future_constraint\": \"must-not-be-ignored\"},\n"
      "    \"diagnosis\": {\"cause_ko\": \"test\", \"cause_en\": \"test\", "
      "\"confidence\": \"high\", \"recommendations_ko\": [], \"recommendations_en\": []}\n"
      "  }]\n"
      "}\n";
  }

  SignatureDatabase db;
  const bool loaded = db.LoadFromJson(tempPath);
  assert(!loaded);

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

// The bundled DB recognises the 2026-10-13 CTD: the game threw "invalid
// stoull argument" reading a ContentCatalog.txt that 1.7.104 had rewritten.
void TestContentCatalogSignatureRuntime()
{
  SignatureDatabase db;
  assert(db.LoadFromJson(ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json"));

  SignatureMatchInput input{};
  input.exc_code = 0xE06D7363u;
  input.fault_module = L"KERNELBASE.dll";
  input.fault_module_is_system = true;
  input.cpp_exception_info = L"invalid stoull argument";
  input.object_types = { L"TESObjectSTAT", L"PathingCell", L"InstalledContent", L"PlayerCharacter" };
  const auto matched = db.Match(input, /*useKorean=*/true);
  assert(matched.has_value());
  assert(matched->id == "CONTENT_CATALOG_FORMAT_MISMATCH");
  assert(matched->scope == "root_cause");
  assert(!matched->recommendations.empty());
  assert(matched->recommendations[0].rfind(L"[알려진 원인]", 0) == 0);
  assert(matched->recommendations[0].find(L"ContentCatalog.txt") != std::wstring::npos);

  // The same message from other code, without the content list near it, is
  // not this cause; neither is a different message near it.
  input.object_types = { L"TESObjectSTAT", L"InstalledContentList" };
  const auto otherCode = db.Match(input, /*useKorean=*/true);
  assert(!otherCode || otherCode->id != "CONTENT_CATALOG_FORMAT_MISMATCH");
  input.object_types = { L"InstalledContent" };
  input.cpp_exception_info = L"invalid stoi argument";
  const auto otherMessage = db.Match(input, /*useKorean=*/true);
  assert(!otherMessage || otherMessage->id != "CONTENT_CATALOG_FORMAT_MISMATCH");
}

// ADR-0034: an access violation in the game with the Papyrus script loader
// near it, on any game version; behind every exact crash site.
void TestPapyrusScriptLoadSignatureRuntime()
{
  SignatureDatabase db;
  assert(db.LoadFromJson(ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json"));

  SignatureMatchInput input{};
  input.exc_code = 0xC0000005u;
  input.game_version = "1.6.1170.0";
  input.fault_module = L"SkyrimSE.exe";
  input.fault_offset = 0x143E7DDull;
  input.object_types = { L"SkyrimScript::Store", L"BSScript::CompiledScriptLoader", L"ScrapHeap" };
  const auto hit = db.Match(input, /*useKorean=*/true);
  assert(hit && hit->id == "PAPYRUS_SCRIPT_LOAD" && hit->scope == "mechanism");
  assert(hit->confidence_level == skydiag::dump_tool::i18n::ConfidenceLevel::kMedium);
  assert(!hit->headline.empty() && !hit->why_not_certain.empty());
  assert(hit->recommendations.size() == 1u && hit->recommendations[0].rfind(L"[알려진 크래시 메커니즘]", 0) == 0);
  const auto hitEn = db.Match(input, /*useKorean=*/false);
  assert(hitEn && hitEn->recommendations[0].rfind(L"[Known crash mechanism]", 0) == 0 && !hitEn->headline.empty());
  auto se = input;
  se.game_version = "1.5.97.0";
  se.fault_offset = 0x1234ull;
  const auto seHit = db.Match(se, /*useKorean=*/false);
  assert(seHit && seHit->id == "PAPYRUS_SCRIPT_LOAD");

  // Without the loader near the crash, in a plugin, or another exception: not it.
  auto noLoader = input;
  noLoader.object_types = { L"SkyrimScript::Store", L"BSScript::CompiledScriptLoaderX" };
  const auto noLoaderHit = db.Match(noLoader, /*useKorean=*/false);
  assert(!noLoaderHit || noLoaderHit->id != "PAPYRUS_SCRIPT_LOAD");
  auto inPlugin = input;
  inPlugin.fault_module = L"SomeMod.dll";
  const auto inPluginHit = db.Match(inPlugin, /*useKorean=*/false);
  assert(!inPluginHit || inPluginHit->id != "PAPYRUS_SCRIPT_LOAD");
  auto breakpoint = input;
  breakpoint.exc_code = 0x80000003u;
  const auto breakpointHit = db.Match(breakpoint, /*useKorean=*/false);
  assert(!breakpointHit || breakpointHit->id != "PAPYRUS_SCRIPT_LOAD");

  // An exact crash site wins over it.
  auto facegen = input;
  facegen.fault_offset = 0x4301DCull;
  facegen.access_violation_address = 0x24ull;
  const auto facegenHit = db.Match(facegen, /*useKorean=*/false);
  assert(facegenHit && facegenHit->id == "FACEGEN_MORPHDATA_NULLPTR_1_6_1170");
  // So does a plain null pointer: the loader may only have been left nearby.
  auto nullRead = input;
  nullRead.access_violation_address = 0x20ull;
  const auto nullHit = db.Match(nullRead, /*useKorean=*/false);
  assert(nullHit && nullHit->id == "ACCESS_VIOLATION_NULL");
  // The 2026-11-17 crash had no faulting address (a general-protection
  // fault, ~0): not near 0, so it is the loader's.
  auto noAddress = input;
  noAddress.access_violation_address = ~0ull;
  const auto noAddressHit = db.Match(noAddress, /*useKorean=*/false);
  assert(noAddressHit && noAddressHit->id == "PAPYRUS_SCRIPT_LOAD");
}

// Known crash sites from public fixes (2026-10-13 research): each matches only
// its exact game version and instruction, ahead of the generic NULL-AV rule.
void TestKnownCrashSiteSignaturesRuntime()
{
  SignatureDatabase db;
  assert(db.LoadFromJson(ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json"));

  SignatureMatchInput facegen{};
  facegen.exc_code = 0xC0000005u;
  facegen.game_version = "1.6.1170.0";
  facegen.fault_module = L"SkyrimSE.exe";
  facegen.fault_offset = 0x4301DCull;  // Engine Fixes: RELOCATION_ID(26343, 26918) + 0x4C
  facegen.access_violation_address = 0x24ull;
  const auto matched = db.Match(facegen, /*useKorean=*/true);
  assert(matched && matched->id == "FACEGEN_MORPHDATA_NULLPTR_1_6_1170");
  assert(matched->recommendations[0].find(L"bFaceGenMorphDataHeadNullPtrCrash") != std::wstring::npos);

  auto nextInstruction = facegen;
  nextInstruction.fault_offset += 1u;
  const auto generic = db.Match(nextInstruction, /*useKorean=*/false);
  assert(generic && generic->id == "ACCESS_VIOLATION_NULL");
  auto otherVersion = facegen;
  otherVersion.game_version = "1.7.104.0";
  const auto noSite = db.Match(otherVersion, /*useKorean=*/false);
  assert(!noSite || noSite->id.rfind("FACEGEN", 0) != 0);
  // Engine Fixes skips only rbx == 0 ([rbx+0x24] reads 0x24); a read of 0x124
  // (rbx == 0x100) is near zero but not the case it guards.
  auto otherPointer = facegen;
  otherPointer.access_violation_address = 0x124ull;
  const auto notGuarded = db.Match(otherPointer, /*useKorean=*/false);
  assert(notGuarded && notGuarded->id == "ACCESS_VIOLATION_NULL");

  // 1.6.1170 BSParabolicCullingProcess fixed alpha-group pool (4,096) overflow:
  // SkyrimSE.exe+0xE28936 (mov [rax], rsi) with AV address 0x0.
  SignatureMatchInput alphaOverflow{};
  alphaOverflow.exc_code = 0xC0000005u;
  alphaOverflow.game_version = "1.6.1170.0";
  alphaOverflow.fault_module = L"SkyrimSE.exe";
  alphaOverflow.fault_offset = 0xE28936ull;
  alphaOverflow.access_violation_address = 0x0ull;
  const auto alphaHitKo = db.Match(alphaOverflow, /*useKorean=*/true);
  assert(alphaHitKo && alphaHitKo->id == "BS_PARABOLIC_CULLING_ALPHA_GROUP_OVERFLOW_1_6_1170");
  assert(alphaHitKo->cause.find(L"4,096") != std::wstring::npos);
  const auto alphaHitEn = db.Match(alphaOverflow, /*useKorean=*/false);
  assert(alphaHitEn && alphaHitEn->id == "BS_PARABOLIC_CULLING_ALPHA_GROUP_OVERFLOW_1_6_1170");
  auto alphaOtherVer = alphaOverflow;
  alphaOtherVer.game_version = "1.5.97.0";
  const auto alphaNoVer = db.Match(alphaOtherVer, /*useKorean=*/false);
  assert(!alphaNoVer || alphaNoVer->id != "BS_PARABOLIC_CULLING_ALPHA_GROUP_OVERFLOW_1_6_1170");
  auto alphaNonZeroAv = alphaOverflow;
  alphaNonZeroAv.access_violation_address = 0x18ull;
  const auto alphaNoAv = db.Match(alphaNonZeroAv, /*useKorean=*/false);
  assert(!alphaNoAv || alphaNoAv->id != "BS_PARABOLIC_CULLING_ALPHA_GROUP_OVERFLOW_1_6_1170");

  // 1.6.1170 MagicCaster::FinishCast -> EffectSetting::GetProjectile NULL deref:
  // SkyrimSE.exe+0x146110 (mov rax, [rcx+0xC8]) with AV address 0xC8 and caller SkyrimSE.exe+0x5bec0f.
  SignatureMatchInput finishCast{};
  finishCast.exc_code = 0xC0000005u;
  finishCast.game_version = "1.6.1170.0";
  finishCast.fault_module = L"SkyrimSE.exe";
  finishCast.fault_offset = 0x146110ull;
  finishCast.access_violation_address = 0xC8ull;
  finishCast.callstack_modules = { L"SkyrimSE.exe+0x146110", L"SkyrimSE.exe+0x5bec0f (MagicCaster::FinishCast+0xaf, ID 34435)" };
  const auto finishHitKo = db.Match(finishCast, /*useKorean=*/true);
  assert(finishHitKo && finishHitKo->id == "MAGICCASTER_FINISHCAST_NULL_EFFECT_1_6_1170");
  assert(finishHitKo->cause.find(L"0xC8") != std::wstring::npos);
  const auto finishHitEn = db.Match(finishCast, /*useKorean=*/false);
  assert(finishHitEn && finishHitEn->id == "MAGICCASTER_FINISHCAST_NULL_EFFECT_1_6_1170");
  auto finishOtherCaller = finishCast;
  finishOtherCaller.callstack_modules = { L"SkyrimSE.exe+0x146110", L"SkyrimSE.exe+0x123456" };
  const auto finishNoCaller = db.Match(finishOtherCaller, /*useKorean=*/false);
  assert(!finishNoCaller || finishNoCaller->id != "MAGICCASTER_FINISHCAST_NULL_EFFECT_1_6_1170");
  auto finishOtherVer = finishCast;
  finishOtherVer.game_version = "1.5.97.0";
  const auto finishNoVer = db.Match(finishOtherVer, /*useKorean=*/false);
  assert(!finishNoVer || finishNoVer->id != "MAGICCASTER_FINISHCAST_NULL_EFFECT_1_6_1170");
  auto finishOtherAv = finishCast;
  finishOtherAv.access_violation_address = 0x0ull;
  const auto finishNoAv = db.Match(finishOtherAv, /*useKorean=*/false);
  assert(!finishNoAv || finishNoAv->id != "MAGICCASTER_FINISHCAST_NULL_EFFECT_1_6_1170");

  SignatureMatchInput shadow{};
  shadow.exc_code = 0xC0000005u;
  shadow.game_version = "1.6.1170.0";
  shadow.fault_module = L"SkyrimSE.exe";
  shadow.fault_offset = 0x14A2546ull;  // RELOCATION_ID(99708, 106342) + 0x16: call [rax+0x18]
  shadow.access_violation_address = 0x18ull;
  const auto shadowHit = db.Match(shadow, /*useKorean=*/false);
  assert(shadowHit && shadowHit->id == "SHADOWSCENENODE_NULLPTR_1_6_1170");
  shadow.access_violation_address = 0x20ull;
  const auto shadowMiss = db.Match(shadow, /*useKorean=*/false);
  assert(shadowMiss && shadowMiss->id == "ACCESS_VIOLATION_NULL");

  // 1.7.104: the same Engine Fixes IDs plus offsets, checked in the decrypted
  // executable (mov eax,[rbx+0x24] at 0x43756C, call [rax+0x18] at 0x150E416).
  auto facegen17 = facegen;
  facegen17.game_version = "1.7.104.0";
  facegen17.fault_offset = 0x43756Cull;
  const auto facegen17Hit = db.Match(facegen17, /*useKorean=*/false);
  assert(facegen17Hit && facegen17Hit->id == "FACEGEN_MORPHDATA_NULLPTR_1_7_104");
  assert(facegen17Hit->recommendations[0].find(L"installed facegen morphdatahead nullptr crash fix") != std::wstring::npos);
  facegen17.access_violation_address = 0x124ull;
  const auto facegen17Miss = db.Match(facegen17, /*useKorean=*/false);
  assert(facegen17Miss && facegen17Miss->id == "ACCESS_VIOLATION_NULL");

  auto shadow17 = shadow;
  shadow17.game_version = "1.7.104.0";
  shadow17.fault_offset = 0x150E416ull;
  shadow17.access_violation_address = 0x18ull;
  const auto shadow17Hit = db.Match(shadow17, /*useKorean=*/true);
  assert(shadow17Hit && shadow17Hit->id == "SHADOWSCENENODE_NULLPTR_1_7_104");
  assert(shadow17Hit->recommendations[0].find(L"installed shadow scene node nullptr crash fix") != std::wstring::npos);
  auto shadow1170OffsetOn17 = shadow17;
  shadow1170OffsetOn17.fault_offset = 0x14A2546ull;
  const auto wrongOffset = db.Match(shadow1170OffsetOn17, /*useKorean=*/false);
  assert(!wrongOffset || wrongOffset->id.rfind("SHADOWSCENENODE", 0) != 0);

  SignatureMatchInput water{};
  water.exc_code = 0xC0000005u;
  water.game_version = "1.6.1170.0";
  water.fault_module = L"SkyrimSE.exe";
  water.fault_offset = 0x523917ull;  // TESWaterSystem::AddWater+0x697
  water.access_violation_address = 0x7FF612345678ull;
  const auto waterHit = db.Match(water, /*useKorean=*/false);
  assert(waterHit && waterHit->id == "WATER_REFLECTIONS_ADDWATER_1_6_1170");

  // 2026-10-23 research: fix-mod authors' own 1.6.1170 samples, each checked
  // against the code bytes in a 1.6.1170 dump.
  SignatureMatchInput keyboard{};
  keyboard.exc_code = 0xC0000005u;
  keyboard.game_version = "1.6.1170.0";
  keyboard.fault_module = L"SkyrimSE.exe";
  keyboard.fault_offset = 0xCDE0AEull;  // mov [r14+rbx+0x168],r8b
  keyboard.access_violation_address = 0x2A0F1234567ull;
  const auto keyboardHit = db.Match(keyboard, /*useKorean=*/false);
  assert(keyboardHit && keyboardHit->id == "KEYBOARD_INVALID_KEY_INDEX_1_6_1170");
  assert(keyboardHit->fix_module == L"KeyboardInputOffsetCrashFix.dll" && !keyboardHit->fix_module_loaded);
  assert(keyboardHit->recommendations[0].find(L"Nexus mod 187246") != std::wstring::npos);
  // The fix removes the engine bug at this site, so the quick answer leads
  // with it (a root cause, like the AI pathing freeze).
  assert(keyboardHit->scope == "root_cause" && keyboardHit->headline == L"It matches a known keyboard input crash.");
  assert(keyboardHit->recommendations[0].rfind(L"[Known cause] Install \"Keyboard Offset Crash Fix SE-AE\"", 0) == 0);
  keyboard.loaded_modules = { L"SkyrimSE.exe", L"keyboardinputoffsetcrashfix.dll" };
  const auto keyboardFixed = db.Match(keyboard, /*useKorean=*/true);
  assert(keyboardFixed && keyboardFixed->fix_module_loaded);
  assert(keyboardFixed->recommendations[0].find(L"이미 로드되어 있는데도") != std::wstring::npos);
  auto keyboardOther = keyboard;
  keyboardOther.game_version = "1.6.640.0";
  const auto keyboardMiss = db.Match(keyboardOther, /*useKorean=*/false);
  assert(!keyboardMiss || keyboardMiss->id.rfind("KEYBOARD", 0) != 0);

  SignatureMatchInput solver{};
  solver.exc_code = 0x80000003u;  // int3
  solver.game_version = "1.6.1170.0";
  solver.fault_module = L"SkyrimSE.exe";
  solver.fault_offset = 0xBFC079ull;
  const auto solverHit = db.Match(solver, /*useKorean=*/false);
  assert(solverHit && solverHit->id == "HAVOK_SOLVER_BREAKPOINT_1_6_1170" && solverHit->scope == "root_cause");
  assert(solverHit->recommendations[0].find(L"bSolverProtection") != std::wstring::npos);
  solver.exc_code = 0xC0000005u;
  solver.fault_offset = 0xC0C455ull;  // movss [rax+0x18],xmm1
  solver.access_violation_address = 0x7FF6DEADBEEFull;
  const auto overwriteHit = db.Match(solver, /*useKorean=*/false);
  assert(overwriteHit && overwriteHit->id == "HAVOK_SOLVER_OVERWRITE_1_6_1170");

  // call [rax+0x28] / [rax+0x10] / [rax+0x38] in the three cleanup callbacks.
  for (const auto offset : { 0xB4BAD9ull, 0xB4B729ull, 0xB41AA5ull }) {
    auto cleanup = solver;
    cleanup.fault_offset = offset;
    const auto cleanupHit = db.Match(cleanup, /*useKorean=*/false);
    assert(cleanupHit && cleanupHit->id == "HAVOK_CLEANUP_STALE_LISTENER_1_6_1170");
    assert(cleanupHit->recommendations[0].find(L"bCleanupProtection") != std::wstring::npos);
  }
  auto cleanupNear = solver;
  cleanupNear.fault_offset = 0xB4BAD8ull;
  const auto cleanupMiss = db.Match(cleanupNear, /*useKorean=*/false);
  assert(!cleanupMiss || cleanupMiss->id.rfind("HAVOK", 0) != 0);
  auto cleanupLonger = solver;
  cleanupLonger.fault_offset = 0x1B4BAD9ull;  // the pattern is anchored
  const auto longerMiss = db.Match(cleanupLonger, /*useKorean=*/false);
  assert(!longerMiss || longerMiss->id.rfind("HAVOK", 0) != 0);

  // call [rax+0x1D0] and cmp qword [rcx+0x10],0 on a freed water body.
  for (const auto offset : { 0x51E220ull, 0x51E253ull }) {
    auto collision = water;
    collision.fault_offset = offset;
    const auto collisionHit = db.Match(collision, /*useKorean=*/false);
    assert(collisionHit && collisionHit->id == "WATER_COLLISION_FREED_BODY_1_6_1170");
    assert(collisionHit->recommendations[0].find(L"BGSWaterCollision - CrashFix") != std::wstring::npos);
  }
  auto collisionFixed = water;
  collisionFixed.fault_offset = 0x51E253ull;
  collisionFixed.loaded_modules = { L"WaterCollisionCrashFix.dll" };
  const auto collisionFixedHit = db.Match(collisionFixed, /*useKorean=*/false);
  assert(collisionFixedHit && collisionFixedHit->fix_module_loaded);
  assert(collisionFixedHit->recommendations[0].find(L"is already loaded") != std::wstring::npos);

  // The 2026-10-07 crash: trap-contact handling (AE ID 26034 +0x1C1) read a
  // null pointer after a trap an actor touched went away; Calamity 2 before
  // 2.2.6 did this with its trap markers.
  SignatureMatchInput trap{};
  trap.exc_code = 0xC0000005u;
  trap.game_version = "1.6.1170.0";
  trap.fault_module = L"SkyrimSE.exe";
  trap.fault_offset = 0x3FF101ull;  // movups xmm0,[rax+0x30]
  trap.access_violation_address = 0x30ull;
  const auto trapHit = db.Match(trap, /*useKorean=*/false);
  assert(trapHit && trapHit->id == "TRAP_CONTACT_REMOVED_1_6_1170" && trapHit->scope == "mechanism");
  assert(trapHit->confidence_level == skydiag::dump_tool::i18n::ConfidenceLevel::kMedium);
  assert(!trapHit->fix_module_loaded && trapHit->recommendations[0].find(L"create or remove traps") != std::wstring::npos);
  trap.loaded_modules = { L"SkyrimSE.exe", L"CalamityAffixes.dll" };
  const auto trapCalamity = db.Match(trap, /*useKorean=*/true);
  assert(trapCalamity && trapCalamity->fix_module_loaded);
  assert(trapCalamity->recommendations[0].find(L"2.2.6 이상으로 업데이트") != std::wstring::npos);
  auto trapOther = trap;
  trapOther.game_version = "1.5.97.0";
  const auto trapMiss = db.Match(trapOther, /*useKorean=*/false);
  assert(!trapMiss || trapMiss->id.rfind("TRAP", 0) != 0);

  SignatureMatchInput badAlloc{};
  badAlloc.exc_code = 0xE06D7363u;
  badAlloc.cpp_exception_info = L"bad allocation";
  badAlloc.object_types = { L"std::bad_alloc" };
  const auto allocHit = db.Match(badAlloc, /*useKorean=*/false);
  assert(allocHit && allocHit->id == "CPP_BAD_ALLOC");
  badAlloc.object_types.clear();  // the message alone is not enough
  const auto allocMiss = db.Match(badAlloc, /*useKorean=*/false);
  assert(!allocMiss || allocMiss->id != "CPP_BAD_ALLOC");
}

// A known freeze (the 2026-10-22 hangs): engine_spin_nan in the loop at
// SkyrimSE.exe+0xD17465 on 1.6.1170, which stopped after the player installed
// AI Pathing Freeze Fix (Nexus 190049). Offsets differ per runtime, so only
// that version, state and instruction match.
void TestAiPathingFreezeSignatureRuntime()
{
  SignatureDatabase db;
  assert(db.LoadFromJson(ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json"));

  SignatureMatchInput freeze{};
  freeze.game_version = "1.6.1170.0";
  freeze.freeze_state = "engine_spin_nan";
  freeze.freeze_loop_module = L"SkyrimSE.exe";
  freeze.freeze_loop_offset = 0xD17465ull;
  freeze.loaded_modules = { L"SkyrimSE.exe", L"skse64_1_6_1170.dll", L"SkyrimUpscaler.dll" };
  const auto hit = db.Match(freeze, /*useKorean=*/false);
  assert(hit && hit->id == "AI_PATHING_FREEZE_1_6_1170");
  assert(hit->scope == "root_cause");
  assert(hit->confidence_level == skydiag::dump_tool::i18n::ConfidenceLevel::kMedium);
  assert(hit->fix_module == L"TMS_AIPathingFreezeFix.dll" && !hit->fix_module_loaded);
  assert(hit->headline == L"It matches a known AI pathing freeze.");
  assert(hit->why_not_certain.find(L"other causes can produce the same loop") != std::wstring::npos);
  assert(hit->recommendations.size() == 1u);
  assert(hit->recommendations[0].rfind(L"[Known cause] Install \"AI Pathing Freeze Fix\" (Nexus mod 190049)", 0) == 0);
  assert(hit->recommendations[0].find(L"https://www.nexusmods.com/skyrimspecialedition/mods/190049") !=
         std::wstring::npos);
  const auto hitKo = db.Match(freeze, /*useKorean=*/true);
  assert(hitKo && hitKo->headline == L"알려진 AI 길찾기 프리징과 일치합니다.");
  assert(hitKo->recommendations[0].rfind(L"[알려진 원인] 모드 관리자로 \"AI Pathing Freeze Fix\"", 0) == 0);

  // The fix already loaded: it is not recommended again.
  auto loaded = freeze;
  loaded.loaded_modules.push_back(L"tms_aipathingfreezefix.DLL");
  for (const bool ko : { false, true }) {
    const auto fixLoaded = db.Match(loaded, ko);
    assert(fixLoaded && fixLoaded->id == "AI_PATHING_FREEZE_1_6_1170" && fixLoaded->fix_module_loaded);
    assert(fixLoaded->recommendations.size() == 1u);
    const auto& rec = fixLoaded->recommendations[0];
    assert(rec.find(ko ? L"이미 로드되어 있는데도" : L"is already loaded, but this freeze still happened") !=
           std::wstring::npos);
    assert(rec.find(ko ? L"설치한 뒤 다시" : L"Install") == std::wstring::npos);
  }

  auto otherOffset = freeze;
  otherOffset.freeze_loop_offset = 0xD17466ull;
  assert(!db.Match(otherOffset, /*useKorean=*/false).has_value());
  auto otherModule = freeze;
  otherModule.freeze_loop_module = L"SkyrimVR.exe";
  assert(!db.Match(otherModule, /*useKorean=*/false).has_value());
  for (const char* version : { "1.6.640.0", "1.7.104.0", "1.5.97.0", "" }) {
    auto otherVersion = freeze;
    otherVersion.game_version = version;
    assert(!db.Match(otherVersion, /*useKorean=*/false).has_value());
  }
  auto otherState = freeze;
  otherState.freeze_state = "freeze_candidate";
  assert(!db.Match(otherState, /*useKorean=*/false).has_value());

  // A crash at that address is not this freeze, and crash signatures do not
  // match a freeze.
  SignatureMatchInput crash{};
  crash.exc_code = 0xC0000005u;
  crash.game_version = "1.6.1170.0";
  crash.fault_module = L"SkyrimSE.exe";
  crash.fault_offset = 0xD17465ull;
  crash.access_violation_address = 0x10ull;
  const auto crashHit = db.Match(crash, /*useKorean=*/false);
  assert(crashHit && crashHit->id == "ACCESS_VIOLATION_NULL");
  auto freezeWithCrashFields = crash;
  freezeWithCrashFields.freeze_state = "freeze_candidate";
  assert(!db.Match(freezeWithCrashFields, /*useKorean=*/false).has_value());
}

// ADR-0021: the engine-lock deadlocks of 1.5.97 with fix mods, matched on the
// threads waiting in a delay (frames from the one that called the sleep down)
// and the engine lock memory the dump holds.
using LockWords = std::map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>>;

skydiag::dump_tool::SignatureGameLockThread LockThread(std::uint32_t tid, std::initializer_list<std::uint64_t> exeFrames)
{
  skydiag::dump_tool::SignatureGameLockThread thread{};
  thread.tid = tid;
  for (const auto offset : exeFrames) {
    thread.frames.emplace_back(L"SkyrimSE.exe", offset);
  }
  return thread;
}

SignatureMatchInput LockDeadlockInput(std::shared_ptr<LockWords> memory)
{
  SignatureMatchInput input{};
  input.game_version = "1.5.97.0";
  input.freeze_state = "engine_lock_deadlock";
  input.loaded_modules = { L"SkyrimSE.exe", L"skse64_1_5_97.dll" };
  input.read_game_lock = [memory](std::uint64_t rva, std::uint32_t& w0, std::uint32_t& w1) {
    const auto it = memory->find(rva);
    if (it == memory->end()) {
      return false;
    }
    w0 = it->second.first;
    w1 = it->second.second;
    return true;
  };
  return input;
}

void TestCellLoadLockOrderDeadlockSignatureRuntime()
{
  SignatureDatabase db;
  assert(db.LoadFromJson(ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json"));
  // Thread 100 holds the read/write lock for read (it is past +0x39c of
  // FUN_1406d3ff0) and waits for the spin lock; 200 holds the spin lock and
  // waits to write. A job thread sleeping elsewhere comes first.
  auto memory = std::make_shared<LockWords>(LockWords{
    { 0x2F3B8E8ull, { 200u, 1u } },
    { 0x2F3B8F0ull, { 0u, 1u } },
  });
  auto input = LockDeadlockInput(memory);
  input.game_lock_threads = {
    LockThread(300, { 0x132C5Aull, 0x111111ull }),
    LockThread(100, { 0x132C5Aull, 0x6D9750ull, 0x6D4A48ull, 0x6D43ECull, 0x5B3F9Full, 0xC32A81ull }),
    LockThread(200, { 0xC073ABull, 0x6D34BBull, 0x60944Aull, 0x5CDD80ull, 0x6929DBull, 0xD2A4D0ull }),
  };
  const auto hit = db.Match(input, /*useKorean=*/false);
  assert(hit && hit->id == "CELL_LOAD_LOCK_ORDER_DEADLOCK_1_5_97");
  assert(hit->scope == "root_cause" && hit->confidence_level == skydiag::dump_tool::i18n::ConfidenceLevel::kMedium);
  assert((hit->game_lock_tids == std::vector<std::uint32_t>{ 100u, 200u }));
  assert(hit->fix_module == L"skyrim-freeze-fix.dll" && !hit->fix_module_loaded);
  assert(hit->recommendations.size() == 1u);
  assert(hit->recommendations[0].rfind(L"[Known cause] Install \"Skyrim Cell load Freeze fix NG\" (Nexus mod 160704)", 0) == 0);
  const auto ko = db.Match(input, /*useKorean=*/true);
  assert(ko && ko->recommendations[0].rfind(L"[알려진 원인]", 0) == 0);

  auto loaded = input;
  loaded.loaded_modules.push_back(L"Skyrim-Freeze-Fix.DLL");
  const auto fixLoaded = db.Match(loaded, /*useKorean=*/false);
  assert(fixLoaded && fixLoaded->fix_module_loaded &&
         fixLoaded->recommendations[0].find(L"is already loaded") != std::wstring::npos);

  // Near misses.
  for (const char* version : { "1.6.1170.0", "1.6.640.0", "" }) {
    auto other = input;
    other.game_version = version;
    assert(!db.Match(other, /*useKorean=*/false).has_value());
  }
  auto missingAnchor = input;
  missingAnchor.game_lock_threads[1] = LockThread(100, { 0x132C5Aull, 0x6D9750ull, 0x6D4A48ull, 0x5B3F9Full });
  assert(!db.Match(missingAnchor, /*useKorean=*/false).has_value());
  auto wrongSite = input;
  wrongSite.game_lock_threads[2] = LockThread(200, { 0x6D34BBull, 0x60944Aull, 0x5CDD80ull, 0x6929DBull });
  assert(!db.Match(wrongSite, /*useKorean=*/false).has_value());
  auto wrongOwner = std::make_shared<LockWords>(*memory);
  (*wrongOwner)[0x2F3B8E8ull] = { 100u, 1u };
  auto wrongOwnerInput = input;
  wrongOwnerInput.read_game_lock = LockDeadlockInput(wrongOwner).read_game_lock;
  assert(!db.Match(wrongOwnerInput, /*useKorean=*/false).has_value());
  auto notHeld = std::make_shared<LockWords>(*memory);
  (*notHeld)[0x2F3B8E8ull] = { 0u, 0u };
  auto notHeldInput = input;
  notHeldInput.read_game_lock = LockDeadlockInput(notHeld).read_game_lock;
  assert(!db.Match(notHeldInput, /*useKorean=*/false).has_value());
  auto writeHeld = std::make_shared<LockWords>(*memory);
  (*writeHeld)[0x2F3B8F0ull] = { 100u, 0x80000001u };  // held for write, not read
  auto writeHeldInput = input;
  writeHeldInput.read_game_lock = LockDeadlockInput(writeHeld).read_game_lock;
  assert(!db.Match(writeHeldInput, /*useKorean=*/false).has_value());
  auto noMemory = input;
  noMemory.read_game_lock = nullptr;  // a dump without the game's lock memory
  assert(!db.Match(noMemory, /*useKorean=*/false).has_value());
  auto oneThreadOnly = input;  // both anchors on the same thread do not count twice
  oneThreadOnly.game_lock_threads = { LockThread(200, { 0xC073ABull, 0x6D34BBull, 0x60944Aull, 0x5CDD80ull, 0x6929DBull }) };
  assert(!db.Match(oneThreadOnly, /*useKorean=*/false).has_value());
  auto otherState = input;
  otherState.freeze_state = "freeze_ambiguous";
  assert(!db.Match(otherState, /*useKorean=*/false).has_value());
}

void TestCellLoadSelfDeadlockSignatureRuntime()
{
  SignatureDatabase db;
  assert(db.LoadFromJson(ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json"));
  auto memory = std::make_shared<LockWords>(LockWords{ { 0x2F3B8F0ull, { 0u, 1u } } });
  auto input = LockDeadlockInput(memory);
  input.game_lock_threads = { LockThread(42, { 0xC073ABull, 0x6D356Bull, 0x5F0E5Eull, 0x27DAB3ull, 0x297C08ull,
    0x5D4200ull, 0x645303ull, 0x5D6DB6ull, 0x6D4A31ull, 0x6D43ECull, 0x5B3F9Full }) };
  const auto hit = db.Match(input, /*useKorean=*/false);
  assert(hit && hit->id == "CELL_LOAD_READ_WRITE_SELF_DEADLOCK_1_5_97");
  assert((hit->game_lock_tids == std::vector<std::uint32_t>{ 42u }));
  assert(hit->recommendations[0].find(L"0.0.4 or later") != std::wstring::npos);

  auto beforeReadLock = input;  // not yet past the read-lock site
  beforeReadLock.game_lock_threads = { LockThread(42, { 0xC073ABull, 0x6D356Bull, 0x5F0E5Eull, 0x27DAB3ull,
    0x6D4A31ull, 0x5B3F9Full }) };
  assert(!db.Match(beforeReadLock, /*useKorean=*/false).has_value());
  auto unlocked = std::make_shared<LockWords>(LockWords{ { 0x2F3B8F0ull, { 0u, 0u } } });
  auto unlockedInput = input;
  unlockedInput.read_game_lock = LockDeadlockInput(unlocked).read_game_lock;
  assert(!db.Match(unlockedInput, /*useKorean=*/false).has_value());
  auto writer = std::make_shared<LockWords>(LockWords{ { 0x2F3B8F0ull, { 7u, 0x80000001u } } });
  auto writerInput = input;
  writerInput.read_game_lock = LockDeadlockInput(writer).read_game_lock;
  assert(!db.Match(writerInput, /*useKorean=*/false).has_value());
  auto ae = input;
  ae.game_version = "1.6.1170.0";
  assert(!db.Match(ae, /*useKorean=*/false).has_value());
}

void TestWorkerSpinLockDeadlockSignatureRuntime()
{
  SignatureDatabase db;
  assert(db.LoadFromJson(ProjectRoot() / "dump_tool" / "data" / "crash_signatures.json"));
  // 5096 holds LockA and spins on LockB; 18456 holds LockB and spins on LockA.
  auto memory = std::make_shared<LockWords>(LockWords{
    { 0x2EFF8E0ull, { 5096u, 1u } },
    { 0x2F3B8E8ull, { 18456u, 1u } },
  });
  auto input = LockDeadlockInput(memory);
  input.game_lock_threads = {
    LockThread(18456, { 0x132C5Aull, 0x296C3Dull, 0x6025FBull, 0x61C780ull, 0x6EF480ull, 0x6D468Aull }),
    LockThread(5096, { 0x132C5Aull, 0x6D9750ull, 0x297DDBull, 0x22D176ull, 0x2971A4ull, 0x6025FBull }),
  };
  input.game_lock_cycle_tids = { 5096u, 18456u };
  const auto hit = db.Match(input, /*useKorean=*/false);
  assert(hit && hit->id == "WORKER_SPINLOCK_ABBA_DEADLOCK_1_5_97");
  assert(hit->confidence_level == skydiag::dump_tool::i18n::ConfidenceLevel::kHigh);
  assert((hit->game_lock_tids == std::vector<std::uint32_t>{ 5096u, 18456u }));
  assert(hit->fix_module == L"WorkerSpinLockFix.dll");
  assert(hit->recommendations[0].find(L"[phase4_defer]") != std::wstring::npos);
  assert(hit->recommendations[0].find(L"https://www.nexusmods.com/skyrimspecialedition/mods/180884") !=
         std::wstring::npos);

  auto noCycle = input;
  noCycle.game_lock_cycle_tids.clear();
  assert(!db.Match(noCycle, /*useKorean=*/false).has_value());
  auto swapped = std::make_shared<LockWords>(LockWords{
    { 0x2EFF8E0ull, { 18456u, 1u } },
    { 0x2F3B8E8ull, { 5096u, 1u } },
  });
  auto swappedInput = input;
  swappedInput.read_game_lock = LockDeadlockInput(swapped).read_game_lock;
  assert(!db.Match(swappedInput, /*useKorean=*/false).has_value());
  auto freeLockA = std::make_shared<LockWords>(*memory);
  freeLockA->erase(0x2EFF8E0ull);  // not in the dump
  auto freeInput = input;
  freeInput.read_game_lock = LockDeadlockInput(freeLockA).read_game_lock;
  assert(!db.Match(freeInput, /*useKorean=*/false).has_value());
  auto ae = input;
  ae.game_version = "1.6.640.0";
  assert(!db.Match(ae, /*useKorean=*/false).has_value());
  // A crash or another freeze state never takes these.
  auto crash = input;
  crash.freeze_state.clear();
  assert(!db.Match(crash, /*useKorean=*/false).has_value());
}

// Engine-lock constraints that cannot be read safely drop the entry.
void TestGameLockSignatureRejectsMalformedEntries()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_signature_game_lock_test.json";
  {
    const std::string threads = "\"game_lock_threads\": [{\"frames\": [\"SkyrimSE.exe+0x10\"]}]";
    const std::string base = "\"freeze_state\": \"engine_lock_deadlock\", \"game_version\": \"1.5.97.0\", ";
    const std::string diagnosis = "\"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}";
    std::ofstream out(tempPath, std::ios::binary);
    out << "{\n  \"version\": 2,\n  \"signatures\": [\n"
        << "    {\"id\": \"NO_VERSION\", \"match\": {\"freeze_state\": \"engine_lock_deadlock\", " << threads << "}, "
        << diagnosis << "},\n"
        << "    {\"id\": \"NO_STATE\", \"match\": {\"game_version\": \"1.5.97.0\", " << threads << "}, " << diagnosis
        << "},\n"
        << "    {\"id\": \"BAD_FRAME\", \"match\": {" << base
        << "\"game_lock_threads\": [{\"frames\": [\"SkyrimSE.exe0x10\"]}]}, " << diagnosis << "},\n"
        << "    {\"id\": \"EXTRA_KEY\", \"match\": {" << base
        << "\"game_lock_threads\": [{\"frames\": [\"SkyrimSE.exe+0x10\"], \"tid\": 1}]}, " << diagnosis << "},\n"
        << "    {\"id\": \"LOCKS_WITHOUT_THREADS\", \"match\": {" << base
        << "\"game_locks\": [{\"rva\": \"0x20\", \"kind\": \"rw\", \"state\": \"read\"}]}, " << diagnosis << "},\n"
        << "    {\"id\": \"OWNER_OUT_OF_RANGE\", \"match\": {" << base << threads
        << ", \"game_locks\": [{\"rva\": \"0x20\", \"kind\": \"spin\", \"owner_thread\": 1}]}, " << diagnosis << "},\n"
        << "    {\"id\": \"SPIN_READ\", \"match\": {" << base << threads
        << ", \"game_locks\": [{\"rva\": \"0x20\", \"kind\": \"spin\", \"state\": \"read\"}]}, " << diagnosis << "},\n"
        << "    {\"id\": \"RW_NOTHING\", \"match\": {" << base << threads
        << ", \"game_locks\": [{\"rva\": \"0x20\", \"kind\": \"rw\"}]}, " << diagnosis << "},\n"
        << "    {\"id\": \"CYCLE_FALSE\", \"match\": {" << base << threads << ", \"game_lock_cycle\": false}, "
        << diagnosis << "},\n"
        << "    {\"id\": \"GOOD\", \"match\": {" << base << threads
        << ", \"game_locks\": [{\"rva\": \"0x20\", \"kind\": \"spin\", \"owner_thread\": 0}]}, " << diagnosis << "}\n"
        << "  ]\n}\n";
  }
  SignatureDatabase db;
  assert(db.LoadFromJson(tempPath));
  assert(db.Size() == 1u);
  auto memory = std::make_shared<LockWords>(LockWords{ { 0x20ull, { 9u, 1u } } });
  auto input = LockDeadlockInput(memory);
  input.game_lock_threads = { LockThread(9, { 0x10ull }) };
  const auto matched = db.Match(input, /*useKorean=*/false);
  assert(matched && matched->id == "GOOD");

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

// A loop location without a freeze state, half a location, or a fix DLL
// without the advice for when it is loaded drops the entry.
void TestFreezeSignatureRejectsMalformedEntries()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_signature_freeze_constraints_test.json";
  {
    std::ofstream out(tempPath, std::ios::binary);
    out <<
      "{\n"
      "  \"version\": 2,\n"
      "  \"signatures\": [\n"
      "    {\"id\": \"NO_STATE\", \"match\": {\"game_version\": \"1.6.1170.0\", "
      "\"freeze_loop_module\": \"SkyrimSE.exe\", \"freeze_loop_offset\": \"0x10\"},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}},\n"
      "    {\"id\": \"NO_OFFSET\", \"match\": {\"freeze_state\": \"engine_spin_nan\", "
      "\"freeze_loop_module\": \"SkyrimSE.exe\"},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}},\n"
      "    {\"id\": \"BAD_OFFSET\", \"match\": {\"freeze_state\": \"engine_spin_nan\", "
      "\"freeze_loop_module\": \"SkyrimSE.exe\", \"freeze_loop_offset\": 16},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}},\n"
      "    {\"id\": \"FIX_WITHOUT_LOADED_ADVICE\", \"match\": {\"freeze_state\": \"engine_spin_nan\"},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\", "
      "\"fix_module\": \"Fix.dll\", \"recommendations_fix_loaded_en\": [\"x\"]}},\n"
      "    {\"id\": \"GOOD\", \"match\": {\"freeze_state\": \"engine_spin_nan\", "
      "\"freeze_loop_module\": \"SkyrimSE.exe\", \"freeze_loop_offset\": \"0x10\"},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}}\n"
      "  ]\n"
      "}\n";
  }
  SignatureDatabase db;
  assert(db.LoadFromJson(tempPath));
  assert(db.Size() == 1u);
  SignatureMatchInput input{};
  input.freeze_state = "engine_spin_nan";
  input.freeze_loop_module = L"skyrimse.exe";
  input.freeze_loop_offset = 0x10ull;
  const auto matched = db.Match(input, /*useKorean=*/false);
  assert(matched && matched->id == "GOOD" && matched->fix_module.empty());

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

void TestSignatureRejectsMalformedExceptionAndObjectConstraints()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_signature_object_constraints_test.json";
  {
    std::ofstream out(tempPath, std::ios::binary);
    out <<
      "{\n"
      "  \"version\": 2,\n"
      "  \"signatures\": [\n"
      "    {\"id\": \"EMPTY_INFO\", \"match\": {\"cpp_exception_info_contains\": \"\"},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}},\n"
      "    {\"id\": \"EMPTY_TYPES\", \"match\": {\"object_type_any\": []},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}},\n"
      "    {\"id\": \"BAD_TYPE\", \"match\": {\"object_type_any\": [\"Actor\", 3]},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}},\n"
      "    {\"id\": \"NUMBER_AV_ADDRESS\", \"match\": {\"access_violation_address\": 36},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}},\n"
      "    {\"id\": \"BAD_AV_ADDRESS\", \"match\": {\"access_violation_address\": \"0x24q\"},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}},\n"
      "    {\"id\": \"GOOD\", \"match\": {\"object_type_any\": [\"Actor\"]},\n"
      "     \"diagnosis\": {\"cause_ko\": \"t\", \"cause_en\": \"t\", \"confidence\": \"low\"}}\n"
      "  ]\n"
      "}\n";
  }
  SignatureDatabase db;
  assert(db.LoadFromJson(tempPath));
  assert(db.Size() == 1u);
  SignatureMatchInput input{};
  input.object_types = { L"ActorValueOwner" };  // exact type names only
  assert(!db.Match(input, /*useKorean=*/false).has_value());
  input.object_types = { L"actor" };
  const auto matched = db.Match(input, /*useKorean=*/false);
  assert(matched && matched->id == "GOOD");

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

void TestSignatureCallstackContainsRuntime()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_signature_runtime_test.json";
  {
    std::ofstream out(tempPath, std::ios::binary);
    out <<
      "{\n"
      "  \"version\": 1,\n"
      "  \"signatures\": [\n"
      "    {\n"
      "      \"id\": \"CALLSTACK_STRINGS\",\n"
      "      \"match\": {\n"
      "        \"callstack_contains\": [\".STRINGS\"]\n"
      "      },\n"
      "      \"diagnosis\": {\n"
      "        \"cause_ko\": \"테스트\",\n"
      "        \"cause_en\": \"test\",\n"
      "        \"confidence\": \"low\",\n"
      "        \"recommendations_ko\": [],\n"
      "        \"recommendations_en\": []\n"
      "      }\n"
      "    }\n"
      "  ]\n"
      "}\n";
  }

  SignatureDatabase db;
  const bool loaded = db.LoadFromJson(tempPath);
  assert(loaded);
  SignatureMatchInput input{};
  input.callstack_modules = { L"SkyrimSE.exe!SomePath\\.STRINGS::Read" };

  const auto matched = db.Match(input, /*useKorean=*/false);
  assert(matched.has_value());
  assert(matched->id == "CALLSTACK_STRINGS");

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

void TestSignatureDatabaseToleratesMalformedEntries()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_signature_malformed_runtime_test.json";
  {
    std::ofstream out(tempPath, std::ios::binary);
    out <<
      "{\n"
      "  \"version\": 1,\n"
      "  \"signatures\": [\n"
      "    {\n"
      "      \"id\": \"BAD_REGEX\",\n"
      "      \"match\": {\n"
      "        \"exc_code\": \"0xC0000005\",\n"
      "        \"fault_offset_regex\": \"[\"\n"
      "      },\n"
      "      \"diagnosis\": {\n"
      "        \"cause_ko\": \"bad\",\n"
      "        \"cause_en\": \"bad\",\n"
      "        \"confidence\": \"low\",\n"
      "        \"recommendations_ko\": [],\n"
      "        \"recommendations_en\": []\n"
      "      }\n"
      "    },\n"
      "    {\n"
      "      \"id\": \"BAD_HEX\",\n"
      "      \"match\": {\n"
      "        \"exc_code\": \"0xGG\"\n"
      "      },\n"
      "      \"diagnosis\": {\n"
      "        \"cause_ko\": \"bad\",\n"
      "        \"cause_en\": \"bad\",\n"
      "        \"confidence\": \"low\",\n"
      "        \"recommendations_ko\": [],\n"
      "        \"recommendations_en\": []\n"
      "      }\n"
      "    },\n"
      "    {\n"
      "      \"id\": \"OVERFLOW_HEX\",\n"
      "      \"match\": {\"exc_code\": \"0x100000000\"},\n"
      "      \"diagnosis\": {\n"
      "        \"cause_ko\": \"bad\",\n"
      "        \"cause_en\": \"bad\",\n"
      "        \"confidence\": \"high\",\n"
      "        \"recommendations_ko\": [],\n"
      "        \"recommendations_en\": []\n"
      "      }\n"
      "    },\n"
      "    {\n"
      "      \"id\": \"UNKNOWN_CONSTRAINT\",\n"
      "      \"match\": {\"future_constraint\": \"must-not-be-ignored\"},\n"
      "      \"diagnosis\": {\n"
      "        \"cause_ko\": \"bad\",\n"
      "        \"cause_en\": \"bad\",\n"
      "        \"confidence\": \"high\",\n"
      "        \"recommendations_ko\": [],\n"
      "        \"recommendations_en\": []\n"
      "      }\n"
      "    },\n"
      "    {\n"
      "      \"id\": \"EMPTY_MATCH\",\n"
      "      \"match\": {},\n"
      "      \"diagnosis\": {\n"
      "        \"cause_ko\": \"bad\",\n"
      "        \"cause_en\": \"bad\",\n"
      "        \"confidence\": \"high\",\n"
      "        \"recommendations_ko\": [],\n"
      "        \"recommendations_en\": []\n"
      "      }\n"
      "    },\n"
      "    {\n"
      "      \"id\": \"GOOD\",\n"
      "      \"match\": {\n"
      "        \"exc_code\": \"0xC0000005\",\n"
      "        \"fault_module\": \"SkyrimSE.exe\"\n"
      "      },\n"
      "      \"diagnosis\": {\n"
      "        \"cause_ko\": \"jeongsang\",\n"
      "        \"cause_en\": \"good\",\n"
      "        \"confidence\": \"medium\",\n"
      "        \"recommendations_ko\": [],\n"
      "        \"recommendations_en\": []\n"
      "      }\n"
      "    }\n"
      "  ]\n"
      "}\n";
  }

  SignatureDatabase db;
  const bool loaded = db.LoadFromJson(tempPath);
  assert(loaded);
  assert(db.Size() == 1);

  SignatureMatchInput input{};
  input.exc_code = 0xC0000005u;
  input.fault_module = L"SkyrimSE.exe";
  const auto matched = db.Match(input, /*useKorean=*/false);
  assert(matched.has_value());
  assert(matched->id == "GOOD");

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

void TestAddressResolverRuntime()
{
  AddressResolver resolver;
  const auto jsonPath = ProjectRoot() / "dump_tool" / "data" / "address_db" / "skyrimse_functions.json";
  // The crash test's engine fault (2026-10-12) was at SkyrimSE.exe+0xCC90CF,
  // 0xF into BSReadWriteLock::LockForRead (AE ID 68233).
  const bool loaded = resolver.LoadFromJson(jsonPath, "1.6.1170.0");
  assert(loaded);
  assert(resolver.Size() > 500u);

  const auto exact = resolver.Resolve(0xCC90C0ull);
  assert(exact.has_value());
  assert(exact.value() == "BSReadWriteLock::LockForRead");

  // Only a function's exact start names it: an address inside the function
  // is resolved by the caller through .pdata, never by nearness here.
  assert(!resolver.Resolve(0xCC90CFull).has_value());
  assert(!resolver.Resolve(0x1ull).has_value());

  for (const char* version : { "1.5.97.0", "1.6.640.0" }) {
    AddressResolver other;
    assert(other.LoadFromJson(jsonPath, version));
    assert(other.Size() > 500u);
  }
}

void TestAddressResolverToleratesMalformedEntries()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_address_resolver_malformed_runtime_test.json";
  {
    std::ofstream out(tempPath, std::ios::binary);
    out <<
      "{\n"
      "  \"game_versions\": {\n"
      "    \"1.5.97.0\": {\n"
      "      \"functions\": {\n"
      "        \"D6DDDA\": \"BSBatchRenderer::Draw\",\n"
      "        \"NOT_HEX\": \"BrokenEntry\",\n"
      "        \"D6DD10\": 42\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "}\n";
  }

  AddressResolver resolver;
  const bool loaded = resolver.LoadFromJson(tempPath, "1.5.97.0");
  assert(loaded);
  assert(resolver.Size() == 1);

  const auto resolved = resolver.Resolve(0xD6DDDAull);
  assert(resolved.has_value());
  assert(resolved.value() == "BSBatchRenderer::Draw");

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

void TestStackwalkRuntimeCanUseBundledGameMsdia()
{
  const auto symbolsCpp = ProjectRoot() / "dump_tool" / "src" / "AnalyzerInternalsStackwalkSymbols.cpp";
  const auto text = ReadAllText(symbolsCpp);
  AssertContains(
    text,
    "Data\" / L\"SKSE\" / L\"Plugins\" / moduleName",
    "Stackwalk runtime must check the game's SKSE Plugins folder for bundled msdia140.dll.");
  AssertContains(
    text,
    "LoadLibraryW",
    "Stackwalk runtime must load a bundled msdia140.dll when only the game install provides it.");
}

void TestAddressResolverLoadStatusRuntime()
{
  const auto tempPath = std::filesystem::temp_directory_path() / "skydiag_address_resolver_status_runtime_test.json";
  {
    std::ofstream out(tempPath, std::ios::binary);
    out <<
      "{\n"
      "  \"game_versions\": {\n"
      "    \"1.5.97.0\": {\n"
      "      \"functions\": {\n"
      "        \"D6DDDA\": \"BSBatchRenderer::Draw\"\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "}\n";
  }

  AddressResolver resolver;
  AddressResolver::LoadStatus status = AddressResolver::LoadStatus::kOk;

  const bool missingFileLoaded =
    resolver.LoadFromJson(tempPath.parent_path() / "missing.json", "1.5.97.0", &status);
  assert(!missingFileLoaded);
  assert(status == AddressResolver::LoadStatus::kFileOpenFailed);

  const bool unsupportedVersionLoaded = resolver.LoadFromJson(tempPath, "1.6.1170.0", &status);
  assert(!unsupportedVersionLoaded);
  assert(status == AddressResolver::LoadStatus::kMissingGameVersion);

  const bool supportedVersionLoaded = resolver.LoadFromJson(tempPath, "1.5.97.0", &status);
  assert(supportedVersionLoaded);
  assert(status == AddressResolver::LoadStatus::kOk);

  std::error_code ec;
  std::filesystem::remove(tempPath, ec);
}

void TestCrashHistoryRuntime()
{
  CrashHistory history;
  for (int i = 0; i < 105; ++i) {
    CrashHistoryEntry e{};
    e.timestamp_utc = "2026-02-15T00:00:00Z";
    e.dump_file = "case_" + std::to_string(i) + ".dmp";
    e.bucket_key = "bucket-a";
    e.top_suspect = (i % 2 == 0) ? "modA.dll" : "modB.dll";
    e.confidence = "High";
    e.signature_id = (i % 3 == 0) ? "SIG" : "";
    e.all_suspects = { e.top_suspect, "shared.dll" };
    history.AddEntry(std::move(e));
  }
  assert(history.Size() == CrashHistory::kMaxEntries);

  const auto stats = history.GetModuleStats(20);
  const ModuleStats* shared = FindModule(stats, "shared.dll");
  assert(shared);
  assert(shared->total_appearances == 20u);
  assert(shared->total_crashes == 20u);

  const auto historyPath = std::filesystem::temp_directory_path() / "skydiag_crash_history_runtime_test.json";
  const bool saved = history.SaveToFile(historyPath);
  assert(saved);

  CrashHistory loaded;
  const bool historyLoaded = loaded.LoadFromFile(historyPath);
  assert(historyLoaded);
  assert(loaded.Size() == CrashHistory::kMaxEntries);
  const auto statsLoaded = loaded.GetModuleStats(20);
  const ModuleStats* sharedLoaded = FindModule(statsLoaded, "shared.dll");
  assert(sharedLoaded);
  assert(sharedLoaded->total_appearances == 20u);

  CrashHistoryEntry earlier{};
  earlier.dump_identity_key = "old";
  earlier.dump_file = "older.dmp";
  earlier.bucket_key = "same-path";
  earlier.capture_unix = 110;
  earlier.root_incident_id = "root1";
  earlier.matched_module_builds = { { "first.dll", 123, 400 }, { "second.dll", 456, 500 } };
  earlier.captured_plugin_dlls = { "first.dll", "second.dll", "outside.dll" };
  history.AddEntry(earlier);
  auto unlinked = earlier;
  unlinked.captured_plugin_dlls.clear();
  unlinked.matched_module_builds.clear();
  history.AddEntry(unlinked);
  auto later = earlier;
  later.dump_identity_key = "later";
  later.dump_file = "later.dmp";
  later.capture_unix = 140;
  later.root_incident_id = "root3";
  history.AddEntry(later);
  assert(history.SaveToFile(historyPath) && loaded.LoadFromFile(historyPath));
  auto current = earlier;
  current.capture_unix = 120;
  assert(loaded.ComparePreviousModules(current).empty());
  current.dump_identity_key = "new";
  current.dump_file = "current.dmp";
  assert(loaded.ComparePreviousModules(current).empty());
  current.root_incident_id = "root2";
  current.matched_module_builds[0].image_size++;
  const auto comparison = loaded.ComparePreviousModules(current);
  assert(comparison.size() == 2 && comparison.front().changed && !comparison.back().changed);
  auto different = current;
  different.matched_module_builds[1].filename = "new.dll";
  different.captured_plugin_dlls = { "first.dll", "new.dll" };
  const auto presence = loaded.ComparePreviousModules(different);
  assert(presence.size() == 3 && presence[1].filename == "new.dll" && presence[2].filename == "second.dll");
  assert(presence[1].presence == decltype(presence[1].presence)::kAdded);
  assert(presence[2].presence == decltype(presence[2].presence)::kRemoved);
  different.captured_plugin_dlls.clear();
  assert(loaded.ComparePreviousModules(different).size() == 1);
  current.bucket_key = "unrelated";
  assert(loaded.ComparePreviousModules(current).empty());
  current.bucket_key = earlier.bucket_key;
  earlier.dump_identity_key = "tied";
  earlier.dump_file = "same-second.dmp";
  earlier.root_incident_id = "root4";
  loaded.AddEntry(earlier);
  assert(loaded.ComparePreviousModules(current).empty());

  std::error_code ec;
  std::filesystem::remove(historyPath, ec);
}

void TestCrashHistoryBucketCorrelation()
{
  CrashHistory history;

  // Add 3 entries with bucket-a
  for (int i = 0; i < 3; ++i) {
    CrashHistoryEntry e{};
    e.timestamp_utc = "2026-02-23T0" + std::to_string(i) + ":00:00Z";
    e.dump_file = "dump_" + std::to_string(i) + ".dmp";
    e.bucket_key = "bucket-a";
    e.top_suspect = "modA.dll";
    e.all_suspects = { "modA.dll" };
    history.AddEntry(std::move(e));
  }

  // Add 1 entry with bucket-b
  {
    CrashHistoryEntry e{};
    e.timestamp_utc = "2026-02-23T03:00:00Z";
    e.dump_file = "dump_3.dmp";
    e.bucket_key = "bucket-b";
    e.top_suspect = "modB.dll";
    e.all_suspects = { "modB.dll" };
    history.AddEntry(std::move(e));
  }

  // bucket-a should have 3 occurrences
  const auto corrA = history.GetBucketStats("bucket-a");
  assert(corrA.count == 3);
  assert(corrA.first_seen == "2026-02-23T00:00:00Z");
  assert(corrA.last_seen == "2026-02-23T02:00:00Z");

  // bucket-b should have 1 occurrence
  const auto corrB = history.GetBucketStats("bucket-b");
  assert(corrB.count == 1);

  // unknown bucket should have 0 occurrences
  const auto corrC = history.GetBucketStats("bucket-c");
  assert(corrC.count == 0);

  // empty bucket key should have 0 occurrences
  const auto corrEmpty = history.GetBucketStats("");
  assert(corrEmpty.count == 0);
}

void TestCrashHistoryBucketCandidateStats()
{
  CrashHistory history;

  {
    CrashHistoryEntry e{};
    e.timestamp_utc = "2026-02-23T00:00:00Z";
    e.dump_file = "dump_0.dmp";
    e.bucket_key = "bucket-a";
    e.top_suspect = "modA.dll";
    e.candidate_keys = { "repeatmod", "sharedcandidate" };
    history.AddEntry(std::move(e));
  }
  {
    CrashHistoryEntry e{};
    e.timestamp_utc = "2026-02-23T01:00:00Z";
    e.dump_file = "dump_1.dmp";
    e.bucket_key = "bucket-a";
    e.top_suspect = "modB.dll";
    e.candidate_keys = { "repeatmod", "sharedcandidate", "repeatmod" };
    history.AddEntry(std::move(e));
  }
  {
    CrashHistoryEntry e{};
    e.timestamp_utc = "2026-02-23T02:00:00Z";
    e.dump_file = "dump_2.dmp";
    e.bucket_key = "bucket-b";
    e.top_suspect = "modC.dll";
    e.candidate_keys = { "othercandidate" };
    history.AddEntry(std::move(e));
  }

  const auto stats = history.GetBucketCandidateStats("bucket-a");
  assert(!stats.empty());
  assert(stats[0].candidate_key == "repeatmod");
  assert(stats[0].count == 2u);
  assert(stats[1].candidate_key == "sharedcandidate");
  assert(stats[1].count == 2u);

  const auto noStats = history.GetBucketCandidateStats("bucket-c");
  assert(noStats.empty());
}

void TestCrashHistoryCombinesModuleSpellings()
{
  CrashHistory history;
  CrashHistoryEntry newer{};
  newer.timestamp_utc = "2026-02-23T01:00:00Z";
  newer.bucket_key = "case-bucket";
  newer.top_suspect = "EXAMPLEMOD.dll";
  newer.all_suspects = { "ExampleMod.dll", "EXAMPLEMOD.dll" };
  newer.candidate_keys = { "EXAMPLEMOD", "\xC3\x84RGER", "\xC3\xA4rger" };
  history.AddEntry(std::move(newer));

  CrashHistoryEntry older{};
  older.timestamp_utc = "2026-02-23T00:00:00Z";
  older.bucket_key = "case-bucket";
  older.top_suspect = "ExampleMod.dll";
  older.all_suspects = { "ExampleMod.dll" };
  older.candidate_keys = { "examplemod", "\xC3\x84rger" };
  history.AddEntry(std::move(older));

  const auto modules = history.GetModuleStats();
  assert(modules.size() == 1u);
  assert(modules.front().module_name == "EXAMPLEMOD.dll");
  assert(modules.front().as_top_suspect == 2u);
  assert(modules.front().total_appearances == 2u);

  const auto candidates = history.GetBucketCandidateStats("case-bucket");
  assert(candidates.size() == 2u);
  assert(candidates[0].candidate_key == "examplemod" && candidates[0].count == 2u);
  assert(candidates[1].candidate_key == "\xC3\xA4rger" && candidates[1].count == 2u);
}

void TestCrashHistoryCandidateKeyVersionMigration()
{
  const auto historyPath =
    std::filesystem::temp_directory_path() / "skydiag_crash_history_candidate_key_v1.json";
  {
    std::ofstream out(historyPath, std::ios::binary);
    out <<
      "{\n"
      "  \"version\": 1,\n"
      "  \"entries\": [{\n"
      "    \"timestamp_utc\": \"2026-01-01T00:00:00Z\",\n"
      "    \"dump_file\": \"legacy.dmp\",\n"
      "    \"bucket_key\": \"bucket-key-version\",\n"
      "    \"top_suspect\": \"A-B.dll\",\n"
      "    \"candidate_keys\": [\"ab\"]\n"
      "  }]\n"
      "}\n";
  }

  CrashHistory history;
  const bool historyLoaded = history.LoadFromFile(historyPath);
  assert(historyLoaded);
  assert(
    history.GetBucketCandidateStats("bucket-key-version").empty() &&
    "Ambiguous v1 keys must not boost v2 candidates");

  CrashHistoryEntry dashed{};
  dashed.timestamp_utc = "2026-01-02T00:00:00Z";
  dashed.bucket_key = "bucket-key-version";
  dashed.candidate_keys = { "a-b" };
  history.AddEntry(std::move(dashed));

  CrashHistoryEntry compact{};
  compact.timestamp_utc = "2026-01-03T00:00:00Z";
  compact.bucket_key = "bucket-key-version";
  compact.candidate_keys = { "ab" };
  history.AddEntry(std::move(compact));

  const auto stats = history.GetBucketCandidateStats("bucket-key-version");
  assert(stats.size() == 2);
  assert(stats[0].count == 1u);
  assert(stats[1].count == 1u);
  assert(stats[0].candidate_key != stats[1].candidate_key);

  const bool saved = history.SaveToFile(historyPath);
  assert(saved);
  CrashHistory reloaded;
  const bool reloadedFromFile = reloaded.LoadFromFile(historyPath);
  assert(reloadedFromFile);
  const auto reloadedStats = reloaded.GetBucketCandidateStats("bucket-key-version");
  assert(reloadedStats.size() == 2);

  std::error_code ec;
  std::filesystem::remove(historyPath, ec);
}

void TestCrashHistorySameDumpIsIdempotent()
{
  CrashHistory history;

  CrashHistoryEntry first{};
  first.timestamp_utc = "2026-07-20T01:00:00Z";
  first.dump_file = "SkyrimDiag_Crash_20260720_100000_001.dmp";
  first.bucket_key = "bucket-old";
  first.top_suspect = "Old.dll";
  first.candidate_keys = { "old" };
  history.AddEntry(std::move(first));

  CrashHistoryEntry reanalyzed{};
  reanalyzed.timestamp_utc = "2026-07-20T02:00:00Z";
  reanalyzed.dump_file = "skyrimdiag_crash_20260720_100000_001.DMP";
  reanalyzed.bucket_key = "bucket-new";
  reanalyzed.top_suspect = "New.dll";
  reanalyzed.candidate_keys = { "new" };
  history.AddEntry(std::move(reanalyzed));

  assert(history.Size() == 1u);
  assert(history.GetBucketStats("bucket-old").count == 0u);
  const auto replacement = history.GetBucketStats("bucket-new");
  assert(replacement.count == 1u);
  assert(replacement.first_seen == "2026-07-20T01:00:00Z");
  const auto candidates = history.GetBucketCandidateStats("bucket-new");
  assert(candidates.size() == 1u);
  assert(candidates[0].candidate_key == "new");

  assert(history.RemoveEntriesForDumpFile("SKYRIMDIAG_CRASH_20260720_100000_001.DMP") == 1u);
  assert(history.Size() == 0u);

  const auto analyzerHistory = ReadAllText(ProjectRoot() / "dump_tool" / "src" / "Analyzer.History.cpp");
  AssertContains(
    analyzerHistory,
    "history.RemoveEntriesForDumpFile",
    "Current dump must be excluded before history_repeat evidence is calculated.");
}

void TestHistoryCopiesAndRecaptures()
{
  const auto key = [](char content, char modified) {
    return std::string(64, content) + ".0000000000001000." + std::string(16, modified);
  };
  CrashHistoryEntry original{};
  original.timestamp_utc = "2026-07-20T01:00:00Z";
  original.dump_identity_key = key('a', '1');
  original.dump_file = "original.dmp";
  original.root_incident_id = "crash_20260720_100000_000_pid42";
  original.bucket_key = "first";
  original.loading_save_key = "save";
  original.capture_unix = 100;
  auto copy = original;
  copy.dump_file = "renamed.dmp";
  copy.dump_identity_key = key('a', '2');
  copy.timestamp_utc = "2026-07-20T02:00:00Z";
  copy.root_incident_id.clear();
  copy.bucket_key = "refreshed";
  CrashHistory history;
  history.AddEntry(original);
  history.AddEntry(copy);
  assert(history.Size() == 1);
  assert(history.GetBucketStats("refreshed").first_seen == original.timestamp_utc);
  assert(history.RemoveEntriesForDumpFile(original.dump_file, key('a', '3')) == 1);

  auto recaptured = original;
  recaptured.dump_file = "richer.dmp";
  recaptured.dump_identity_key = key('b', '3');
  recaptured.is_recapture = true;
  recaptured.capture_unix = 110;
  recaptured.bucket_key = "richer";
  for (bool originalFirst : {true, false}) {
    CrashHistory pair;
    const auto& a = originalFirst ? original : recaptured;
    const auto& b = originalFirst ? recaptured : original;
    pair.AddEntry(a);
    skydiag::dump_tool::SaveLoadCrashQuery query{};
    query.save_key = "save";
    query.capture_unix = 120;
    query.dump_file = b.dump_file;
    query.dump_identity_key = b.dump_identity_key;
    query.root_incident_id = b.root_incident_id;
    query.is_recapture = b.is_recapture;
    assert(pair.GetSaveLoadCrashStats(query).count == 0);
    auto prior = pair;
    assert(prior.RemoveEntriesForDumpFile(b.dump_file, b.dump_identity_key, b.root_incident_id, b.is_recapture) == 1);
    pair.AddEntry(b);
    pair.AddEntry(copy);
    assert(pair.Size() == 1 && pair.GetBucketStats("richer").count == 1);
    assert(pair.SaveLoadHistoryFingerprint(std::string(64, 'a')) == "0000000000000000");
    assert(pair.SaveLoadHistoryFingerprint(std::string(64, 'b')) == "0000000000000000");
    assert(pair.RemoveEntriesForDumpFile(copy.dump_file, key('a', '5')) == 1);
  }

  auto other = original;
  other.dump_identity_key = key('c', '2');
  history.AddEntry(original);
  history.AddEntry(other);  // two originals with different bytes are not a verified recapture pair
  assert(history.Size() == 2);
  recaptured.root_incident_id = "crash_20260720_100000_000_pid43";
  history.AddEntry(recaptured);
  assert(history.Size() == 3);
}

void TestCrashHistorySameStemIdentityIsolation()
{
  CrashHistory history;

  CrashHistoryEntry first{};
  first.timestamp_utc = "2026-07-20T01:00:00Z";
  first.dump_file = "SameStem.dmp";
  first.dump_identity_key = "sha-a.0000000000001000.0000000000002000";
  first.bucket_key = "bucket-a";
  history.AddEntry(first);

  CrashHistoryEntry second{};
  second.timestamp_utc = "2026-07-20T02:00:00Z";
  second.dump_file = "samestem.DMP";
  second.dump_identity_key = "sha-b.0000000000001000.0000000000003000";
  second.bucket_key = "bucket-b";
  history.AddEntry(second);

  assert(history.Size() == 2u);
  assert(history.GetBucketStats("bucket-a").count == 1u);
  assert(history.GetBucketStats("bucket-b").count == 1u);

  CrashHistoryEntry reanalyzed = second;
  reanalyzed.timestamp_utc = "2026-07-20T03:00:00Z";
  reanalyzed.bucket_key = "bucket-b-new";
  history.AddEntry(std::move(reanalyzed));
  assert(history.Size() == 2u);
  assert(history.GetBucketStats("bucket-b").count == 0u);
  assert(history.GetBucketStats("bucket-b-new").count == 1u);

  assert(history.RemoveEntriesForDumpFile("SameStem.dmp", second.dump_identity_key) == 1u);
  assert(history.Size() == 1u);
  assert(history.GetBucketStats("bucket-a").count == 1u);
  assert(history.RemoveEntriesForDumpFile("SameStem.dmp", first.dump_identity_key) == 1u);
  assert(history.Size() == 0u);
}

// Load says why it did not load, so the caller never saves over a history it
// could not read; a field of another type in one entry no longer loses all.
// ADR-0025: crashes while loading one save, counted from its first one.
void TestCrashHistorySaveLoadStats()
{
  using skydiag::SaveNameKey;
  static_assert(skydiag::SaveNameForEvent("C:\\Saves\\Save76_X.ess") == "Save76_X");
  static_assert(skydiag::SaveNameForEvent("Saves/Save76_X") == "Save76_X");
  static_assert(skydiag::SaveNameForEvent("Save76_X.ESS") == "Save76_X");
  static_assert(skydiag::SaveNameForEvent("Quicksave0") == "Quicksave0");
  static_assert(SaveNameKey("Save76_X") == SaveNameKey("save76_x.ess"));
  static_assert(SaveNameKey("Save76_X") != SaveNameKey("Save75_X"));
  static_assert(SaveNameKey("") == 0u && SaveNameKey("C:\\Saves\\.ess") != 0u);
  // The plugin's payload: the key of the whole name, 23 bytes of text, cut
  // before a UTF-8 character it would split.
  {
    constexpr std::string_view kLong = "Save76_FC70D793_0_646F726F_Tamriel_000843_20261101071101_14_1";
    const auto payload = skydiag::MakeSaveLoadStartPayload(std::string("C:\\Saves\\") + std::string(kLong) + ".ess");
    assert(payload.a == SaveNameKey(kLong));
    char text[24]{};
    std::memcpy(text, &payload.b, 8);
    std::memcpy(text + 8, &payload.c, 8);
    std::memcpy(text + 16, &payload.d, 8);
    assert(std::string(text) == "Save76_FC70D793_0_646F7");
    assert(skydiag::MakeSaveLoadStartPayload("").a == 0u && skydiag::MakeSaveLoadStartPayload("").b == 0u);
    static_assert(skydiag::SaveNameTextLength("ab") == 2u);
    static_assert(skydiag::SaveNameTextLength("abcdefghijklmnopqrstuvwxyz") == 23u);
    // 21 ASCII bytes and a 3-byte letter: the letter would end past 23.
    static_assert(skydiag::SaveNameTextLength("abcdefghijklmnopqrstu\xED\x95\x9C") == 21u);
    static_assert(skydiag::SaveNameTextLength("abcdefghijklmnopqrst\xED\x95\x9C") == 23u);
  }

  // The analyzer counts before it removes the dump's own entry, and keeps a
  // save only for a capture that is a failed load.
  {
    const auto analyzerHistory = ReadAllText(ProjectRoot() / "dump_tool" / "src" / "Analyzer.History.cpp");
    AssertOrdered(analyzerHistory, "history.GetSaveLoadCrashStats(", "history.RemoveEntriesForDumpFile(dumpFile",
      "Save-load stats must be counted before the dump's own entry is removed.");
    AssertContains(analyzerHistory, "if (internal::CountsAsFailedLoad(out)) {",
      "Only a failed load may keep its save in the crash history.");
    AssertContains(analyzerHistory, "query.capture_unix = out.dump_capture_unix;",
      "Earlier failed loads are found by the dumps' capture times.");
    AssertContains(analyzerHistory, "query.content_sha256 = out.dump_identity.sha256;",
      "A copy of the dump being analyzed is that dump.");
    AssertContains(analyzerHistory, "entry.loading_fault_place = internal::SaveLoadFailurePlace(out);",
      "A failed load with a known location must preserve it in history.");
    AssertContains(analyzerHistory, "entry.capture_unix = out.dump_capture_unix;",
      "Every entry keeps when its dump was written.");
  }
  // Failed loads in a history: capture time (seconds), content, save, place.
  constexpr std::uint64_t k1618 = 1793517488u;  // 2026-11-01T07:18:08Z, the first Save76 crash
  constexpr std::uint64_t k1634 = k1618 + 971u;  // 07:34:19Z, the second
  CrashHistory history;
  const auto add = [](CrashHistory& h, const char* dump, std::uint64_t captured, const char* sha, const char* saveKey,
                      const char* place, const char* bucket = "CTD3-x", const char* attempt = "") {
    CrashHistoryEntry e{};
    e.timestamp_utc = "2026-11-02T00:00:00Z";  // when it was analyzed: no part of the order
    e.dump_file = dump;
    e.dump_identity_key = std::string(sha) + ".meta-" + dump;
    e.capture_unix = captured;
    e.bucket_key = bucket;
    e.loading_save_key = saveKey;
    e.loading_save_name = *saveKey ? "Save76_FC70D793_0_646F7" : "";
    e.loading_fault_place = place;
    e.loading_attempt_key = attempt;
    h.AddEntry(std::move(e));
  };
  const auto query = [](std::uint64_t captured, const char* sha, const char* place, const char* dump = "") {
    skydiag::dump_tool::SaveLoadCrashQuery q{};
    q.save_key = "save76key";
    q.place = place;
    q.capture_unix = captured;
    q.content_sha256 = sha;
    q.dump_file = dump;
    return q;
  };
  constexpr const char* kNull = "0xc0000005|skyrimse.exe+0x172a1e";
  constexpr const char* kJump = "0xc0000005|bad_jump|execute|not_executable";

  // Older writers kept only the call-stack bucket. It cannot be compared
  // with a fault location, but the failed load is still one earlier incident.
  {
    CrashHistory mixed;
    add(mixed, "old.dmp", 0u, "aaaa", "save76key", "", "CTD3-old");
    auto stats = mixed.GetSaveLoadCrashStats(query(k1634, "bbbb", kNull));
    assert(stats.count == 1u && stats.places == std::vector<std::string>{kNull} && !stats.all_places_known);
    // A newer analysis of a byte-identical copy supplies the missing place.
    add(mixed, "copy.dmp", k1618, "aaaa", "save76key", kNull, "CTD3-old");
    stats = mixed.GetSaveLoadCrashStats(query(k1634, "bbbb", kJump));
    assert(stats.count == 1u && stats.places.size() == 2u && stats.all_places_known);
  }

  // The first analysis was days after capture. In either storage order the
  // copy's header sets the 24-hour window and the boundary for earlier loads.
  for (const bool legacyFirst : {true, false}) {
    CrashHistory mixed;
    const auto legacy = [&] { add(mixed, "old.dmp", 0u, "aaaa", "save76key", ""); };
    if (legacyFirst) {
      legacy();
    }
    add(mixed, "copy.dmp", k1618 - 3u * 86400u, "aaaa", "save76key", kNull);
    if (!legacyFirst) {
      legacy();
    }
    add(mixed, "between.dmp", k1618 - 2u * 86400u, "other", "save75key", kJump);
    const auto stats = mixed.GetSaveLoadCrashStats(query(k1634, "bbbb", kJump));
    assert(stats.count == 1u && stats.places.size() == 2u && stats.other_save_count == 1u);
    assert(mixed.GetSaveLoadCrashStats(query(k1618 - 4u * 86400u, "before", kJump)).count == 0u);
  }

  // A legacy copy of an out-of-window failure of another save cannot veto
  // damaged-save guidance once its actual capture time is known.
  {
    CrashHistory mixed;
    add(mixed, "a.dmp", k1618, "aaaa", "save76key", kNull);
    add(mixed, "old.dmp", 0u, "other", "save75key", "");
    add(mixed, "copy.dmp", k1618 - 3u * 86400u, "other", "save75key", kJump);
    assert(mixed.GetSaveLoadCrashStats(query(k1634, "bbbb", kJump)).other_save_count == 0u);
  }

  // The 2026-11-01 case: the second crash sees the first, in another place.
  add(history, "SkyrimDiag_Crash_20261101_161808_940.dmp", k1618, "aaaa", "save76key", kNull, "CTD3-7dbaf39d10226dde");
  auto stats = history.GetSaveLoadCrashStats(query(k1634, "bbbb", kJump));
  assert(stats.count == 1u && stats.places.size() == 2u && stats.other_save_count == 0u);
  // The first sees nothing earlier, whatever was analyzed before it.
  add(history, "SkyrimDiag_Crash_20261101_163419_163.dmp", k1634, "bbbb", "save76key", kJump, "CTD3-2d9fca2cfea093da");
  stats = history.GetSaveLoadCrashStats(query(k1618, "aaaa", kNull, "SkyrimDiag_Crash_20261101_161808_940.dmp"));
  assert(stats.count == 0u && stats.places.empty());
  {
    // Analyzed in reverse order: the same answers.
    CrashHistory reverse;
    add(reverse, "SkyrimDiag_Crash_20261101_163419_163.dmp", k1634, "bbbb", "save76key", kJump);
    add(reverse, "SkyrimDiag_Crash_20261101_161808_940.dmp", k1618, "aaaa", "save76key", kNull);
    assert(reverse.GetSaveLoadCrashStats(query(k1618, "aaaa", kNull)).count == 0u);
    const auto second = reverse.GetSaveLoadCrashStats(query(k1634, "bbbb", kJump));
    assert(second.count == 1u && second.places.size() == 2u);
  }
  {
    // One fault from another call path (another bucket) is the same place.
    CrashHistory callers;
    add(callers, "a.dmp", k1618, "aaaa", "save76key", "0xc0000005|same.dll+0x123", "CTD3-caller1");
    const auto same = callers.GetSaveLoadCrashStats(query(k1634, "bbbb", "0xc0000005|same.dll+0x123"));
    assert(same.count == 1u && same.places.size() == 1u);
  }
  {
    // A copy of a dump (same bytes, another name and time) is one incident,
    // and a copy of the dump being analyzed is that dump.
    CrashHistory copies = history;
    add(copies, "copy_of_1618.dmp", k1618, "aaaa", "save76key", kNull);
    add(copies, "copy_of_1634.dmp", k1634, "bbbb", "save76key", kJump);
    const auto deduped = copies.GetSaveLoadCrashStats(query(k1634, "bbbb", kJump));
    assert(deduped.count == 1u && deduped.places.size() == 2u);
  }
  {
    // Other saves: before this capture, after the first failure of this save
    // or in the day before it; a later one or one days before does not count.
    CrashHistory others;
    add(others, "old.dmp", k1618 - 3u * 86400u, "o1", "save75key", kJump);
    add(others, "tried.dmp", k1618 - 1800u, "o2", "save75key", kJump);
    add(others, "a.dmp", k1618, "aaaa", "save76key", kNull);
    add(others, "between.dmp", k1618 + 60u, "o3", "save77key", kJump);
    add(others, "after.dmp", k1634 + 60u, "o4", "save77key", kJump);
    const auto other = others.GetSaveLoadCrashStats(query(k1634, "bbbb", kJump));
    assert(other.count == 1u && other.other_save_count == 2u);
  }
  {
    // Entries with no capture time fall back to history order around this
    // dump's own entry.
    // A copy of the dump being analyzed, ahead of it in the history, is that
    // dump, not an earlier failure.
    CrashHistory legacy;
    add(legacy, "a.dmp", 0u, "aaaa", "save76key", kNull);
    add(legacy, "copy_of_b.dmp", 0u, "bbbb", "save76key", "0xc0000005|copy.dll+0x1");
    add(legacy, "b.dmp", 0u, "bbbb", "save76key", kJump);
    add(legacy, "c.dmp", 0u, "cccc", "save76key", "0xc0000005|x.dll+0x1");
    auto atBQuery = query(0u, "bbbb", kJump, "b.dmp");
    atBQuery.dump_identity_key = "bbbb.meta-b.dmp";  // as the analyzer passes it
    const auto atB = legacy.GetSaveLoadCrashStats(atBQuery);
    assert(atB.count == 1u && atB.places.size() == 2u);
  }
  {
    // One load attempt (session and SaveLoadStart) is one failed load: a
    // freeze captured during the load and the crash that ended it.
    constexpr const char* kFreeze = "freeze|HANG1-load";
    const auto addAttempt = [&](CrashHistory& h, const char* dump, std::uint64_t captured, const char* sha,
                                const char* saveKey, const char* place, const char* attempt) {
      add(h, dump, captured, sha, saveKey, place, "CTD3-x", attempt);
    };
    const auto attemptQuery = [&](std::uint64_t captured, const char* sha, const char* place, const char* attempt) {
      auto q = query(captured, sha, place);
      q.attempt_key = attempt;
      return q;
    };
    CrashHistory attempts;
    addAttempt(attempts, "hang.dmp", k1618, "f1", "save76key", kFreeze, "1a2c-1-5");
    // The crash that ended the same load: no earlier failure.
    auto stats = attempts.GetSaveLoadCrashStats(attemptQuery(k1618 + 12u, "c1", kNull, "1a2c-1-5"));
    assert(stats.count == 0u && stats.places.empty());
    addAttempt(attempts, "crash.dmp", k1618 + 12u, "c1", "save76key", kNull, "1a2c-1-5");
    // Loaded again (a new session): one earlier load, whose place is its
    // crash's, not where it froze first.
    stats = attempts.GetSaveLoadCrashStats(attemptQuery(k1634, "c2", kNull, "2b3d-9-5"));
    assert(stats.count == 1u && stats.places == std::vector<std::string>{kNull} && stats.all_places_known);
    stats = attempts.GetSaveLoadCrashStats(attemptQuery(k1634, "c2", kJump, "2b3d-9-5"));
    assert(stats.count == 1u && stats.places.size() == 2u);
    // A row of the same load with no dump identity, and an older analysis of
    // the same freeze dump that predates load attempts, are this load too.
    CrashHistory sameLoad;
    addAttempt(sameLoad, "no-identity.dmp", k1618, "", "save76key", kFreeze, "1a2c-1-5");
    assert(sameLoad.GetSaveLoadCrashStats(attemptQuery(k1618 + 12u, "c1", kNull, "1a2c-1-5")).count == 0u);
    CrashHistory olderCopy;
    add(olderCopy, "hang-old.dmp", k1618, "f1", "save76key", kFreeze);
    addAttempt(olderCopy, "hang.dmp", k1618, "f1", "save76key", kFreeze, "1a2c-1-5");
    assert(olderCopy.GetSaveLoadCrashStats(attemptQuery(k1618 + 12u, "c1", kNull, "1a2c-1-5")).count == 0u);
    // A load that only froze keeps the freeze's place.
    CrashHistory frozeOnly;
    addAttempt(frozeOnly, "hang.dmp", k1618, "f1", "save76key", kFreeze, "1a2c-1-5");
    stats = frozeOnly.GetSaveLoadCrashStats(attemptQuery(k1634, "c2", kJump, "2b3d-9-5"));
    assert(stats.count == 1u && stats.places == (std::vector<std::string>{ kFreeze, kJump }));
    // Another save's freeze and crash of one load count once.
    CrashHistory otherLoad;
    addAttempt(otherLoad, "a.dmp", k1618, "aaaa", "save76key", kNull, "1-1-1");
    addAttempt(otherLoad, "o-hang.dmp", k1618 + 60u, "o1", "save75key", kFreeze, "2-2-2");
    addAttempt(otherLoad, "o-crash.dmp", k1618 + 70u, "o2", "save75key", kJump, "2-2-2");
    assert(otherLoad.GetSaveLoadCrashStats(attemptQuery(k1634, "bbbb", kJump, "3-3-3")).other_save_count == 1u);

    const auto attemptPath = std::filesystem::temp_directory_path() / "skydiag_crash_history_attempt_test.json";
    const bool attemptSaved = attempts.SaveToFile(attemptPath);
    assert(attemptSaved);
    AssertContains(ReadAllText(attemptPath), "\"loading_attempt_key\": \"1a2c-1-5\"", "a failed load keeps its attempt");
    CrashHistory attemptsLoaded;
    const bool attemptsReloaded = attemptsLoaded.LoadFromFile(attemptPath);
    assert(attemptsReloaded);
    assert(attemptsLoaded.GetSaveLoadCrashStats(attemptQuery(k1618 + 12u, "c1", kNull, "1a2c-1-5")).count == 0u);
    std::error_code attemptEc;
    std::filesystem::remove(attemptPath, attemptEc);
  }
  assert(history.GetSaveLoadCrashStats(skydiag::dump_tool::SaveLoadCrashQuery{}).count == 0u);

  const auto historyPath = std::filesystem::temp_directory_path() / "skydiag_crash_history_save_load_test.json";
  const bool saved = history.SaveToFile(historyPath);
  assert(saved);
  const auto text = ReadAllText(historyPath);
  AssertContains(text, "\"loading_save_key\": \"save76key\"", "a load crash keeps its save");
  AssertContains(text, "\"loading_save_name\": \"Save76_FC70D793_0_646F7\"", "and the save's name");
  AssertContains(text, "\"loading_fault_place\": \"0xc0000005|bad_jump|execute|not_executable\"", "and where it failed");
  AssertContains(text, "\"capture_unix\": 1793517488", "and when the dump was written");
  CrashHistory loaded;
  const bool historyLoaded = loaded.LoadFromFile(historyPath);
  assert(historyLoaded);
  const auto reloaded = loaded.GetSaveLoadCrashStats(query(k1634, "bbbb", kJump));
  assert(reloaded.count == 1u && reloaded.places.size() == 2u);
  std::error_code ec;
  std::filesystem::remove(historyPath, ec);
}

// ADR-0025: the fingerprint of the save-load history a judgement read. The
// viewer computes the same value from the same file (SaveLoadHistoryFingerprint.cs,
// tests/winui_state_fixture_harness).
void TestSaveLoadHistoryFingerprint()
{
  using skydiag::dump_tool::CrashHistory;
  using skydiag::dump_tool::CrashHistoryEntry;
  CrashHistory history;
  const bool loaded = history.LoadFromFile(ProjectRoot() / "tests" / "data" / "save_load_history" / "crash_history.json");
  assert(loaded);
  // Leaves out the rows of this dump (dddd), rows without a save, and reads a
  // stored placeholder place as none; a non-ASCII place is hashed as UTF-8.
  assert(history.SaveLoadHistoryFingerprint("dddd") == "9509785e8fa8add1");
  assert(history.SaveLoadHistoryFingerprint("") != "9509785e8fa8add1");
  assert(CrashHistory{}.SaveLoadHistoryFingerprint("dddd") == "0000000000000000");
  // An earlier failed load analyzed afterwards changes it.
  CrashHistory later = history;
  CrashHistoryEntry e{};
  e.dump_file = "SkyrimDiag_Crash_20261101_155000_000.dmp";
  e.dump_identity_key = "ffff.size-6";
  e.capture_unix = 1793515800u;
  e.loading_save_key = "0646f9dee25d300b";
  e.loading_fault_place = "0xc0000005|other.dll+0x20";
  e.loading_attempt_key = "77-1-5";
  later.AddEntry(e);
  assert(later.SaveLoadHistoryFingerprint("dddd") != history.SaveLoadHistoryFingerprint("dddd"));
  // A crash without a save does not.
  CrashHistory unrelated = history;
  e.dump_identity_key = "9999.size-7";
  e.dump_file = "no-save-2.dmp";
  e.loading_save_key.clear();
  unrelated.AddEntry(e);
  assert(unrelated.SaveLoadHistoryFingerprint("dddd") == history.SaveLoadHistoryFingerprint("dddd"));
}

void TestCrashHistoryLoadSaysWhy()
{
  using skydiag::dump_tool::CrashHistoryLoad;
  const auto root = std::filesystem::temp_directory_path() / "skydiag_history_load_results";
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  std::filesystem::create_directories(root);
  const auto path = root / "crash_history.json";
  const auto write = [&](const char* text) { std::ofstream(path, std::ios::binary) << text; };

  CrashHistory history;
  assert(history.Load(path) == CrashHistoryLoad::kMissing);
  write("not json");
  assert(history.Load(path) == CrashHistoryLoad::kDamaged);
  write("{\"version\": 3}");
  assert(history.Load(path) == CrashHistoryLoad::kDamaged);
  write("{\"version\": 9, \"entries\": []}");
  assert(history.Load(path) == CrashHistoryLoad::kUnsupportedVersion);
  write(
    "{\"version\": 3, \"entries\": [{\"dump_file\": \"a.dmp\", \"bucket_key\": null, \"confidence\": 2},"
    " {\"dump_file\": \"b.dmp\", \"bucket_key\": \"b\"}]}");
  assert(history.Load(path) == CrashHistoryLoad::kLoaded);
  assert(history.Size() == 2u);
  assert(history.GetBucketStats("b").count == 1u);
#ifdef _WIN32
  const HANDLE locked = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  assert(locked != INVALID_HANDLE_VALUE);
  assert(history.Load(path) == CrashHistoryLoad::kUnreadable);
  CloseHandle(locked);
#endif
  std::filesystem::remove_all(root, ec);
}

#ifdef _WIN32
void TestCrashHistoryFailedReplacementPreservesExistingFile()
{
  const auto root = std::filesystem::temp_directory_path() /
    ("skydiag_history_atomic_" + std::to_string(GetCurrentProcessId()));
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  std::filesystem::create_directories(root, ec);
  assert(!ec);

  const auto path = root / "crash_history.json";
  {
    std::ofstream out(path, std::ios::binary);
    out << "authoritative-old-history";
  }

  const HANDLE locked = CreateFileW(
    path.c_str(),
    GENERIC_READ,
    FILE_SHARE_READ | FILE_SHARE_WRITE,
    nullptr,
    OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  assert(locked != INVALID_HANDLE_VALUE);

  CrashHistory replacement;
  CrashHistoryEntry entry{};
  entry.timestamp_utc = "2026-07-20T04:00:00Z";
  entry.dump_file = "new.dmp";
  entry.dump_identity_key = "new-identity";
  replacement.AddEntry(std::move(entry));
  assert(!replacement.SaveToFile(path));
  CloseHandle(locked);

  assert(ReadAllText(path) == "authoritative-old-history");
  for (const auto& child : std::filesystem::directory_iterator(root)) {
    assert(child.path() == path && "Failed atomic replacement left a temporary file behind");
  }
  std::filesystem::remove_all(root, ec);
}
#endif

void TestCaptureQualitySourceContracts()
{
  const auto root = ProjectRoot();
  const auto analyzerHeader = ReadAllText(root / "dump_tool" / "src" / "Analyzer.h");
  const auto analyzerCpp = ReadJoinedText({
    root / "dump_tool" / "src" / "Analyzer.cpp",
    root / "dump_tool" / "src" / "Analyzer.History.cpp",
  });
  const auto evidenceCpp = ReadEvidenceBuilderEvidenceText(root);
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");

  AssertContains(analyzerHeader, "symbol_runtime_degraded", "AnalysisResult must track degraded symbol/runtime state.");
  AssertContains(analyzerHeader, "incident_capture_kind", "AnalysisResult must expose effective capture kind.");
  AssertContains(analyzerHeader, "incident_capture_profile_base_mode", "AnalysisResult must expose capture profile base mode.");
  AssertContains(analyzerHeader, "incident_capture_profile_process_thread_data", "AnalysisResult must expose process/thread-data capture quality.");
  AssertContains(analyzerHeader, "incident_capture_profile_full_memory_info", "AnalysisResult must expose full-memory-info capture quality.");
  AssertContains(analyzerHeader, "incident_capture_profile_module_headers", "AnalysisResult must expose module-header capture quality.");
  AssertContains(analyzerHeader, "incident_capture_profile_indirect_memory", "AnalysisResult must expose indirect-memory capture quality.");
  AssertContains(analyzerHeader, "incident_capture_profile_ignore_inaccessible_memory", "AnalysisResult must expose inaccessible-memory tolerance.");
  AssertContains(analyzerCpp, "capture_profile", "Analyzer must consume incident capture profile metadata.");
  AssertContains(analyzerCpp, "include_process_thread_data", "Analyzer must consume process/thread-data capture metadata.");
  AssertContains(analyzerCpp, "include_full_memory_info", "Analyzer must consume full-memory-info capture metadata.");
  AssertContains(analyzerCpp, "include_module_headers", "Analyzer must consume module-header capture metadata.");
  AssertContains(analyzerCpp, "include_indirect_memory", "Analyzer must consume indirect-memory capture metadata.");
  AssertContains(analyzerCpp, "ignore_inaccessible_memory", "Analyzer must consume inaccessible-memory tolerance metadata.");
  AssertContains(evidenceCpp, "Capture profile metadata", "Evidence must explain which capture profile produced the dump.");
  AssertContains(evidenceCpp, "process_thread_data=", "Capture evidence must expose richer capture capabilities.");
  AssertContains(evidenceCpp, "indirect_memory=", "Capture evidence must expose indirect-memory support.");
  AssertContains(evidenceCpp, "Symbol/runtime environment limited stackwalk quality", "Evidence must describe symbol/runtime degradation.");
  AssertContains(recommendationCpp, "richer crash recapture profile", "Recommendations must prefer richer recapture profiles before generic full-memory advice.");
  AssertContains(recommendationCpp, "indirect memory", "Recommendations must acknowledge richer indirect-memory capture when present.");
  AssertContains(recommendationCpp, "Fix dbghelp/msdia or symbol cache/path health first", "Recommendations must call out symbol/runtime remediation.");
}

void TestCrashLoggerSystemPathPromotionGuardSourceContracts()
{
  const auto analyzerCpp = ReadAllText(ProjectRoot() / "dump_tool" / "src" / "Analyzer.cpp");
  AssertContains(
    analyzerCpp,
    "IsCrashLoggerFrameModuleLoadedFromSystemPath",
    "Crash Logger promotion must check the loaded module path, not only its filename.");
  AssertContains(
    analyzerCpp,
    "IsLikelyWindowsSystemModulePath(loaded.path)",
    "Crash Logger promotion must reject modules loaded from a Windows system path.");
  AssertContains(
    analyzerCpp,
    "ApplyCrashLoggerCorroborationToSuspects(&out, allModules)",
    "Crash Logger suspect corroboration must receive loaded module paths.");
  AssertContains(
    analyzerCpp,
    "out->crash_logger_direct_fault_eligible =",
    "Direct-fault observations must keep a separate actionable eligibility flag.");
  AssertContains(
    analyzerCpp,
    "out->crash_logger_first_actionable_probable_eligible =",
    "Probable-frame observations must keep a separate actionable eligibility flag.");
  AssertContains(
    analyzerCpp,
    "out->crash_logger_probable_streak_eligible =",
    "Probable-streak observations must keep a separate actionable eligibility flag.");
  AssertNotContains(
    analyzerCpp,
    "out->crash_logger_direct_fault_module.clear()",
    "Ineligible Crash Logger observations must remain available as raw evidence.");
}

void TestAddressDbDiagnosticSourceContracts()
{
  const auto root = ProjectRoot();
  const auto analyzerCpp = ReadAllText(root / "dump_tool" / "src" / "Analyzer.cpp");
  const auto resolverHeader = ReadAllText(root / "dump_tool" / "src" / "AddressResolver.h");
  const auto resolverCpp = ReadAllText(root / "dump_tool" / "src" / "AddressResolver.cpp");

  AssertContains(resolverHeader, "enum class LoadStatus", "AddressResolver must expose a load-status enum for diagnostics.");
  AssertContains(resolverCpp, "LoadStatus::kMissingGameVersion", "AddressResolver must distinguish missing game-version entries.");
  AssertContains(analyzerCpp, "address_db/skyrimse_functions.json not found", "Analyzer must tell users when the address DB file is missing.");
  AssertContains(analyzerCpp, "has no entry for game_version", "Analyzer must tell users when the address DB lacks the current game version.");
}

void TestCrashLoggerFrameConsensusContracts()
{
  const auto root = ProjectRoot();
  const auto consensusSrc = ReadJoinedText({
    root / "dump_tool" / "src" / "CandidateConsensus.cpp",
    root / "dump_tool" / "src" / "EvidenceBuilderCandidates.cpp",
  });

  AssertContains(consensusSrc, "crash_logger_frame", "Candidate consensus must recognize the crash_logger_frame family.");
  AssertContains(consensusSrc, "actionable_stack", "Candidate consensus must still admit actionable_stack agreement.");
  AssertContains(consensusSrc, "crash_logger_object_ref", "Candidate consensus must still admit crash_logger_object_ref agreement.");
  AssertContains(consensusSrc, "cross_validated", "Candidate consensus must support cross_validated outcomes.");
  AssertContains(consensusSrc, "related", "Candidate consensus must support related outcomes.");
  AssertContains(consensusSrc, "conflicting", "Candidate consensus must support conflicting outcomes.");
  AssertContains(
    consensusSrc,
    "if (!out || r.crash_logger_pairing_ambiguous)",
    "An ambiguous CrashLogger pairing must raise no candidate (evidence_interpretation_tests checks the result).");

  const auto analyzerSrc = ReadAllText(root / "dump_tool" / "src" / "Analyzer.cpp");
  AssertContains(
    analyzerSrc,
    "if (out->crash_logger_pairing_ambiguous)",
    "Ambiguous CrashLogger pairing must not reorder independent stack suspects.");
  AssertOrdered(
    analyzerSrc,
    "DowngradeCrashLoggerLogForOtherLocation(&out);",
    "IntegrateCrashLoggerFrameSignals(allModules, &out",
    "A log naming another exception location must be downgraded before its frame signals are used.");
  AssertOrdered(
    analyzerSrc,
    "out->crash_logger_location_mismatch = true;",
    "out->crash_logger_pairing_ambiguous = true;",
    "A location mismatch must take the ambiguous-pairing path for suspects and candidates.");
  AssertOrdered(
    analyzerSrc,
    "bool CrashLoggerLogDescribesThisCrash(const AnalysisResult& out)",
    "!crashlogger_core::CrashLoggerLocationContradictsDumpFault(",
    "The signature gate must share the location check (path-qualified modules, Crash Logger self-faults).");
}

void TestFreezeAnalysisSourceContracts()
{
  const auto root = ProjectRoot();
  const auto analyzerHeader = ReadAllText(root / "dump_tool" / "src" / "Analyzer.h");
  const auto analyzerCpp = ReadJoinedText({
    root / "dump_tool" / "src" / "Analyzer.cpp",
    root / "dump_tool" / "src" / "Analyzer.CaptureInputs.cpp",
  });
  const auto analyzerInternalsHeader = ReadAllText(root / "dump_tool" / "src" / "AnalyzerInternals.h");

  AssertContains(analyzerHeader, "FreezeAnalysisResult", "AnalysisResult must define a freeze analysis model.");
  AssertContains(analyzerHeader, "freeze_analysis", "AnalysisResult must store freeze analysis.");
  AssertContains(analyzerHeader, "BlackboxFreezeSummary", "AnalysisResult contracts must define a blackbox freeze aggregate.");
  AssertContains(analyzerHeader, "deadlock_likely", "Freeze analysis state ids must include deadlock_likely.");
  AssertContains(analyzerHeader, "loader_stall_likely", "Freeze analysis state ids must include loader_stall_likely.");
  AssertContains(analyzerHeader, "freeze_candidate", "Freeze analysis state ids must include freeze_candidate.");
  AssertContains(analyzerHeader, "freeze_ambiguous", "Freeze analysis state ids must include freeze_ambiguous.");
  AssertContains(analyzerCpp, "BuildFreezeCandidateConsensus", "Analyzer must call freeze candidate consensus.");
  AssertContains(analyzerCpp, "BlackboxFreezeSummary", "Analyzer must build a blackbox freeze summary for loader-stall analysis.");
  AssertContains(analyzerHeader, "FirstChanceSummary", "AnalysisResult contracts must define a first-chance aggregate.");
  AssertContains(analyzerCpp, "first_chance_context", "Analyzer must attach first-chance context to analysis results.");
  AssertContains(analyzerInternalsHeader, "BuildFirstChanceSummary", "Analyzer internals must expose a first-chance aggregate builder.");
  AssertContains(analyzerCpp, "BuildFirstChanceSummary", "Analyzer must build a first-chance aggregate from blackbox events.");
  AssertContains(analyzerHeader, "support_quality", "Freeze analysis output must carry support_quality.");
  const auto freezeConsensusCpp = ReadAllText(root / "dump_tool" / "src" / "FreezeCandidateConsensus.cpp");
  AssertContains(freezeConsensusCpp, "snapshot_consensus_backed", "Freeze consensus must distinguish snapshot_consensus_backed support quality.");
  AssertContains(freezeConsensusCpp, "snapshot_backed", "Freeze consensus must distinguish snapshot_backed support quality.");
  AssertContains(freezeConsensusCpp, "snapshot_fallback", "Freeze consensus must distinguish snapshot_fallback support quality.");
  AssertContains(freezeConsensusCpp, "live_process", "Freeze consensus must distinguish live_process support quality.");
  AssertContains(freezeConsensusCpp, "cycle_consensus", "Freeze consensus must consume cycle_consensus metadata.");
  AssertContains(freezeConsensusCpp, "repeated_cycle_tids", "Freeze consensus must consume repeated cycle tids metadata.");
  AssertContains(freezeConsensusCpp, "consistent_loading_signal", "Freeze consensus must consume consistent loading signal metadata.");
}

void TestFirstChanceCtdCandidateSourceContracts()
{
  const auto root = ProjectRoot();
  const auto candidateBuilder = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderCandidates.cpp");
  const auto firstChance = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderEvidence.Context.cpp");
  const auto summaryCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderSummary.cpp");
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");

  AssertContains(candidateBuilder, "first_chance_context",
                 "CTD candidate aggregation must add a first_chance_context family.");
  AssertContains(candidateBuilder, "repeated_signature_count > 0u",
                 "CTD first-chance candidate boosts must require repeated suspicious signatures.");
  AssertContains(candidateBuilder, "HasDenseFirstChanceLoadingWindow(summary)",
                 "CTD candidates must use the common dense loading-window check.");
  const auto denseLoading = skydiag::tests::source_guard::ExtractFunctionBody(
    firstChance, "bool HasDenseFirstChanceLoadingWindow(");
  AssertContains(denseLoading, "return summary.recent_count >= 3u &&",
                 "Dense first-chance context must require at least three recent exceptions.");
  AssertContains(denseLoading, "summary.loading_window_count >= 2u &&",
                 "Dense first-chance context must require at least two exceptions in the loading window.");
  AssertContains(candidateBuilder, "recent_non_system_modules",
                 "CTD first-chance candidate boosts must link via repeated non-system modules.");
  AssertContains(candidateBuilder, "ctx.isGameExe || ctx.isSystem",
                 "CTD first-chance candidate boosts must be limited to EXE/system victims.");
  AssertNotContains(candidateBuilder, "existing object-ref/stack/resource candidate already present",
                    "CTD first-chance linkage must come from DLL/mod/plugin matches, not generic candidate presence.");
  AssertContains(summaryCpp, "CandidateHasScorableFirstChanceSupport(",
                 "The summary must use the shared first-chance support check.");
  AssertContains(firstChance, "first_chance_context",
                 "Summary family labels must include first_chance_context when it supports a CTD candidate.");
  AssertContains(recommendationCpp, "first-chance",
                 "Recommendations must explain repeated first-chance context for boosted CTD candidates.");
  AssertContains(summaryCpp, "Repeated suspicious first-chance context also matched this candidate.",
                 "EXE/system victim frame-backed summaries must mention repeated first-chance context when it reinforces the DLL candidate.");
  AssertContains(recommendationCpp, "check the repeated first-chance path before broad EXE/system triage",
                 "Related frame-backed CTD recommendations must prioritize the repeated first-chance path before broad EXE/system triage.");
  AssertContains(summaryCpp, "Repeated crash bucket history also matched this candidate.",
                 "EXE/system victim frame-backed summaries must mention repeated crash bucket history when it reinforces the DLL candidate.");
  AssertContains(recommendationCpp, "compare repeated same-bucket crashes before broad EXE/system triage",
                 "Related frame-backed CTD recommendations must prioritize repeated same-bucket crash history before broad EXE/system triage.");
  AssertContains(summaryCpp, "Nearby resource provider activity also matched this candidate.",
                 "EXE/system victim frame-backed summaries must mention nearby resource provider activity when it reinforces the DLL candidate.");
  AssertContains(recommendationCpp, "compare nearby resource providers before broad EXE/system triage",
                 "Related frame-backed CTD recommendations must prioritize nearby resource providers before broad EXE/system triage.");
}

void TestRecaptureEvaluationConsumptionSourceContracts()
{
  const auto root = ProjectRoot();
  const auto analyzerHeader = ReadAllText(root / "dump_tool" / "src" / "Analyzer.h");
  const auto analyzerCpp = ReadJoinedText({
    root / "dump_tool" / "src" / "Analyzer.cpp",
    root / "dump_tool" / "src" / "Analyzer.History.cpp",
  });
  const auto outputWriter = ReadJoinedText({
    root / "dump_tool" / "src" / "OutputWriter.cpp",
    root / "dump_tool" / "src" / "OutputWriter.Summary.cpp",
    root / "dump_tool" / "src" / "OutputWriter.Report.cpp",
  });
  const auto evidenceCpp = ReadEvidenceBuilderEvidenceText(root);
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");

  AssertContains(analyzerHeader, "incident_recapture_target_profile", "AnalysisResult must expose recapture target profile metadata.");
  AssertContains(analyzerHeader, "incident_recapture_reasons", "AnalysisResult must expose recapture reason metadata.");
  AssertContains(analyzerCpp, "recapture_evaluation", "Analyzer must load incident recapture metadata from the manifest.");
  AssertContains(outputWriter, "recapture_evaluation", "OutputWriter must consume incident recapture metadata.");
  AssertContains(outputWriter, "RecaptureReasons:", "Report text must print recapture reasons.");
  AssertContains(outputWriter, "RecaptureEscalationLevel:", "Report text must print recapture escalation level.");
  AssertContains(evidenceCpp, "Capture recapture context", "Evidence must explain why a recapture profile was chosen.");
  AssertContains(evidenceCpp, "incident_recapture_target_profile", "Evidence recapture explanations must read the chosen target profile.");
  AssertContains(recommendationCpp, "freeze_snapshot_richer", "Recommendations must explain freeze snapshot richer recapture intent.");
  AssertContains(recommendationCpp, "crash_full", "Recommendations must explain crash_full recapture intent.");
}

void TestCrashLoggerFrameFixture_DirectFaultDllRuntimeContracts()
{
  const auto root = ProjectRoot();
  const auto log = ReadCrashLoggerFrameFixture("direct_fault_dll.log.txt");
  const auto analyzerCpp = ReadAllText(root / "dump_tool" / "src" / "Analyzer.cpp");
  const auto candidateCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderCandidates.cpp");
  const auto summaryCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderSummary.cpp");
  const auto builderCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilder.cpp");
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");

  AssertContains(log, "Precision.dll+0x000FDDC7",
                 "direct_fault_dll.log.txt: fixture must keep the direct DLL fault token.");
  AssertContains(log, "Precision.dll+00000003",
                 "direct_fault_dll.log.txt: fixture must keep the first actionable probable Precision frame.");
  AssertContains(analyzerCpp, "CanPromoteCrashLoggerFrameModule",
                 "direct_fault_dll.log.txt: direct-fault promotion must keep an explicit eligibility gate.");
  AssertContains(analyzerCpp, "crash_logger_direct_fault_module",
                 "direct_fault_dll.log.txt: analyzer must keep storing Crash Logger direct-fault modules.");
  AssertContains(candidateCpp, "CrashLogger direct-fault frame",
                 "direct_fault_dll.log.txt: candidate builder must keep surfacing direct-fault frame clues.");
  AssertContains(summaryCpp, "no second independent signal agrees yet",
                 "direct_fault_dll.log.txt: weak non-system DLL summaries must preserve isolated-frame caution.");
  AssertContains(summaryCpp, "fault-location evidence only",
                 "direct_fault_dll.log.txt: fallback non-system DLL summaries must avoid overclaiming from fault location alone.");
  AssertContains(builderCpp, "fault-location clue only; may be victim location",
                 "direct_fault_dll.log.txt: weak non-system DLL suspects must be downgraded before serialization.");
  AssertContains(recommendationCpp, "before treating it as the root cause",
                 "direct_fault_dll.log.txt: weak non-system DLL guidance must stay cautious before blaming the DLL.");
  AssertContains(recommendationCpp, "Compare nearby Crash Logger probable DLLs too",
                 "direct_fault_dll.log.txt: weak non-system DLL guidance should compare neighboring probable DLLs.");
  AssertContains(recommendationCpp, "when reporting to the mod author",
                 "direct_fault_dll.log.txt: corroborated DLL suspects may still escalate to mod-author reporting.");
}

void TestCrashLoggerFrameFixture_ExeVictimFirstProbableDllRuntimeContracts()
{
  const auto root = ProjectRoot();
  const auto log = ReadCrashLoggerFrameFixture("exe_victim_first_probable_dll.log.txt");
  const auto summaryCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderSummary.cpp");
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");
  // The frame wording the summary and the recommendations share.
  const auto frameWordingCpp = ReadSplitAwareText(root / "dump_tool" / "src" / "EvidenceBuilderUtil.cpp");

  AssertContains(log, "SkyrimSE.exe+0x00ABCDEF",
                 "exe_victim_first_probable_dll.log.txt: fixture must keep the EXE victim direct-fault token.");
  AssertContains(log, "ExampleMod.dll+00000003",
                 "exe_victim_first_probable_dll.log.txt: fixture must keep the first actionable probable DLL frame.");
  AssertContains(frameWordingCpp, "Crash Logger frame first",
                 "exe_victim_first_probable_dll.log.txt: EXE victim summaries must keep frame-first wording.");
  AssertContains(summaryCpp, "stronger than an isolated object ref",
                 "exe_victim_first_probable_dll.log.txt: frame-backed DLL guidance must outrank isolated object refs.");
  AssertContains(recommendationCpp, "DLL guidance",
                 "exe_victim_first_probable_dll.log.txt: recommendations must preserve DLL guidance wording.");
}

void TestCrashLoggerFrameFixture_FrameObjectRefConflictRuntimeContracts()
{
  const auto root = ProjectRoot();
  const auto log = ReadCrashLoggerFrameFixture("frame_object_ref_conflict.log.txt");
  const auto consensusCpp = ReadJoinedText({
    root / "dump_tool" / "src" / "CandidateConsensus.cpp",
    root / "dump_tool" / "src" / "EvidenceBuilderCandidates.cpp",
  });
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");

  AssertContains(log, "FrameBacked.dll+00000003",
                 "frame_object_ref_conflict.log.txt: fixture must keep the frame-backed DLL clue.");
  AssertContains(log, "\"OtherRef.esp\"",
                 "frame_object_ref_conflict.log.txt: fixture must keep the object-ref clue.");
  AssertContains(consensusCpp, "crash_logger_object_ref",
                 "frame_object_ref_conflict.log.txt: consensus must keep object-ref family support alongside frame clues.");
  AssertContains(consensusCpp, "conflicting",
                 "frame_object_ref_conflict.log.txt: consensus must keep conflicting candidate handling.");
  AssertContains(recommendationCpp, "object ref/stack evidence disagree",
                 "frame_object_ref_conflict.log.txt: recommendations must explain frame vs object-ref disagreement.");
}

void TestCrashLoggerFrameFixture_HookFrameworkVictimFirstProbableDllRuntimeContracts()
{
  const auto root = ProjectRoot();
  const auto log = ReadCrashLoggerFrameFixture("hook_framework_victim_first_probable_dll.log.txt");
  const auto summaryCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderSummary.cpp");
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");

  AssertContains(log, "CrashLoggerSSE.dll+0x00001234",
                 "hook_framework_victim_first_probable_dll.log.txt: fixture must keep the hook-framework fault token.");
  AssertContains(log, "RealCause.dll+00000003",
                 "hook_framework_victim_first_probable_dll.log.txt: fixture must keep the promoted non-hook DLL frame.");
  AssertContains(summaryCpp, "known hook framework",
                 "hook_framework_victim_first_probable_dll.log.txt: summary must keep hook-framework victim wording.");
  AssertContains(summaryCpp, "victim location",
                 "hook_framework_victim_first_probable_dll.log.txt: summary must keep victim-location guidance.");
  AssertContains(recommendationCpp, "known hook framework DLL",
                 "hook_framework_victim_first_probable_dll.log.txt: recommendations must keep hook-framework fallback guidance.");
}

void TestCrashLoggerFrameFixture_CppExceptionModuleSupportRuntimeContracts()
{
  const auto root = ProjectRoot();
  const auto log = ReadCrashLoggerFrameFixture("cpp_exception_module_support.log.txt");
  const auto analyzerCpp = ReadAllText(root / "dump_tool" / "src" / "Analyzer.cpp");
  const auto captureCpp = ReadAllText(root / "dump_tool" / "src" / "Analyzer.CaptureInputs.cpp");
  const auto evidenceCrashCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderEvidence.Crash.cpp");

  AssertContains(log, "C++ EXCEPTION:",
                 "cpp_exception_module_support.log.txt: fixture must keep the C++ exception block.");
  AssertContains(log, "Module: CppOwner.dll",
                 "cpp_exception_module_support.log.txt: fixture must keep the exception module line.");
  AssertContains(captureCpp, "crash_logger_cpp_exception_module",
                 "cpp_exception_module_support.log.txt: analyzer capture must keep storing the C++ exception module.");
  AssertContains(analyzerCpp, "Crash Logger C++ exception module support",
                 "cpp_exception_module_support.log.txt: analyzer promotion must keep additive C++ exception support.");
  AssertContains(evidenceCrashCpp, "Crash Logger: C++ exception details",
                 "cpp_exception_module_support.log.txt: evidence output must keep exposing C++ exception details.");
}

void TestCrashLoggerFrameFixture_SystemDllPathqualifiedFirstProbableDllRuntimeContracts()
{
  const auto root = ProjectRoot();
  const auto log = ReadCrashLoggerFrameFixture("system_dll_pathqualified_first_probable_dll.log.txt");
  const auto summaryCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderSummary.cpp");
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");

  AssertContains(log, "Faulting module path: C:\\Windows\\System32\\KERNELBASE.dll",
                 "system_dll_pathqualified_first_probable_dll.log.txt: fixture must keep the path-qualified system victim token.");
  AssertContains(log, "D:\\Mods\\SystemVictim.dll+00000003",
                 "system_dll_pathqualified_first_probable_dll.log.txt: fixture must keep the promoted non-system DLL frame.");
  AssertContains(summaryCpp, "Windows system DLL",
                 "system_dll_pathqualified_first_probable_dll.log.txt: summary must keep system-DLL victim wording.");
  AssertContains(summaryCpp, "stronger than an isolated object ref",
                 "system_dll_pathqualified_first_probable_dll.log.txt: system-DLL victim summaries must prefer frame-backed DLL guidance.");
  AssertContains(recommendationCpp, "DLL guidance",
                 "system_dll_pathqualified_first_probable_dll.log.txt: recommendations must keep DLL guidance wording for system victims.");
}

void TestStandaloneStackwalkRuntimeContracts()
{
  const auto root = ProjectRoot();
  const auto consensusCpp = ReadAllText(root / "dump_tool" / "src" / "CandidateConsensus.cpp");
  const auto summaryCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderSummary.cpp");
  const auto recommendationCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderRecommendations.cpp");
  const auto winUiCandidates = ReadAllText(root / "dump_tool_winui" / "MainWindowViewModel.Candidates.cs");
  const auto winUiRecommendations = ReadAllText(root / "dump_tool_winui" / "MainWindowViewModel.Recommendations.cs");

  AssertContains(consensusCpp, "strongStackOnly",
                 "Standalone stackwalk CTD handling must distinguish strong stackwalk-only candidates from weak stack-scan-only clues.");
  AssertContains(summaryCpp, "Tullius callstack first points to DLL candidate",
                 "Standalone stackwalk-backed summaries must expose Tullius callstack-first wording.");
  AssertContains(summaryCpp, "stronger than stack scan only",
                 "Standalone stackwalk-backed summaries must explain why callstack-backed clues outrank stack scan only.");
  AssertContains(recommendationCpp, "Tullius callstack first points to DLL candidate",
                 "Standalone stackwalk-backed recommendations must expose Tullius callstack-first wording.");
  AssertContains(winUiCandidates, "Tullius callstack first",
                 "WinUI evidence agreement must expose standalone Tullius callstack-first wording.");
  AssertContains(winUiRecommendations, "Tullius callstack: check",
                 "WinUI next-action summary must expose standalone Tullius callstack guidance.");
}

void TestResourceProviderScoreOnlyRuntimeContracts()
{
  const auto root = ProjectRoot();
  const auto candidateCpp = ReadAllText(root / "dump_tool" / "src" / "EvidenceBuilderCandidates.cpp");
  const auto consensusCpp = ReadAllText(root / "dump_tool" / "src" / "CandidateConsensus.cpp");

  AssertContains(candidateCpp, "signal.weight = (row.hitCount >= 2u && row.bestDistanceMs <= 150.0) ? 5u",
                 "resource-provider tuning must use hitCount plus distance for the top score-only bump.");
  AssertContains(candidateCpp, "((row.bestDistanceMs <= 300.0) || row.hitCount >= 2u) ? 4u : 3u",
                 "resource-provider tuning must keep lower-tier boosts score-only without changing status rules.");
  AssertContains(consensusCpp, "strongFrameOnly",
                 "resource-provider score-only tuning must not require new status-promotion rules.");
}

}  // namespace

int main()
{
  TestSignatureDatabaseRuntime();
  TestNullAccessViolationSignatureRuntime();
  TestLegacyNullAddressFieldFailsClosedRuntime();
  TestSignatureDatabaseRejectsUnknownFutureSchemaRuntime();
  TestSignatureCallstackContainsRuntime();
  TestContentCatalogSignatureRuntime();
  TestKnownCrashSiteSignaturesRuntime();
  TestPapyrusScriptLoadSignatureRuntime();
  TestAiPathingFreezeSignatureRuntime();
  TestCellLoadLockOrderDeadlockSignatureRuntime();
  TestCellLoadSelfDeadlockSignatureRuntime();
  TestWorkerSpinLockDeadlockSignatureRuntime();
  TestGameLockSignatureRejectsMalformedEntries();
  TestFreezeSignatureRejectsMalformedEntries();
  TestSignatureRejectsMalformedExceptionAndObjectConstraints();
  TestSignatureDatabaseToleratesMalformedEntries();
  TestAddressResolverRuntime();
  TestAddressResolverToleratesMalformedEntries();
  TestStackwalkRuntimeCanUseBundledGameMsdia();
  TestAddressResolverLoadStatusRuntime();
  TestCrashHistoryRuntime();
  TestCrashHistoryBucketCorrelation();
  TestCrashHistoryBucketCandidateStats();
  TestCrashHistoryCombinesModuleSpellings();
  TestCrashHistoryCandidateKeyVersionMigration();
  TestCrashHistorySameDumpIsIdempotent();
  TestCrashHistorySameStemIdentityIsolation();
  TestHistoryCopiesAndRecaptures();
  TestCrashHistorySaveLoadStats();
  TestSaveLoadHistoryFingerprint();
  TestCrashHistoryLoadSaysWhy();
#ifdef _WIN32
  TestCrashHistoryFailedReplacementPreservesExistingFile();
#endif
  TestCaptureQualitySourceContracts();
  TestCrashLoggerSystemPathPromotionGuardSourceContracts();
  TestAddressDbDiagnosticSourceContracts();
  TestCrashLoggerFrameConsensusContracts();
  TestFreezeAnalysisSourceContracts();
  TestFirstChanceCtdCandidateSourceContracts();
  TestRecaptureEvaluationConsumptionSourceContracts();
  TestCrashLoggerFrameFixture_DirectFaultDllRuntimeContracts();
  TestCrashLoggerFrameFixture_ExeVictimFirstProbableDllRuntimeContracts();
  TestCrashLoggerFrameFixture_FrameObjectRefConflictRuntimeContracts();
  TestCrashLoggerFrameFixture_HookFrameworkVictimFirstProbableDllRuntimeContracts();
  TestCrashLoggerFrameFixture_CppExceptionModuleSupportRuntimeContracts();
  TestCrashLoggerFrameFixture_SystemDllPathqualifiedFirstProbableDllRuntimeContracts();
  TestStandaloneStackwalkRuntimeContracts();
  TestResourceProviderScoreOnlyRuntimeContracts();
  return 0;
}
