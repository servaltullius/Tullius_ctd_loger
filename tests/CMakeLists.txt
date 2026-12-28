# All test targets share the same C++ standard
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The release verification build uses RelWithDebInfo, which normally defines
# NDEBUG and compiles every standard assert() out of these test executables.
# Keep assertions active so a passing CTest result represents executed checks.
if(MSVC)
  add_compile_options(/UNDEBUG)
else()
  add_compile_options(-UNDEBUG)
endif()

# Headers in shared/ (SkyrimDiag*.h) are used by the analyzer sources most
# test targets compile, so every target can find them.
include_directories("${CMAKE_CURRENT_SOURCE_DIR}/../shared")

find_package(Python3 COMPONENTS Interpreter REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_executable(skydiag_assertions_enabled_tests
  assertions_enabled_tests.cpp
)
add_test(NAME skydiag_assertions_enabled_tests COMMAND skydiag_assertions_enabled_tests)

add_executable(skydiag_display_change_history_tests
  display_change_history_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/DisplayChangeHistory.cpp"
)
target_include_directories(skydiag_display_change_history_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src")
add_test(NAME skydiag_display_change_history_tests COMMAND skydiag_display_change_history_tests)

add_executable(skydiag_hang_suppression_tests
  hang_suppression_tests.cpp
)

target_include_directories(skydiag_hang_suppression_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
)

add_test(NAME skydiag_hang_suppression_tests COMMAND skydiag_hang_suppression_tests)

add_executable(skydiag_helper_watchdog_policy_tests
  helper_watchdog_policy_tests.cpp
)
target_include_directories(skydiag_helper_watchdog_policy_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../plugin/include"
)
add_test(NAME skydiag_helper_watchdog_policy_tests COMMAND skydiag_helper_watchdog_policy_tests)

add_executable(skydiag_helper_ini_text_tests
  helper_ini_text_tests.cpp
)
target_include_directories(skydiag_helper_ini_text_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
)
add_test(NAME skydiag_helper_ini_text_tests COMMAND skydiag_helper_ini_text_tests)

add_executable(skydiag_crashlogger_parser_tests
  crashlogger_parser_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseCore.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseFiles.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseFrames.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseObjects.cpp"
)

target_include_directories(skydiag_crashlogger_parser_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)

add_test(NAME skydiag_crashlogger_parser_tests COMMAND skydiag_crashlogger_parser_tests)

add_executable(skydiag_thread_entry_hook_tests
  thread_entry_hook_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseCore.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseFiles.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseFrames.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseObjects.cpp"
)
target_include_directories(skydiag_thread_entry_hook_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_thread_entry_hook_tests COMMAND skydiag_thread_entry_hook_tests)

add_executable(skydiag_address_library_tests
  address_library_tests.cpp
)
target_include_directories(skydiag_address_library_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
add_test(NAME skydiag_address_library_tests COMMAND skydiag_address_library_tests)

add_executable(skydiag_form_map_tests form_map_tests.cpp)
target_include_directories(skydiag_form_map_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
add_test(NAME skydiag_form_map_tests COMMAND skydiag_form_map_tests)

add_executable(skydiag_hook_stub_race_tests hook_stub_race_tests.cpp)
target_include_directories(skydiag_hook_stub_race_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_hook_stub_race_tests COMMAND skydiag_hook_stub_race_tests)

if(WIN32)
  add_executable(skydiag_evidence_summary_rebuild_tests evidence_summary_rebuild_tests.cpp)
  target_include_directories(skydiag_evidence_summary_rebuild_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src")
  target_link_libraries(skydiag_evidence_summary_rebuild_tests PRIVATE SkyrimDiagDumpToolCore)
  add_test(NAME skydiag_evidence_summary_rebuild_tests COMMAND skydiag_evidence_summary_rebuild_tests)

  add_executable(skydiag_blackbox_module_text_tests blackbox_module_text_tests.cpp ../plugin/src/Blackbox.cpp)
  target_include_directories(skydiag_blackbox_module_text_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../plugin/include")
  target_link_libraries(skydiag_blackbox_module_text_tests PRIVATE SkyrimDiagDumpToolCore)
  add_test(NAME skydiag_blackbox_module_text_tests COMMAND skydiag_blackbox_module_text_tests)

  add_executable(skydiag_crashlogger_search_integration_tests
    crashlogger_search_integration_tests.cpp
  )

  target_include_directories(skydiag_crashlogger_search_integration_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )

  # SkyrimDiagDumpToolCore is declared later by the Windows-only dump_tool
  # subdirectory; CMake resolves this target when generating the full graph.
  target_link_libraries(skydiag_crashlogger_search_integration_tests PRIVATE
    SkyrimDiagDumpToolCore
  )

  add_test(
    NAME skydiag_crashlogger_search_integration_tests
    COMMAND skydiag_crashlogger_search_integration_tests
  )

  add_executable(skydiag_crashlogger_later_crash_tests crashlogger_later_crash_tests.cpp)
  target_include_directories(skydiag_crashlogger_later_crash_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_crashlogger_later_crash_tests PRIVATE SkyrimDiagDumpToolCore)
  add_test(NAME skydiag_crashlogger_later_crash_tests COMMAND skydiag_crashlogger_later_crash_tests)
  add_test(NAME skydiag_second_fault_analyzer_tests COMMAND skydiag_crashlogger_later_crash_tests --second-fault)

  add_executable(skydiag_analyzer_state_runtime_tests
    analyzer_state_runtime_tests.cpp
  )
  target_include_directories(skydiag_analyzer_state_runtime_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_analyzer_state_runtime_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_analyzer_state_runtime_tests
    COMMAND skydiag_analyzer_state_runtime_tests
  )

  # BuildSummaryJson/BuildReportText output: schema, path redaction, the
  # plugin scan preview and the incident manifest lookup.
  add_executable(skydiag_summary_writer_runtime_tests
    summary_writer_runtime_tests.cpp
  )
  target_include_directories(skydiag_summary_writer_runtime_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_summary_writer_runtime_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_summary_writer_runtime_tests
    COMMAND skydiag_summary_writer_runtime_tests
  )

  # The helper's SkyrimDiag_Preflight.json masks symbol paths as the dump
  # tool's redacted summaries do.
  add_executable(skydiag_helper_path_redaction_tests
    helper_path_redaction_tests.cpp
  )
  target_include_directories(skydiag_helper_path_redaction_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  )
  target_link_libraries(skydiag_helper_path_redaction_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_helper_path_redaction_tests
    COMMAND skydiag_helper_path_redaction_tests
  )

  # What the analyzer takes from a dump: the pointer-scan start (review H3),
  # paths it may open (M16), module names of any length (L8).
  add_executable(skydiag_analyzer_dump_input_tests
    analyzer_dump_input_tests.cpp
  )
  target_include_directories(skydiag_analyzer_dump_input_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_analyzer_dump_input_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_analyzer_dump_input_tests
    COMMAND skydiag_analyzer_dump_input_tests
  )

  add_executable(skydiag_analyzer_dump_completeness_tests analyzer_dump_completeness_tests.cpp)
  target_include_directories(skydiag_analyzer_dump_completeness_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  )
  target_link_libraries(skydiag_analyzer_dump_completeness_tests PRIVATE SkyrimDiagDumpToolCore)
  add_test(NAME skydiag_analyzer_dump_completeness_tests COMMAND skydiag_analyzer_dump_completeness_tests)

  add_executable(skydiag_exception_code_recommendation_tests
    exception_code_recommendation_tests.cpp
  )
  target_include_directories(skydiag_exception_code_recommendation_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_exception_code_recommendation_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_exception_code_recommendation_tests
    COMMAND skydiag_exception_code_recommendation_tests
  )

  add_executable(skydiag_modal_dialog_recommendation_tests
    modal_dialog_recommendation_tests.cpp
  )
  target_include_directories(skydiag_modal_dialog_recommendation_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_modal_dialog_recommendation_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_modal_dialog_recommendation_tests
    COMMAND skydiag_modal_dialog_recommendation_tests
  )

  add_executable(skydiag_freeze_context_report_tests
    freeze_context_report_tests.cpp
  )
  target_include_directories(skydiag_freeze_context_report_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_freeze_context_report_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_freeze_context_report_tests
    COMMAND skydiag_freeze_context_report_tests
  )

  add_executable(skydiag_main_thread_hook_waiter_tests main_thread_hook_waiter_tests.cpp)
  target_include_directories(skydiag_main_thread_hook_waiter_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src")
  target_link_libraries(skydiag_main_thread_hook_waiter_tests PRIVATE SkyrimDiagDumpToolCore)
  add_test(NAME skydiag_main_thread_hook_waiter_tests COMMAND skydiag_main_thread_hook_waiter_tests)

  add_executable(skydiag_display_changes_report_tests display_changes_report_tests.cpp)
  target_include_directories(skydiag_display_changes_report_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src")
  target_link_libraries(skydiag_display_changes_report_tests PRIVATE SkyrimDiagDumpToolCore)
  add_test(NAME skydiag_display_changes_report_tests COMMAND skydiag_display_changes_report_tests)

  add_executable(skydiag_mo2_providers_source_tests
    mo2_providers_source_tests.cpp
  )
  target_include_directories(skydiag_mo2_providers_source_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_mo2_providers_source_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_mo2_providers_source_tests
    COMMAND skydiag_mo2_providers_source_tests
  )

  add_executable(skydiag_memory_snapshot_tests
    memory_snapshot_tests.cpp
  )
  target_include_directories(skydiag_memory_snapshot_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_memory_snapshot_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_memory_snapshot_tests
    COMMAND skydiag_memory_snapshot_tests
  )

  add_executable(skydiag_crash_test_findings_tests
    crash_test_findings_tests.cpp
  )
  target_include_directories(skydiag_crash_test_findings_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_crash_test_findings_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_crash_test_findings_tests
    COMMAND skydiag_crash_test_findings_tests
  )

  add_executable(skydiag_external_software_tests
    external_software_tests.cpp
  )
  target_include_directories(skydiag_external_software_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_external_software_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_external_software_tests
    COMMAND skydiag_external_software_tests
  )

  add_executable(skydiag_evidence_interpretation_tests
    evidence_interpretation_tests.cpp
  )
  target_include_directories(skydiag_evidence_interpretation_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_evidence_interpretation_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_evidence_interpretation_tests
    COMMAND skydiag_evidence_interpretation_tests
  )

  # The quick answer players read first: each case, the summary JSON field
  # and its place at the top of the report.
  add_executable(skydiag_quick_answer_tests
    quick_answer_tests.cpp
  )
  target_include_directories(skydiag_quick_answer_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_quick_answer_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_quick_answer_tests
    COMMAND skydiag_quick_answer_tests
  )

  # ADR-0039: the suspects, quick answer, conclusion, summary JSON and report
  # of a crash that happened while the thread handled an earlier exception.
  add_executable(skydiag_earlier_exception_analysis_tests
    earlier_exception_analysis_tests.cpp
  )
  target_include_directories(skydiag_earlier_exception_analysis_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_earlier_exception_analysis_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_earlier_exception_analysis_tests
    COMMAND skydiag_earlier_exception_analysis_tests
  )

  add_executable(skydiag_process_exit_tests process_exit_tests.cpp)
  target_include_directories(skydiag_process_exit_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src")
  target_link_libraries(skydiag_process_exit_tests PRIVATE SkyrimDiagDumpToolCore)
  add_test(NAME skydiag_process_exit_tests COMMAND skydiag_process_exit_tests)

  add_executable(skydiag_non_ascii_path_tests
    non_ascii_path_tests.cpp
  )
  target_include_directories(skydiag_non_ascii_path_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_non_ascii_path_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_non_ascii_path_tests
    COMMAND skydiag_non_ascii_path_tests
  )

  add_executable(skydiag_problematic_module_tests
    problematic_module_tests.cpp
  )
  target_include_directories(skydiag_problematic_module_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_problematic_module_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_problematic_module_tests
    COMMAND skydiag_problematic_module_tests
  )

  add_executable(skydiag_skse_log_report_tests
    skse_log_report_tests.cpp
  )
  target_include_directories(skydiag_skse_log_report_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_skse_log_report_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  add_test(
    NAME skydiag_skse_log_report_tests
    COMMAND skydiag_skse_log_report_tests
  )
endif()

add_executable(skydiag_i18n_core_tests
  i18n_core_tests.cpp
)

target_include_directories(skydiag_i18n_core_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)

add_test(NAME skydiag_i18n_core_tests COMMAND skydiag_i18n_core_tests)

add_executable(skydiag_winui_launcher_policy_tests
  winui_launcher_policy_tests.cpp
)

target_include_directories(skydiag_winui_launcher_policy_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)

add_test(NAME skydiag_winui_launcher_policy_tests COMMAND skydiag_winui_launcher_policy_tests)

add_executable(skydiag_bucket_tests
  bucket_tests.cpp
)

target_include_directories(skydiag_bucket_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)

add_test(NAME skydiag_bucket_tests COMMAND skydiag_bucket_tests)

add_executable(skydiag_winui_xaml_tests
  winui_xaml_tests.cpp
)

add_test(NAME skydiag_winui_xaml_tests COMMAND skydiag_winui_xaml_tests)

add_executable(skydiag_winui_headless_entrypoint_tests
  winui_headless_entrypoint_tests.cpp
)

add_test(NAME skydiag_winui_headless_entrypoint_tests COMMAND skydiag_winui_headless_entrypoint_tests)

add_executable(skydiag_analysis_summary_helpers_tests
  analysis_summary_helpers_tests.cpp
)

add_test(NAME skydiag_analysis_summary_helpers_tests COMMAND skydiag_analysis_summary_helpers_tests)

add_executable(skydiag_helper_crash_autopen_config_tests
  helper_crash_autopen_config_tests.cpp
)

add_test(NAME skydiag_helper_crash_autopen_config_tests COMMAND skydiag_helper_crash_autopen_config_tests)

add_executable(skydiag_dump_profile_tests
  dump_profile_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/DumpProfile.cpp"
)

target_include_directories(skydiag_dump_profile_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

add_test(NAME skydiag_dump_profile_tests COMMAND skydiag_dump_profile_tests)

add_executable(skydiag_manual_capture_chord_edge_tests
  manual_capture_chord_edge_tests.cpp
)
target_include_directories(skydiag_manual_capture_chord_edge_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
)
add_test(NAME skydiag_manual_capture_chord_edge_tests COMMAND skydiag_manual_capture_chord_edge_tests)

add_executable(skydiag_manual_capture_hotkey_tests
  manual_capture_hotkey_tests.cpp
)
target_include_directories(skydiag_manual_capture_hotkey_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
)
add_test(NAME skydiag_manual_capture_hotkey_tests COMMAND skydiag_manual_capture_hotkey_tests)

add_executable(skydiag_dump_writer_guard_tests
  dump_writer_guard_tests.cpp
)

add_test(NAME skydiag_dump_writer_guard_tests COMMAND skydiag_dump_writer_guard_tests)

add_executable(skydiag_pss_snapshot_guard_tests
  pss_snapshot_guard_tests.cpp
)

add_test(NAME skydiag_pss_snapshot_guard_tests COMMAND skydiag_pss_snapshot_guard_tests)

add_executable(skydiag_crash_capture_false_positive_guard_tests
  crash_capture_false_positive_guard_tests.cpp
)

add_test(NAME skydiag_crash_capture_false_positive_guard_tests COMMAND skydiag_crash_capture_false_positive_guard_tests)

add_executable(skydiag_crash_capture_filter_logic_tests
  crash_capture_filter_logic_tests.cpp
)

target_include_directories(skydiag_crash_capture_filter_logic_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

add_test(NAME skydiag_crash_capture_filter_logic_tests COMMAND skydiag_crash_capture_filter_logic_tests)

# ADR-0038: Application Error (event 1000) XML parsing, matching, formatting,
# retry/failure logic, and exit-branch wiring (portable; live smoke test on Win32).
add_executable(skydiag_wer_exit_event_tests
  wer_exit_event_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/WerExitEvent.cpp"
)

target_include_directories(skydiag_wer_exit_event_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

if(WIN32)
  target_link_libraries(skydiag_wer_exit_event_tests PRIVATE Wevtapi)
  target_compile_definitions(skydiag_wer_exit_event_tests PRIVATE _UNICODE UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_test(NAME skydiag_wer_exit_event_tests COMMAND skydiag_wer_exit_event_tests)
set_tests_properties(skydiag_wer_exit_event_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_crash_capture_refactored_guard_tests
  crash_capture_refactored_guard_tests.cpp
)

add_test(NAME skydiag_crash_capture_refactored_guard_tests COMMAND skydiag_crash_capture_refactored_guard_tests)

add_executable(skydiag_pending_crash_analysis_guard_tests
  pending_crash_analysis_guard_tests.cpp
)

add_test(NAME skydiag_pending_crash_analysis_guard_tests COMMAND skydiag_pending_crash_analysis_guard_tests)

add_executable(skydiag_plugin_runtime_guard_tests
  plugin_runtime_guard_tests.cpp
)

target_include_directories(skydiag_plugin_runtime_guard_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../plugin/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

add_test(NAME skydiag_plugin_runtime_guard_tests COMMAND skydiag_plugin_runtime_guard_tests)

if(WIN32)
  add_executable(skydiag_crash_incident_protocol_tests
    crash_incident_protocol_tests.cpp
  )
  target_link_libraries(skydiag_crash_incident_protocol_tests PRIVATE
    skydiag_shared
    SkyrimDiagDumpToolCore
  )
  target_include_directories(skydiag_crash_incident_protocol_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  add_test(
    NAME skydiag_crash_incident_protocol_tests
    COMMAND skydiag_crash_incident_protocol_tests
  )

  add_executable(skydiag_native_analyzer_build_tests
    native_analyzer_build_tests.cpp
  )
  target_link_libraries(skydiag_native_analyzer_build_tests PRIVATE
    SkyrimDiagDumpToolCore
  )
  target_include_directories(skydiag_native_analyzer_build_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  add_dependencies(skydiag_native_analyzer_build_tests SkyrimDiagDumpToolNative)
  add_test(
    NAME skydiag_native_analyzer_build_tests
    COMMAND skydiag_native_analyzer_build_tests $<TARGET_FILE:SkyrimDiagDumpToolNative>
  )
endif()

add_executable(skydiag_helper_preflight_guard_tests
  helper_preflight_guard_tests.cpp
)

add_test(NAME skydiag_helper_preflight_guard_tests COMMAND skydiag_helper_preflight_guard_tests)

add_executable(skydiag_helper_nothrow_filesystem_guard_tests
  helper_nothrow_filesystem_guard_tests.cpp
)

add_test(NAME skydiag_helper_nothrow_filesystem_guard_tests COMMAND skydiag_helper_nothrow_filesystem_guard_tests)

add_executable(skydiag_retention_tests
  retention_tests.cpp
)

target_include_directories(skydiag_retention_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

add_test(NAME skydiag_retention_tests COMMAND skydiag_retention_tests)
add_test(NAME skydiag_second_fault_retention_tests COMMAND skydiag_retention_tests --second-fault)

add_executable(skydiag_hook_stub_decoder_tests
  hook_stub_decoder_tests.cpp
)

target_include_directories(skydiag_hook_stub_decoder_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

add_test(NAME skydiag_hook_stub_decoder_tests COMMAND skydiag_hook_stub_decoder_tests)

add_executable(skydiag_summary_schema_fields_tests
  summary_schema_fields_tests.cpp
)

add_test(NAME skydiag_summary_schema_fields_tests COMMAND skydiag_summary_schema_fields_tests)

add_executable(skydiag_hook_framework_guard_tests
  hook_framework_guard_tests.cpp
)

add_test(NAME skydiag_hook_framework_guard_tests COMMAND skydiag_hook_framework_guard_tests)

add_executable(skydiag_hook_framework_json_tests
  hook_framework_json_tests.cpp
)

target_compile_definitions(skydiag_hook_framework_json_tests PRIVATE
  SKYDIAG_PROJECT_ROOT="${CMAKE_SOURCE_DIR}"
)

add_test(NAME skydiag_hook_framework_json_tests COMMAND skydiag_hook_framework_json_tests)
set_tests_properties(skydiag_hook_framework_json_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_json_schema_validation_guard_tests
  json_schema_validation_guard_tests.cpp
)

add_test(NAME skydiag_json_schema_validation_guard_tests COMMAND skydiag_json_schema_validation_guard_tests)

add_executable(skydiag_system_module_guard_tests
  system_module_guard_tests.cpp
)

add_test(NAME skydiag_system_module_guard_tests COMMAND skydiag_system_module_guard_tests)

add_executable(skydiag_scoring_logic_tests
  scoring_logic_tests.cpp
)

add_test(NAME skydiag_scoring_logic_tests COMMAND skydiag_scoring_logic_tests)
set_tests_properties(skydiag_scoring_logic_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_candidate_consensus_tests
  candidate_consensus_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CandidateConsensus.cpp"
)

target_include_directories(skydiag_candidate_consensus_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)

add_test(NAME skydiag_candidate_consensus_tests COMMAND skydiag_candidate_consensus_tests)
set_tests_properties(skydiag_candidate_consensus_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_freeze_candidate_consensus_tests
  freeze_candidate_consensus_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/FreezeCandidateConsensus.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/GameLockWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/MainThreadWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/AnalyzerInternalsWct.cpp"
)

target_include_directories(skydiag_freeze_candidate_consensus_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

target_link_libraries(skydiag_freeze_candidate_consensus_tests PRIVATE
  nlohmann_json::nlohmann_json
)

add_test(NAME skydiag_freeze_candidate_consensus_tests COMMAND skydiag_freeze_candidate_consensus_tests)

add_executable(skydiag_main_thread_wait_tests
  main_thread_wait_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/MainThreadWait.cpp"
)
target_include_directories(skydiag_main_thread_wait_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_main_thread_wait_tests COMMAND skydiag_main_thread_wait_tests)

# Engine-lock deadlocks (ADR-0021): the helper's window selection and lock
# decoding (shared/SkyrimDiagGameLocks.h) and the analyzer's waits and cycle.
add_executable(skydiag_game_lock_wait_tests
  game_lock_wait_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/GameLockWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/MainThreadWait.cpp"
)
target_include_directories(skydiag_game_lock_wait_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
add_test(NAME skydiag_game_lock_wait_tests COMMAND skydiag_game_lock_wait_tests)

add_executable(skydiag_engine_spin_loop_tests
  engine_spin_loop_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/EngineSpinLoop.cpp"
)
target_include_directories(skydiag_engine_spin_loop_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_engine_spin_loop_tests COMMAND skydiag_engine_spin_loop_tests)

add_executable(skydiag_fault_instruction_tests
  fault_instruction_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/FaultInstruction.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/X64Decode.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/FaultInstructionText.cpp"
)
target_include_directories(skydiag_fault_instruction_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_fault_instruction_tests COMMAND skydiag_fault_instruction_tests)

# ADR-0050: console command names from the game's own command table.
add_executable(skydiag_console_command_tests
  console_command_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/ConsoleCommand.cpp"
)
target_include_directories(skydiag_console_command_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_console_command_tests COMMAND skydiag_console_command_tests)

# ADR-0039: the exception the crashing thread was handling, found on its stack.
add_executable(skydiag_earlier_exception_tests
  earlier_exception_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/EarlierException.cpp"
)
target_include_directories(skydiag_earlier_exception_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_earlier_exception_tests COMMAND skydiag_earlier_exception_tests)

# ADR-0022: close-request classification and the forced-close window.
add_executable(skydiag_close_request_tests
  close_request_tests.cpp
)
target_include_directories(skydiag_close_request_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
add_test(NAME skydiag_close_request_tests COMMAND skydiag_close_request_tests)

add_executable(skydiag_rtti_decoder_tests
  rtti_decoder_tests.cpp
)
target_include_directories(skydiag_rtti_decoder_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
add_test(NAME skydiag_rtti_decoder_tests COMMAND skydiag_rtti_decoder_tests)

add_executable(skydiag_modal_dialog_wait_tests
  modal_dialog_wait_tests.cpp
  test_utf_stub.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/ModalDialogWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/AnalyzerInternalsWct.cpp"
)

target_include_directories(skydiag_modal_dialog_wait_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

target_link_libraries(skydiag_modal_dialog_wait_tests PRIVATE
  nlohmann_json::nlohmann_json
)

add_test(NAME skydiag_modal_dialog_wait_tests COMMAND skydiag_modal_dialog_wait_tests)

add_executable(skydiag_blackbox_loader_stall_tests
  blackbox_loader_stall_tests.cpp
)

add_test(NAME skydiag_blackbox_loader_stall_tests COMMAND skydiag_blackbox_loader_stall_tests)

add_executable(skydiag_stack_scan_weight_tests
  stack_scan_weight_tests.cpp
)

add_test(NAME skydiag_stack_scan_weight_tests COMMAND skydiag_stack_scan_weight_tests)
set_tests_properties(skydiag_stack_scan_weight_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_signature_database_tests
  signature_database_tests.cpp
)

add_test(NAME skydiag_signature_database_tests COMMAND skydiag_signature_database_tests)
set_tests_properties(skydiag_signature_database_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_address_resolver_tests
  address_resolver_tests.cpp
)

add_test(NAME skydiag_address_resolver_tests COMMAND skydiag_address_resolver_tests)
set_tests_properties(skydiag_address_resolver_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_crash_history_tests
  crash_history_tests.cpp
)

add_test(NAME skydiag_crash_history_tests COMMAND skydiag_crash_history_tests)
set_tests_properties(skydiag_crash_history_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_triage_fields_tests
  triage_fields_tests.cpp
)

add_test(NAME skydiag_triage_fields_tests COMMAND skydiag_triage_fields_tests)
set_tests_properties(skydiag_triage_fields_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_analysis_engine_runtime_tests
  analysis_engine_runtime_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/SignatureDatabase.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/AddressResolver.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashHistory.cpp"
)

if(WIN32)
  target_sources(skydiag_analysis_engine_runtime_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/Utf.cpp")
else()
  target_sources(skydiag_analysis_engine_runtime_tests PRIVATE test_utf_stub.cpp)
endif()

target_include_directories(skydiag_analysis_engine_runtime_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
target_link_libraries(skydiag_analysis_engine_runtime_tests PRIVATE
  nlohmann_json::nlohmann_json
)

add_test(NAME skydiag_analysis_engine_runtime_tests COMMAND skydiag_analysis_engine_runtime_tests)
set_tests_properties(skydiag_analysis_engine_runtime_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_crash_recapture_policy_tests
  crash_recapture_policy_tests.cpp
)

target_include_directories(skydiag_crash_recapture_policy_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

add_test(NAME skydiag_crash_recapture_policy_tests COMMAND skydiag_crash_recapture_policy_tests)

add_executable(skydiag_symbol_privacy_controls_tests
  symbol_privacy_controls_tests.cpp
)

add_test(NAME skydiag_symbol_privacy_controls_tests COMMAND skydiag_symbol_privacy_controls_tests)

add_executable(skydiag_crash_hook_mode_guard_tests
  crash_hook_mode_guard_tests.cpp
)

add_test(NAME skydiag_crash_hook_mode_guard_tests COMMAND skydiag_crash_hook_mode_guard_tests)

add_executable(skydiag_tier2_hybrid_config_tests
  tier2_hybrid_config_tests.cpp
)

add_test(NAME skydiag_tier2_hybrid_config_tests COMMAND skydiag_tier2_hybrid_config_tests)

add_executable(skydiag_incident_manifest_schema_tests
  incident_manifest_schema_tests.cpp
)

add_test(NAME skydiag_incident_manifest_schema_tests COMMAND skydiag_incident_manifest_schema_tests)

add_executable(skydiag_dump_tool_cli_args_tests
  dump_tool_cli_args_tests.cpp
)

target_include_directories(skydiag_dump_tool_cli_args_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)

add_test(NAME skydiag_dump_tool_cli_args_tests COMMAND skydiag_dump_tool_cli_args_tests)

add_executable(skydiag_dump_tool_headless_resolver_tests
  dump_tool_headless_resolver_tests.cpp
)

target_include_directories(skydiag_dump_tool_headless_resolver_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
)

add_test(NAME skydiag_dump_tool_headless_resolver_tests COMMAND skydiag_dump_tool_headless_resolver_tests)

add_executable(skydiag_headless_analysis_policy_tests
  headless_analysis_policy_tests.cpp
)

target_include_directories(skydiag_headless_analysis_policy_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)

add_test(NAME skydiag_headless_analysis_policy_tests COMMAND skydiag_headless_analysis_policy_tests)

add_test(
  NAME skydiag_bucket_quality_script_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/bucket_quality_script_tests.py"
)

# Build synthetic summaries from raw signal fixtures through the production
# CandidateConsensus implementation. The Python gate then scores those generated
# summaries with the same quality script used for reviewed incident corpora.
add_executable(skydiag_quality_corpus_runner
  quality_corpus_runner.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CandidateConsensus.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CandidateRows.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseCore.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseFiles.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/CrashLoggerParseObjects.cpp"
)

target_include_directories(skydiag_quality_corpus_runner PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)

target_link_libraries(skydiag_quality_corpus_runner PRIVATE
  nlohmann_json::nlohmann_json
)

add_test(
  NAME skydiag_quality_corpus_gate_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/quality_corpus_gate_tests.py"
    --runner "$<TARGET_FILE:skydiag_quality_corpus_runner>"
)

# Asserts the workflows still invoke clang-tidy, the fuzzers, and the Windows
# ctest run. Each of those was committed as configuration that nothing called.
add_test(
  NAME skydiag_ci_wiring_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/ci_wiring_tests.py"
)

add_test(
  NAME skydiag_packaging_includes_cli_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/packaging_includes_cli_tests.py"
)

add_test(
  NAME skydiag_release_zip_verifier_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/release_zip_verifier_tests.py"
)

add_test(
  NAME skydiag_share_text_fixture_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/share_text_fixture_tests.py"
)

add_test(
  NAME skydiag_candidate_rows_contract_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/candidate_rows_contract_tests.py"
    --runner "$<TARGET_FILE:skydiag_quality_corpus_runner>"
)
set_tests_properties(skydiag_candidate_rows_contract_tests skydiag_share_text_fixture_tests
  PROPERTIES RESOURCE_LOCK skydiag_share_text_harness)

add_test(
  NAME skydiag_game_function_names_generator_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/game_function_names_generator_tests.py"
)

add_test(
  NAME skydiag_accuracy_benchmark_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/accuracy_benchmark_tests.py"
)

add_test(
  NAME skydiag_compare_analyses_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/compare_analyses_tests.py"
)

add_test(
  NAME skydiag_analyzer_build_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/analyzer_build_tests.py"
)

add_test(
  NAME skydiag_winui_state_fixture_tests
  COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/winui_state_fixture_tests.py"
)


add_executable(skydiag_graphics_injection_rules_tests
  graphics_injection_rules_tests.cpp
)

add_test(NAME skydiag_graphics_injection_rules_tests COMMAND skydiag_graphics_injection_rules_tests)
set_tests_properties(skydiag_graphics_injection_rules_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_graphics_injection_diag_tests
  graphics_injection_diag_tests.cpp
)

add_test(NAME skydiag_graphics_injection_diag_tests COMMAND skydiag_graphics_injection_diag_tests)
set_tests_properties(skydiag_graphics_injection_diag_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_graphics_injection_integration_tests
  graphics_injection_integration_tests.cpp
)

add_test(NAME skydiag_graphics_injection_integration_tests COMMAND skydiag_graphics_injection_integration_tests)
set_tests_properties(skydiag_graphics_injection_integration_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_plugin_scanner_tests
  plugin_scanner_tests.cpp
)

add_test(NAME skydiag_plugin_scanner_tests COMMAND skydiag_plugin_scanner_tests)
set_tests_properties(skydiag_plugin_scanner_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_plugin_stream_tests
  plugin_stream_tests.cpp
)

add_test(NAME skydiag_plugin_stream_tests COMMAND skydiag_plugin_stream_tests)
set_tests_properties(skydiag_plugin_stream_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_plugin_rules_tests
  plugin_rules_tests.cpp
)

add_test(NAME skydiag_plugin_rules_tests COMMAND skydiag_plugin_rules_tests)
set_tests_properties(skydiag_plugin_rules_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

add_executable(skydiag_event_detail_guard_tests
  event_detail_guard_tests.cpp
)

add_test(NAME skydiag_event_detail_guard_tests COMMAND skydiag_event_detail_guard_tests)
set_tests_properties(skydiag_event_detail_guard_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

if(WIN32)
  add_test(
    NAME skydiag_windows_build_path_tests
    COMMAND "${Python3_EXECUTABLE}" -E "${CMAKE_CURRENT_SOURCE_DIR}/windows_build_path_tests.py"
  )

  add_executable(skydiag_minidump_fixture_writer
    minidump_fixture_writer.cpp
  )
  target_link_libraries(skydiag_minidump_fixture_writer PRIVATE Dbghelp)

  add_test(
    NAME skydiag_cli_input_contract_tests
    COMMAND "${Python3_EXECUTABLE}" -E -B "${CMAKE_CURRENT_SOURCE_DIR}/cli_input_contract_tests.py"
      "$<TARGET_FILE:SkyrimDiagDumpToolCli>" "$<TARGET_FILE:skydiag_minidump_fixture_writer>"
  )

  add_library(skydiag_helper_runtime_test_support STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/AddressLibraryFile.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/CrashCapture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/CrashEtwCapture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/CrashObjectMemory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/DisplayChangeHistory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/DisplayChangeWatcher.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/GpuDriverEvents.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/GpuMemory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/ModuleUnwindMemory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/DumpProfile.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/DumpToolLaunch.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/DumpWriter.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/EtwCapture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/ExceptionInHandler.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/FreezeCapture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HangCapture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HangCapture.Guards.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HangCapture.Execute.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HangObjectMemory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HangDetect.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HelperCommon.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HelperLog.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HelperMain.Loop.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HelperMain.Process.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HelperMain.Exit.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HelperMain.ExitDrain.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HelperMain.Startup.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/HookPageRecord.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/ManualCapture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/ManualCaptureKeyWatcher.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/IncidentManifest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/LoadStats.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/ModalDialogProbe.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/PendingCrashAnalysis.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/PendingCrashAnalysis.Decision.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/PendingCrashAnalysis.Execute.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/PluginScanner.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/PluginScanner.Mo2.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/PluginScanner.Process.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/ProcessAttach.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/ProcessUtil.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/PssSnapshot.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/QuitRequestWatcher.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/RetentionWorker.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/SaveLoadRecord.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/SkseLogParser.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/StackCodeMemory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/WctCapture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/WerExitEvent.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/WindowHeuristics.cpp"
  )

  target_include_directories(skydiag_helper_runtime_test_support
    PUBLIC
      "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
      "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src"
      "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
      "${CMAKE_CURRENT_SOURCE_DIR}"
  )

  target_link_libraries(skydiag_helper_runtime_test_support
    PUBLIC
      skydiag_shared
      nlohmann_json::nlohmann_json
      Advapi32
      Bcrypt
      User32
      Dbghelp
      Version
      Shell32
      Ole32
      Wevtapi
  )

  target_compile_definitions(skydiag_helper_runtime_test_support
    PUBLIC
      _UNICODE
      UNICODE
  )

  add_executable(skydiag_gpu_driver_events_tests
    gpu_driver_events_tests.cpp
  )
  target_link_libraries(skydiag_gpu_driver_events_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_gpu_driver_events_tests COMMAND skydiag_gpu_driver_events_tests)

  add_executable(skydiag_display_change_capture_tests display_change_capture_tests.cpp)
  target_include_directories(skydiag_display_change_capture_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src")
  target_link_libraries(skydiag_display_change_capture_tests PRIVATE skydiag_helper_runtime_test_support SkyrimDiagDumpToolCore)
  add_test(NAME skydiag_display_change_capture_tests COMMAND skydiag_display_change_capture_tests)
  set_tests_properties(skydiag_display_change_capture_tests PROPERTIES TIMEOUT 90)

  add_executable(skydiag_wer_exit_runtime_tests
    wer_exit_runtime_tests.cpp
  )
  target_link_libraries(skydiag_wer_exit_runtime_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_wer_exit_runtime_tests COMMAND skydiag_wer_exit_runtime_tests)

  add_executable(skydiag_exit_hint_regression_tests exit_hint_regression_tests.cpp)
  target_link_libraries(skydiag_exit_hint_regression_tests PRIVATE skydiag_helper_runtime_test_support)
  foreach(case IN ITEMS hang_dialog exit_hint_write_failure crash_hint_write_failure adaptive_loading
      adaptive_released_crash held_dump_threshold exit_code_three hint_text)
    add_test(NAME skydiag_exit_hint_${case} COMMAND skydiag_exit_hint_regression_tests ${case})
  endforeach()

  add_executable(skydiag_save_load_record_tests
    save_load_record_tests.cpp
  )
  target_link_libraries(skydiag_save_load_record_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_save_load_record_tests COMMAND skydiag_save_load_record_tests)

  add_executable(skydiag_helper_runtime_smoke_tests
    helper_runtime_smoke_tests.cpp
  )
  target_link_libraries(skydiag_helper_runtime_smoke_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_helper_runtime_smoke_tests COMMAND skydiag_helper_runtime_smoke_tests)
  # Bound the suite, including its heartbeat recovery waits. Six parallel local
  # runs take up to 71 s; CI took about 60 s before the busy-heap case.
  set_tests_properties(skydiag_helper_runtime_smoke_tests PROPERTIES TIMEOUT 180)

  add_executable(skydiag_helper_low_memory_capture_tests
    helper_low_memory_capture_tests.cpp
  )
  target_link_libraries(skydiag_helper_low_memory_capture_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_helper_low_memory_capture_tests COMMAND skydiag_helper_low_memory_capture_tests)

  add_executable(skydiag_helper_session_log_tests
    helper_session_log_tests.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/Config.cpp"
  )
  target_link_libraries(skydiag_helper_session_log_tests PRIVATE skydiag_helper_runtime_test_support)
  set_target_properties(skydiag_helper_session_log_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/helper_session_log_tests"
  )
  add_test(NAME skydiag_helper_session_log_tests COMMAND skydiag_helper_session_log_tests)
  add_test(NAME skydiag_helper_session_log_defaults COMMAND skydiag_helper_session_log_tests --defaults)

  # LoadConfig reads SkyrimDiagHelper.ini beside the running executable, so
  # this test runs from its own directory and writes its ini there.
  add_executable(skydiag_helper_config_runtime_tests
    helper_config_runtime_tests.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/Config.cpp"
  )
  target_include_directories(skydiag_helper_config_runtime_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
  )
  set_target_properties(skydiag_helper_config_runtime_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/helper_config_runtime_tests"
  )
  add_test(NAME skydiag_helper_config_runtime_tests COMMAND skydiag_helper_config_runtime_tests)

  add_executable(skydiag_helper_output_dir_fallback_tests
    helper_output_dir_fallback_tests.cpp
  )
  target_link_libraries(skydiag_helper_output_dir_fallback_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_helper_output_dir_fallback_tests COMMAND skydiag_helper_output_dir_fallback_tests)

  add_executable(skydiag_helper_false_positive_runtime_tests
    helper_false_positive_runtime_tests.cpp
  )
  target_include_directories(skydiag_helper_false_positive_runtime_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_helper_false_positive_runtime_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_helper_false_positive_runtime_tests COMMAND skydiag_helper_false_positive_runtime_tests)
  add_test(NAME skydiag_helper_second_fault_runtime_tests
    COMMAND skydiag_helper_false_positive_runtime_tests --second-fault)
  # Normally about 200 s. Match CI's --timeout 600 so a hung local run
  # without a command-line timeout cannot hold ctest for hours.
  set_tests_properties(skydiag_helper_second_fault_runtime_tests PROPERTIES TIMEOUT 600)
  add_test(NAME skydiag_helper_freeze_in_handler_runtime_tests
    COMMAND skydiag_helper_false_positive_runtime_tests --freeze-in-handler)
  set_tests_properties(skydiag_helper_freeze_in_handler_runtime_tests PROPERTIES TIMEOUT 300)

  add_executable(skydiag_crash_dump_diagnostics_tests crash_dump_diagnostics_tests.cpp)
  target_link_libraries(skydiag_crash_dump_diagnostics_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_crash_dump_diagnostics_tests COMMAND skydiag_crash_dump_diagnostics_tests)
  add_test(NAME skydiag_crash_dump_completeness_tests COMMAND skydiag_crash_dump_diagnostics_tests --check-completeness)

  add_executable(skydiag_helper_hang_runtime_tests
    helper_hang_runtime_tests.cpp
  )
  target_link_libraries(skydiag_helper_hang_runtime_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_helper_hang_runtime_tests COMMAND skydiag_helper_hang_runtime_tests)
  # Opens a MessageBox; a stuck one must fail the run, not hold the CI job.
  set_tests_properties(skydiag_helper_hang_runtime_tests PROPERTIES TIMEOUT 300)

  # The wait-chain capture of real child processes, one with 3,000 threads.
  add_executable(skydiag_wct_capture_tests wct_capture_tests.cpp)
  target_link_libraries(skydiag_wct_capture_tests PRIVATE skydiag_helper_runtime_test_support synchronization)
  add_test(NAME skydiag_wct_capture_tests COMMAND skydiag_wct_capture_tests)

  # Real MiniDumpWriteDump of the test process with crash contexts whose
  # registers point at unmapped memory (bad function-pointer calls).
  add_executable(skydiag_crash_dump_context_tests
    crash_dump_context_tests.cpp
  )
  target_link_libraries(skydiag_crash_dump_context_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_crash_dump_context_tests COMMAND skydiag_crash_dump_context_tests)

  # Real helper hang capture of a thread parked in MessageBoxW, analyzed by the
  # production analyzer: the modal-dialog path end to end.
  add_executable(skydiag_modal_dialog_hang_e2e_tests
    modal_dialog_hang_e2e_tests.cpp
  )
  target_include_directories(skydiag_modal_dialog_hang_e2e_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_modal_dialog_hang_e2e_tests PRIVATE
    skydiag_helper_runtime_test_support
    SkyrimDiagDumpToolCore
  )
  add_test(NAME skydiag_modal_dialog_hang_e2e_tests COMMAND skydiag_modal_dialog_hang_e2e_tests)
  # ADR-0011: the same capture analyzed as after a Windows update (no local
  # module file matches); the dump alone must carry the unwind data and names.
  add_test(NAME skydiag_modal_dialog_hang_e2e_dump_only_tests COMMAND skydiag_modal_dialog_hang_e2e_tests)
  set_tests_properties(skydiag_modal_dialog_hang_e2e_dump_only_tests PROPERTIES
    ENVIRONMENT "SKYDIAG_STACKWALK_IGNORE_LOCAL_IMAGES=1"
  )
  # Both runs open a MessageBox with the same title and close it by title; in
  # parallel (ctest -j) one would close the other's dialog.
  set_tests_properties(skydiag_modal_dialog_hang_e2e_tests skydiag_modal_dialog_hang_e2e_dump_only_tests PROPERTIES
    RESOURCE_LOCK skydiag_modal_dialog_window
    TIMEOUT 300
  )

  # ADR-0009: a real hang capture of a thread running code inside a graphics
  # driver that a plugin called. The test loads copies of the stand-in as
  # nvwgf2umx.dll and as the plugin.
  add_library(skydiag_fake_graphics_driver SHARED
    fake_graphics_driver_dll.cpp
  )
  add_executable(skydiag_graphics_driver_hang_e2e_tests
    graphics_driver_hang_e2e_tests.cpp
  )
  target_include_directories(skydiag_graphics_driver_hang_e2e_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_graphics_driver_hang_e2e_tests PRIVATE
    skydiag_helper_runtime_test_support
    SkyrimDiagDumpToolCore
  )
  add_dependencies(skydiag_graphics_driver_hang_e2e_tests skydiag_fake_graphics_driver)
  add_test(NAME skydiag_graphics_driver_hang_e2e_tests
    COMMAND skydiag_graphics_driver_hang_e2e_tests "$<TARGET_FILE:skydiag_fake_graphics_driver>")
  set_tests_properties(skydiag_graphics_driver_hang_e2e_tests PROPERTIES TIMEOUT 120)

  # ADR-0054: real hang captures of two threads that wait for each other's
  # lock. The program is called SkyrimAE.exe, a name the analyzer takes for the
  # game but local tools that look for a running SkyrimSE.exe do not. Copies of
  # the stand-in DLL are the mods on its threads.
  add_library(skydiag_fake_deadlock_mod SHARED
    fake_deadlock_mod_dll.cpp
  )
  add_executable(skydiag_deadlock_hang_e2e_tests
    deadlock_hang_e2e_tests.cpp
  )
  set_target_properties(skydiag_deadlock_hang_e2e_tests PROPERTIES
    OUTPUT_NAME SkyrimAE
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/deadlock_hang_e2e"
  )
  target_include_directories(skydiag_deadlock_hang_e2e_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_deadlock_hang_e2e_tests PRIVATE
    skydiag_helper_runtime_test_support
    SkyrimDiagDumpToolCore
  )
  add_dependencies(skydiag_deadlock_hang_e2e_tests skydiag_fake_deadlock_mod)
  add_test(NAME skydiag_deadlock_hang_e2e_tests
    COMMAND skydiag_deadlock_hang_e2e_tests "$<TARGET_FILE:skydiag_fake_deadlock_mod>")
  set_tests_properties(skydiag_deadlock_hang_e2e_tests PROPERTIES TIMEOUT 120)

  # ADR-0050: a crash inside a console command, below a mod that hooked the
  # console. The program is called SkyrimSE.exe and has a command table of its
  # own, the game's version, and an Address Library file it writes; copies of
  # the stand-in DLL are loaded as the mods. The .asm file has the function that
  # calls a command at the offset where the game does.
  enable_language(ASM_MASM)
  add_executable(skydiag_console_command_crash_e2e_tests
    console_command_crash_e2e_tests.cpp
    console_command_line_x64.asm
    console_command_crash_e2e.rc
  )
  set_target_properties(skydiag_console_command_crash_e2e_tests PROPERTIES
    OUTPUT_NAME SkyrimSE
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/console_command_crash_e2e"
  )
  # The address of a function must be the function, as in the game, and not the
  # jump to it that an incremental link puts in a table.
  target_link_options(skydiag_console_command_crash_e2e_tests PRIVATE /INCREMENTAL:NO)
  target_include_directories(skydiag_console_command_crash_e2e_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_console_command_crash_e2e_tests PRIVATE
    skydiag_helper_runtime_test_support
    SkyrimDiagDumpToolCore
  )
  add_dependencies(skydiag_console_command_crash_e2e_tests skydiag_fake_graphics_driver)
  add_test(NAME skydiag_console_command_crash_e2e_tests
    COMMAND skydiag_console_command_crash_e2e_tests "$<TARGET_FILE:skydiag_fake_graphics_driver>")

  # ADR-0010: the crash dump writer adds the objects the crash registers point
  # at, and the production analyzer reads their type, FormID and plugins back.
  add_executable(skydiag_crash_object_e2e_tests
    crash_object_e2e_tests.cpp
  )
  target_include_directories(skydiag_crash_object_e2e_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_crash_object_e2e_tests PRIVATE
    skydiag_helper_runtime_test_support
    SkyrimDiagDumpToolCore
    Dbghelp
  )
  add_test(NAME skydiag_crash_object_e2e_tests COMMAND skydiag_crash_object_e2e_tests)
  # ADR-0019, ADR-0023: the null_jump dumps analyzed with no matching local
  # module file, as a mod's DLL is after its update or outside the mod
  # manager's virtual folder; the dump alone must carry the code bytes before
  # the return address and the unwind data that the crash stack needs. Only
  # those tests: the whole file takes about two minutes this way.
  add_test(NAME skydiag_null_jump_e2e_dump_only_tests COMMAND skydiag_crash_object_e2e_tests null_jump)
  # It dumps its own process too (see the TIMEOUT 60 tests below); CI takes
  # 10 to 19 s, a six-way parallel local run up to 21 s.
  set_tests_properties(skydiag_null_jump_e2e_dump_only_tests PROPERTIES
    ENVIRONMENT "SKYDIAG_STACKWALK_IGNORE_LOCAL_IMAGES=1"
    TIMEOUT 120
  )

  # RAM/commit from the dump's own streams and VRAM from the helper's stream,
  # read back by the production analyzer.
  add_executable(skydiag_memory_snapshot_e2e_tests
    memory_snapshot_e2e_tests.cpp
  )
  target_include_directories(skydiag_memory_snapshot_e2e_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_memory_snapshot_e2e_tests PRIVATE
    skydiag_helper_runtime_test_support
    SkyrimDiagDumpToolCore
    d3d11
    dxgi
    Psapi
  )
  add_test(NAME skydiag_memory_snapshot_e2e_tests COMMAND skydiag_memory_snapshot_e2e_tests)

  # ScanPlugins against a throwaway MO2-style game folder: the base masters and
  # Skyrim.ccc plugins the game loads on its own must count as active.
  add_executable(skydiag_plugin_scanner_runtime_tests
    plugin_scanner_runtime_tests.cpp
  )
  target_link_libraries(skydiag_plugin_scanner_runtime_tests PRIVATE skydiag_helper_runtime_test_support)
  add_test(NAME skydiag_plugin_scanner_runtime_tests COMMAND skydiag_plugin_scanner_runtime_tests)

  # The plugin's real vectored handler against a stand-in CrashLogger.dll: an
  # assert breakpoint that CrashLogger reports must be recorded, not
  # CrashLogger's own probe fault. The stand-in lives in its own directory so
  # nothing named CrashLogger.dll sits next to the shipped binaries.
  add_library(skydiag_fake_crashlogger SHARED
    fake_crashlogger_dll.cpp
  )
  set_target_properties(skydiag_fake_crashlogger PROPERTIES
    OUTPUT_NAME CrashLogger
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test-fakes/crashlogger"
  )

  add_executable(skydiag_grass_cache_runtime_tests grass_cache_runtime_tests.cpp)
  target_link_libraries(skydiag_grass_cache_runtime_tests PRIVATE skydiag_helper_runtime_test_support)
  add_dependencies(skydiag_grass_cache_runtime_tests skydiag_fake_crashlogger)
  add_test(NAME skydiag_grass_cache_runtime_tests
    COMMAND skydiag_grass_cache_runtime_tests "$<TARGET_FILE:skydiag_fake_crashlogger>")
  set_tests_properties(skydiag_grass_cache_runtime_tests PROPERTIES TIMEOUT 30)

  # Also runs copies of itself that end on an unhandled exception, attached to
  # through the helper's ProcessAttach as the helper would.
  add_executable(skydiag_plugin_crash_handler_runtime_tests
    plugin_crash_handler_runtime_tests.cpp
    ../plugin/src/Blackbox.cpp
    ../plugin/src/CrashHandler.cpp
    ../plugin/src/SharedMemory.cpp
    ../helper/src/ProcessAttach.cpp
  )
  target_include_directories(skydiag_plugin_crash_handler_runtime_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../plugin/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
  )
  target_compile_definitions(skydiag_plugin_crash_handler_runtime_tests PRIVATE _UNICODE UNICODE)
  target_link_libraries(skydiag_plugin_crash_handler_runtime_tests PRIVATE skydiag_shared Psapi)
  add_dependencies(skydiag_plugin_crash_handler_runtime_tests skydiag_fake_crashlogger)
  add_test(
    NAME skydiag_plugin_crash_handler_runtime_tests
    COMMAND skydiag_plugin_crash_handler_runtime_tests $<TARGET_FILE:skydiag_fake_crashlogger>
  )
  add_test(NAME skydiag_plugin_second_fault_runtime_tests
    COMMAND skydiag_plugin_crash_handler_runtime_tests $<TARGET_FILE:skydiag_fake_crashlogger> --second-fault)

  add_executable(skydiag_plugin_crash_lifecycle_failure_tests
    plugin_crash_lifecycle_failure_tests.cpp
    ../plugin/src/Blackbox.cpp
    ../plugin/src/SharedMemory.cpp)
  target_include_directories(skydiag_plugin_crash_lifecycle_failure_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../plugin/include")
  target_compile_definitions(skydiag_plugin_crash_lifecycle_failure_tests PRIVATE _UNICODE UNICODE)
  target_link_libraries(skydiag_plugin_crash_lifecycle_failure_tests PRIVATE skydiag_shared Psapi)
  add_dependencies(skydiag_plugin_crash_lifecycle_failure_tests skydiag_fake_crashlogger)
  add_test(NAME skydiag_plugin_crash_lifecycle_failure_tests
    COMMAND skydiag_plugin_crash_lifecycle_failure_tests $<TARGET_FILE:skydiag_fake_crashlogger>)

  # Real helper hang capture of a thread parked three calls deep: the formal
  # stackwalk must unwind every caller instead of stopping or guessing.
  add_executable(skydiag_stackwalk_e2e_tests
    stackwalk_e2e_tests.cpp
  )
  target_include_directories(skydiag_stackwalk_e2e_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  )
  target_link_libraries(skydiag_stackwalk_e2e_tests PRIVATE
    skydiag_helper_runtime_test_support
    SkyrimDiagDumpToolCore
  )
  add_test(NAME skydiag_stackwalk_e2e_tests COMMAND skydiag_stackwalk_e2e_tests)

  # These tests dump their own process, so CTest needs a timeout if a dump
  # hangs. CI takes 0.3 to 6.3 s. Local maxima at six-way parallelism were
  # 1.8 to 8.9 s.
  set_tests_properties(
    skydiag_crash_dump_context_tests
    skydiag_crash_object_e2e_tests
    skydiag_console_command_crash_e2e_tests
    skydiag_stackwalk_e2e_tests
    skydiag_memory_snapshot_e2e_tests
    PROPERTIES TIMEOUT 60
  )
endif()

add_executable(skydiag_plugin_rules_logic_tests
  plugin_rules_logic_tests.cpp
  ../dump_tool/src/PluginRules.cpp
)

target_include_directories(skydiag_plugin_rules_logic_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
target_link_libraries(skydiag_plugin_rules_logic_tests PRIVATE
  nlohmann_json::nlohmann_json
)

add_test(NAME skydiag_plugin_rules_logic_tests COMMAND skydiag_plugin_rules_logic_tests)

add_executable(skydiag_next_action_tests
  next_action_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/NextAction.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/RecommendationClass.cpp"
)
target_include_directories(skydiag_next_action_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_next_action_tests COMMAND skydiag_next_action_tests)

# The viewer section of each recommendation (ADR-0018), and every [tag] the
# analyzer and its data files write is classified or known to stay in verify.
add_executable(skydiag_recommendation_class_tests
  recommendation_class_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/RecommendationClass.cpp"
)
target_include_directories(skydiag_recommendation_class_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_recommendation_class_tests COMMAND skydiag_recommendation_class_tests)
set_tests_properties(skydiag_recommendation_class_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)

# The quick answer block format (header-only, portable).
add_executable(skydiag_quick_answer_format_tests
  quick_answer_format_tests.cpp
)
target_include_directories(skydiag_quick_answer_format_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_quick_answer_format_tests COMMAND skydiag_quick_answer_format_tests)

add_executable(skydiag_skse_log_parser_tests
  skse_log_parser_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/src/SkseLogParser.cpp"
)
target_include_directories(skydiag_skse_log_parser_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../helper/include"
)
add_test(NAME skydiag_skse_log_parser_tests COMMAND skydiag_skse_log_parser_tests)

add_executable(skydiag_diagnostic_logging_guard_tests
  diagnostic_logging_guard_tests.cpp
)

add_test(NAME skydiag_diagnostic_logging_guard_tests COMMAND skydiag_diagnostic_logging_guard_tests)

# Mo2Index string-only function tests (cross-platform)
add_executable(skydiag_mo2_index_tests
  mo2_index_tests.cpp
  test_utf_stub.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/Mo2Index.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/BsaIndex.cpp"
)

target_include_directories(skydiag_mo2_index_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
target_link_libraries(skydiag_mo2_index_tests PRIVATE nlohmann_json::nlohmann_json)

add_test(NAME skydiag_mo2_index_tests COMMAND skydiag_mo2_index_tests)

# WCT JSON parsing tests (nlohmann_json is a required project dependency).
add_executable(skydiag_wct_parsing_tests
  wct_parsing_tests.cpp
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src/AnalyzerInternalsWct.cpp"
)

target_include_directories(skydiag_wct_parsing_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
target_link_libraries(skydiag_wct_parsing_tests PRIVATE
  nlohmann_json::nlohmann_json
)

add_test(NAME skydiag_wct_parsing_tests COMMAND skydiag_wct_parsing_tests)

# Freeze object threads (shared/SkyrimDiagHangObjectThreads.h, header-only, portable).
add_executable(skydiag_hang_object_threads_tests
  hang_object_threads_tests.cpp
)
target_include_directories(skydiag_hang_object_threads_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
target_link_libraries(skydiag_hang_object_threads_tests PRIVATE
  nlohmann_json::nlohmann_json
)
add_test(NAME skydiag_hang_object_threads_tests COMMAND skydiag_hang_object_threads_tests)

# Earlier sessions' logs (shared/SkyrimDiagSessionLogs.h, header-only, portable).
add_executable(skydiag_session_logs_tests
  session_logs_tests.cpp
)
target_include_directories(skydiag_session_logs_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../shared"
)
add_test(NAME skydiag_session_logs_tests COMMAND skydiag_session_logs_tests)

# ThreadNamesStream reader on hand-built minidump bytes (header-only, portable).
add_executable(skydiag_minidump_thread_names_tests
  minidump_thread_names_tests.cpp
)
target_include_directories(skydiag_minidump_thread_names_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
add_test(NAME skydiag_minidump_thread_names_tests COMMAND skydiag_minidump_thread_names_tests)

# E2E output snapshot / schema contract tests (nlohmann_json is required above).
add_executable(skydiag_output_snapshot_tests
  output_snapshot_tests.cpp
)

target_include_directories(skydiag_output_snapshot_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../dump_tool/src"
)
target_link_libraries(skydiag_output_snapshot_tests PRIVATE
  nlohmann_json::nlohmann_json
)

add_test(NAME skydiag_output_snapshot_tests COMMAND skydiag_output_snapshot_tests)
set_tests_properties(skydiag_output_snapshot_tests PROPERTIES
  ENVIRONMENT "SKYDIAG_PROJECT_ROOT=${CMAKE_SOURCE_DIR}"
)
