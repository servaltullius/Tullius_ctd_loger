cmake_minimum_required(VERSION 3.24)

project(SkyrimDiagHelper LANGUAGES CXX)

find_package(nlohmann_json CONFIG REQUIRED)

add_executable(${PROJECT_NAME}
  src/AddressLibraryFile.cpp
  src/CompatibilityPreflight.cpp
  src/Config.cpp
  src/CrashEtwCapture.cpp
  src/CrashCapture.cpp
  src/CrashObjectMemory.cpp
  src/DisplayChangeHistory.cpp
  src/DisplayChangeWatcher.cpp
  src/GpuDriverEvents.cpp
  src/GpuMemory.cpp
  src/ModuleSnapshot.h
  src/ModuleUnwindMemory.cpp
  src/DumpProfile.cpp
  src/DumpToolLaunch.cpp
  src/DumpWriter.cpp
  src/EtwCapture.cpp
  src/ExceptionInHandler.cpp
  src/FreezeCapture.cpp
  src/HangCapture.cpp
  src/HangCapture.Guards.cpp
  src/HangCapture.Execute.cpp
  src/HangObjectMemory.cpp
  src/HelperExePath.h
  src/HelperCommon.cpp
  src/HelperLog.cpp
  src/HelperMain.Startup.cpp
  src/HelperMain.Exit.cpp
  src/HelperMain.ExitDrain.cpp
  src/HelperMain.Process.cpp
  src/HelperMain.Loop.cpp
  src/HookPageRecord.cpp
  src/HangDetect.cpp
  src/IncidentManifest.cpp
  src/LoadStats.cpp
  src/ManualCapture.cpp
  src/ManualCaptureKeyWatcher.cpp
  src/ModalDialogProbe.cpp
  src/PendingCrashAnalysis.cpp
  src/PendingCrashAnalysis.Decision.cpp
  src/PendingCrashAnalysis.Execute.cpp
  src/PssSnapshot.cpp
  src/PluginScanner.cpp
  src/PluginScanner.Mo2.cpp
  src/PluginScanner.Process.cpp
  src/ProcessAttach.cpp
  src/ProcessUtil.cpp
  src/QuitRequestWatcher.cpp
  src/RetentionWorker.cpp
  src/SaveLoadRecord.cpp
  src/SkseLogParser.cpp
  src/StackCodeMemory.cpp
  src/WctCapture.cpp
  src/WerExitEvent.cpp
  src/WindowHeuristics.cpp
  src/main.cpp
  src/BlackboxCursor.h
  src/CompatibilityPreflight.h
  src/CrashObjectMemory.h
  src/DisplayChangeHistory.h
  src/DisplayChangeWatcher.h
  src/EventLogCommon.h
  src/ExceptionInHandler.h
  src/GpuDriverEvents.h
  src/GpuMemory.h
  src/HangObjectMemory.h
  src/HookPageRecord.h
  src/ModuleUnwindMemory.h
  src/StackCodeMemory.h
  src/WerExitEvent.h
  include/SkyrimDiagHelper/Config.h
  include/SkyrimDiagHelper/DumpProfile.h
  include/SkyrimDiagHelper/DumpWriter.h
  include/SkyrimDiagHelper/HangDetect.h
  include/SkyrimDiagHelper/LoadStats.h
  include/SkyrimDiagHelper/ModalDialogProbe.h
  include/SkyrimDiagHelper/PluginScanner.h
  include/SkyrimDiagHelper/ProcessAttach.h
  include/SkyrimDiagHelper/SkseLogParser.h
  src/FreezeCapture.h
  src/HangCaptureInternal.h
  src/PssSnapshot.h
  src/PendingCrashAnalysisInternal.h
  src/QuitRequestWatcher.h
  src/RetentionWorker.h
  src/SaveLoadRecord.h
  src/SeqlockCopy.h
  include/SkyrimDiagHelper/WctCapture.h)

skydiag_add_version_resource(
  ${PROJECT_NAME}
  "SkyrimDiagHelper.exe"
  "SkyrimDiag crash and hang capture helper"
  "VFT_APP"
)

target_include_directories(${PROJECT_NAME}
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")

target_link_libraries(${PROJECT_NAME}
  PRIVATE
    skydiag_shared
    nlohmann_json::nlohmann_json
    Advapi32
    Bcrypt
    User32
    Dbghelp
    Version
    Shell32
    Ole32
    Wevtapi)

target_compile_definitions(${PROJECT_NAME}
  PRIVATE
    _UNICODE
    UNICODE)

set_property(TARGET ${PROJECT_NAME} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_SOURCE_DIR}/dist/SkyrimDiagHelper.ini"
    "$<TARGET_FILE_DIR:${PROJECT_NAME}>/SkyrimDiagHelper.ini"
)
