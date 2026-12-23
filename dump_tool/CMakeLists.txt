cmake_minimum_required(VERSION 3.24)

project(SkyrimDiagDumpTool VERSION ${CMAKE_PROJECT_VERSION} LANGUAGES CXX)

find_package(nlohmann_json CONFIG REQUIRED)
find_package(lz4 CONFIG REQUIRED)

add_library(SkyrimDiagDumpToolCore STATIC
  src/Analyzer.cpp
  src/Analyzer.CaptureInputs.cpp
  src/DumpObjects.cpp
  src/Analyzer.History.cpp
  src/Analyzer.h
  src/AnalyzerBuild.cpp
  src/AnalyzerBuild.h
  src/AnalyzerPipeline.h
  src/HookStubRace.h
  src/AnalyzerInternals.cpp
  src/AnalyzerInternals.h
  src/AnalyzerInternalsBlackbox.cpp
  src/AnalyzerInternalsFirstChance.cpp
  src/AnalyzerInternalsCrashBucket.cpp
  src/AnalyzerInternalsFaultInstruction.cpp
  src/AnalyzerInternalsHookStubRace.cpp
  src/AnalyzerInternalsStackScan.cpp
  src/AnalyzerInternalsWct.cpp
  src/AnalyzerInternalsStackwalk.cpp
  src/ProcessExit.cpp
  src/AnalyzerInternalsStackwalkDumpImage.cpp
  src/AnalyzerInternalsStackwalkFormat.cpp
  src/AnalyzerInternalsStackwalkScoring.cpp
  src/AnalyzerInternalsStackwalkMemory.cpp
  src/AnalyzerInternalsStackwalkPriv.h
  src/AnalyzerInternalsStackwalkSymbols.cpp
  src/EarlierException.cpp
  src/EarlierException.h
  src/EngineSpinLoop.cpp
  src/EngineSpinLoop.h
  src/ConsoleCommand.cpp
  src/ConsoleCommand.h
  src/FaultInstruction.cpp
  src/X64Decode.cpp
  src/FaultInstructionText.cpp
  src/FreedHook.cpp
  src/FreedHook.h
  src/FaultInstruction.h
  src/EvidenceBuilder.cpp
  src/EvidenceBuilder.h
  src/EvidenceBuilderCandidates.cpp
  src/EvidenceBuilderInputOrigin.cpp
  src/EvidenceBuilderEvidence.cpp
  src/EvidenceBuilderEvidencePipeline.h
  src/EvidenceBuilderEvidence.Context.cpp
  src/EvidenceBuilderEvidence.Crash.cpp
  src/EvidenceBuilderEvidence.Freeze.cpp
  src/EvidenceBuilderPrivate.h
  src/EvidenceBuilderQuickAnswer.cpp
  src/EvidenceBuilderQuickAnswer.Text.cpp
  src/EvidenceBuilderRecommendations.cpp
  src/EvidenceBuilderSummary.cpp
  src/EvidenceBuilderUtil.cpp
  src/EvidenceBuilderUtil.Timeline.cpp
  src/CandidateConsensus.cpp
  src/CandidateConsensus.h
  src/CandidateRows.cpp
  src/CandidateRows.h
  src/FreezeCandidateConsensus.cpp
  src/FreezeCandidateConsensus.h
  src/GameLockWait.cpp
  src/GameLockWait.h
  src/MainThreadWait.cpp
  src/MemorySnapshot.cpp
  src/MemorySnapshot.h
  src/ProblematicModules.cpp
  src/ProblematicModules.h
  src/ModalDialogWait.cpp
  src/ModalDialogWait.h
  src/GraphicsInjectionDiag.cpp
  src/GraphicsInjectionDiag.h
  src/CrashLogger.cpp
  src/CrashLogger.h
  src/CrashLoggerParseCore.cpp
  src/CrashLoggerParseFiles.cpp
  src/CrashLoggerParseFrames.cpp
  src/CrashLoggerParseObjects.cpp
  src/CrashLoggerParseCore.h
  src/Mo2Index.cpp
  src/BsaIndex.cpp
  src/ScriptEvidence.cpp
  src/RecordedCrashLogger.cpp
  src/Mo2Index.h
  src/MinidumpUtil.cpp
  src/MinidumpUtil.h
  src/SignatureDatabase.cpp
  src/SignatureDatabase.h
  src/TroubleshootingGuide.cpp
  src/TroubleshootingGuide.h
  src/NextAction.cpp
  src/RecommendationClass.cpp
  src/RecommendationClass.h
  src/QuickAnswer.h
  src/PluginRules.cpp
  src/PluginRules.h
  src/AddressLibrary.h
  src/AddressResolver.cpp
  src/AddressResolver.h
  src/CrashHistory.cpp
  src/CrashHistory.h
  src/DisplayChanges.cpp
  src/DisplayChanges.h
  src/GpuDriverLog.cpp
  src/GpuDriverLog.h
  src/LoadedSaves.cpp
  src/LoadedSaves.h
  src/CleanExitEvidence.cpp
  src/CleanExitEvidence.h
  src/DumpIdentity.cpp
  src/DumpIdentity.h
  src/NativeApi.h
  src/Utf.cpp
  src/Utf.h
  src/OutputWriter.cpp
  src/OutputWriter.Summary.cpp
  src/OutputWriter.Candidates.cpp
  src/OutputWriter.Report.cpp
  src/OutputWriter.h
  src/OutputWriterInternals.cpp
  src/OutputWriterInternals.h)

