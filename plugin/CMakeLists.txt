cmake_minimum_required(VERSION 3.24)

project(SkyrimDiagPlugin VERSION ${CMAKE_PROJECT_VERSION} LANGUAGES CXX)

set(TARGET_NAME SkyrimDiag)

set(_plugin_info_generated "${CMAKE_CURRENT_BINARY_DIR}/generated/SkyrimDiagPluginInfo.cpp")
configure_file(
  "${CMAKE_SOURCE_DIR}/cmake/SkyrimDiagPluginInfo.cpp.in"
  "${_plugin_info_generated}"
  @ONLY
)

set(headers
  include/SkyrimDiag/Blackbox.h
  include/SkyrimDiag/CloseRequestHooks.h
  include/SkyrimDiag/CrashHandler.h
  include/SkyrimDiag/CrashHookConfig.h
  include/SkyrimDiag/EventSinks.h
  include/SkyrimDiag/Heartbeat.h
  include/SkyrimDiag/HelperWatchdog.h
  include/SkyrimDiag/OwnedJThread.h
  include/SkyrimDiag/PerformanceCounter.h
  include/SkyrimDiag/PluginRegistration.h
  include/SkyrimDiag/ResourceLog.h
  include/SkyrimDiag/SharedMemory.h)

set(sources
  src/Blackbox.cpp
  src/CloseRequestHooks.cpp
  src/CrashHandler.cpp
  src/EventSinks.cpp
  src/Heartbeat.cpp
  src/MsvcRegexStub.cpp
  "${_plugin_info_generated}"
  src/HelperLauncher.cpp
  src/PluginConfig.cpp
  src/PluginLog.cpp
  src/PluginMain.cpp
  src/ResourceHooks.cpp
  src/ResourceLog.cpp
  src/SharedMemory.cpp)

add_library(${TARGET_NAME} SHARED ${headers} ${sources})
skydiag_add_version_resource(
  ${TARGET_NAME}
  "SkyrimDiag.dll"
  "SkyrimDiag SKSE plugin"
  "VFT_DLL"
)

target_include_directories(${TARGET_NAME}
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")

target_link_libraries(${TARGET_NAME}
  PRIVATE
    skydiag_shared
    CommonLibSSE::CommonLibSSE
    Psapi)

target_compile_definitions(${TARGET_NAME}
  PRIVATE
    _UNICODE
    UNICODE)

set_property(TARGET ${TARGET_NAME} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

if(DEFINED ENV{SKYRIM_FOLDER})
  set(_skyrim_plugins "$ENV{SKYRIM_FOLDER}/Data/SKSE/Plugins")
  add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_skyrim_plugins}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:${TARGET_NAME}>" "${_skyrim_plugins}/SkyrimDiag.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_PDB_FILE:${TARGET_NAME}>" "${_skyrim_plugins}/SkyrimDiag.pdb"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/dist/SkyrimDiag.ini" "${_skyrim_plugins}/SkyrimDiag.ini"
  )
elseif(DEFINED ENV{SKYRIM_MODS_FOLDER})
  set(_mods_plugins "$ENV{SKYRIM_MODS_FOLDER}/SkyrimDiag/SKSE/Plugins")
  add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_mods_plugins}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:${TARGET_NAME}>" "${_mods_plugins}/SkyrimDiag.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_PDB_FILE:${TARGET_NAME}>" "${_mods_plugins}/SkyrimDiag.pdb"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/dist/SkyrimDiag.ini" "${_mods_plugins}/SkyrimDiag.ini"
  )
endif()