target_link_libraries(SkyrimDiagDumpToolCore
  PUBLIC
    skydiag_shared
    nlohmann_json::nlohmann_json
    lz4::lz4
    Bcrypt
    Dbghelp
    Version
)

target_compile_definitions(SkyrimDiagDumpToolCore
  PRIVATE
    _UNICODE
    UNICODE
    SKYDIAG_ANALYZER_VERSION="${CMAKE_PROJECT_VERSION}")

set_property(TARGET SkyrimDiagDumpToolCore PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# The analyzer build id is rechecked on every build; the header is rewritten
# only when it changed.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(SKYDIAG_ANALYZER_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_target(skydiag_analyzer_build
  COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/write_analyzer_build.py"
    --repo-root "${CMAKE_CURRENT_SOURCE_DIR}/.."
    --output "${SKYDIAG_ANALYZER_BUILD_DIR}/SkyrimDiagAnalyzerBuild.h"
  BYPRODUCTS "${SKYDIAG_ANALYZER_BUILD_DIR}/SkyrimDiagAnalyzerBuild.h"
  COMMENT "Checking the analyzer build id"
  VERBATIM)
add_dependencies(SkyrimDiagDumpToolCore skydiag_analyzer_build)
target_include_directories(SkyrimDiagDumpToolCore PRIVATE "${SKYDIAG_ANALYZER_BUILD_DIR}")

add_library(SkyrimDiagDumpToolNative SHARED
  src/NativeApi.cpp
  src/NativeApi.h)

skydiag_add_version_resource(
  SkyrimDiagDumpToolNative
  "SkyrimDiagDumpToolNative.dll"
  "SkyrimDiag native dump analyzer"
  "VFT_DLL"
)

target_link_libraries(SkyrimDiagDumpToolNative
  PRIVATE
    SkyrimDiagDumpToolCore)

target_compile_definitions(SkyrimDiagDumpToolNative
  PRIVATE
    _UNICODE
    UNICODE)

set_property(TARGET SkyrimDiagDumpToolNative PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

add_executable(SkyrimDiagDumpToolCli
  src/DumpToolCliMain.cpp
)

skydiag_add_version_resource(
  SkyrimDiagDumpToolCli
  "SkyrimDiagDumpToolCli.exe"
  "SkyrimDiag command-line dump analyzer"
  "VFT_APP"
)

target_link_libraries(SkyrimDiagDumpToolCli
  PRIVATE
    SkyrimDiagDumpToolCore
)

target_compile_definitions(SkyrimDiagDumpToolCli
  PRIVATE
    _UNICODE
    UNICODE
)

set_property(TARGET SkyrimDiagDumpToolCli PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

add_executable(SkyrimDiagDumpToolWinUILauncher WIN32
  src/WinuiLauncher.cpp
)

skydiag_add_version_resource(
  SkyrimDiagDumpToolWinUILauncher
  "SkyrimDiagDumpToolWinUI.exe"
  "SkyrimDiag WinUI launcher"
  "VFT_APP"
)

target_link_libraries(SkyrimDiagDumpToolWinUILauncher
  PRIVATE
    skydiag_shared
    nlohmann_json::nlohmann_json
    Bcrypt
    Shell32
)

target_compile_definitions(SkyrimDiagDumpToolWinUILauncher
  PRIVATE
    _UNICODE
    UNICODE
)

set_target_properties(SkyrimDiagDumpToolWinUILauncher PROPERTIES
  OUTPUT_NAME "SkyrimDiagDumpToolWinUI"
)

set_property(TARGET SkyrimDiagDumpToolWinUILauncher PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

set(SKYDIAG_DUMP_TOOL_DATA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/data")
set(SKYDIAG_DUMP_TOOL_DATA_FILES
  "hook_frameworks.json"
  "crash_signatures.json"
  "graphics_injection_rules.json"
  "plugin_rules.json"
  "troubleshooting_guides.json"
  "address_db/skyrimse_functions.json"
)

# The native DLL and the CLI share one output directory. Copying the analyzer
# data from both targets' POST_BUILD steps raced when they finished linking at
# the same time, so a single target copies it once and both depend on it.
set(_data_copy_commands)
foreach(_rel IN LISTS SKYDIAG_DUMP_TOOL_DATA_FILES)
  if(EXISTS "${SKYDIAG_DUMP_TOOL_DATA_ROOT}/${_rel}")
    get_filename_component(_rel_dir "${_rel}" DIRECTORY)
    get_filename_component(_rel_name "${_rel}" NAME)
    if(_rel_dir)
      set(_dst_dir "$<TARGET_FILE_DIR:SkyrimDiagDumpToolCli>/data/${_rel_dir}")
    else()
      set(_dst_dir "$<TARGET_FILE_DIR:SkyrimDiagDumpToolCli>/data")
    endif()
    list(APPEND _data_copy_commands
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_dst_dir}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${SKYDIAG_DUMP_TOOL_DATA_ROOT}/${_rel}"
        "${_dst_dir}/${_rel_name}")
  endif()
endforeach()
add_custom_target(SkyrimDiagDumpToolData ALL
  ${_data_copy_commands}
  VERBATIM
)
add_dependencies(SkyrimDiagDumpToolNative SkyrimDiagDumpToolData)
add_dependencies(SkyrimDiagDumpToolCli SkyrimDiagDumpToolData)
