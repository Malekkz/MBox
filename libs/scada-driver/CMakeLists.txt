# The directory of the compiled time zone files (TZif, RFC 9636) that
# device local times are converted with (decision D-130). The driver and
# its check mode read only this directory; TZDIR overrides it only for
# ZoneTable::build (D-185, 8a-3a). The default is the directory
# POSIX systems and the tz database's own install use; a target image must
# carry the zone files there or set this option.
set(SCADA_ZONEINFO_DIR "/usr/share/zoneinfo" CACHE PATH
  "Directory of the compiled time zone files")

scada_add_library(scada-driver
  SOURCES
    src/channel_engine.cpp
    src/channel_engine_identity.cpp
    src/channel_engine_carry.cpp
    src/compile.cpp
    src/compile_outputs.cpp
    src/carry.cpp
    src/reload.cpp
    src/reload_digest.cpp
    src/siphash.cpp
    src/compile_rules.cpp
    src/diagnostics.cpp
    src/driver.cpp
    src/event_limit.cpp
    src/event_log.cpp
    src/failure.cpp
    src/fd_io.cpp
    src/identity.cpp
    src/log_limit.cpp
    src/identity_run.cpp
    src/identity_setup.cpp
    src/identity_text.cpp
    src/pacing_warnings.cpp
    src/write_list_warnings.cpp
    src/plan.cpp
    src/point_rules.cpp
    src/raw_value.cpp
    src/sample_processing.cpp
    src/realtime_thread.cpp
    src/fail_safe.cpp
    src/fail_safe_budget.cpp
    src/helper_mailbox.cpp
    src/helper_thread.cpp
    src/scan_engine.cpp
    src/scan_engine_fail_safe.cpp
    src/scan_engine_helper.cpp
    src/channel_opener.cpp
    src/local_stop.cpp
    src/fail_safe_log.cpp
    src/channel_end.cpp
    src/kept_lines.cpp
    src/last_served.cpp
    src/running_config.cpp
    src/stop_step.cpp
    src/stop_step_process.cpp
  src/scan_engine_orders.cpp
    src/scan_runner.cpp
    src/scan_worker.cpp
    src/scheduler.cpp
    src/serial_transport.cpp
    src/active_watch.cpp
    src/stall_watch.cpp
    src/system_clock.cpp
    src/system_tags.cpp
    src/text_pattern.cpp
    src/pending_texts.cpp
    src/tag_host.cpp
    src/tag_writer.cpp
    src/tcp_transport.cpp
    src/tzif.cpp
    src/utf8.cpp
    src/worker.cpp
    src/write_conversion.cpp
    src/command_check.cpp
    src/selection.cpp
    src/selection_log.cpp
    src/write_outcome.cpp
    src/channel_engine_orders.cpp
    src/channel_engine_reads.cpp
    src/channel_engine_readback.cpp
    src/command_core.cpp
    src/command_thread.cpp
    src/command_link.cpp
    src/zone_file.cpp
    src/zone_table.cpp
    src/check.cpp
    src/load.cpp
    src/loader_thread.cpp
    src/start_wait.cpp
  DEPENDS scada::common scada::conf scada::confstore scada::service scada::tag)

# A worker thread's stack (driver interface contract 2.4): 256 KiB, more
# under the sanitizers, whose instrumentation needs it.
if(SCADA_SANITIZER STREQUAL "")
  set(SCADA_DRIVER_WORKER_STACK_BYTES 262144)
else()
  set(SCADA_DRIVER_WORKER_STACK_BYTES 8388608)
endif()

target_compile_definitions(libscada-driver PRIVATE
  "SCADA_ZONEINFO_DIR=\"${SCADA_ZONEINFO_DIR}\""
  "SCADA_DRIVER_WORKER_STACK_BYTES=${SCADA_DRIVER_WORKER_STACK_BYTES}")
# For the test that reads a thread's stack (D-335).
set_property(TARGET libscada-driver PROPERTY
  SCADA_DRIVER_WORKER_STACK_BYTES ${SCADA_DRIVER_WORKER_STACK_BYTES})

# Scaling and value conversion give the same bits on both architectures only
# without floating-point contraction (decision D-98): GCC contracts a
# multiply and an add into one fused instruction in C++ wherever the target
# has one (ARM64), whatever the language standard.
target_compile_options(libscada-driver PRIVATE -ffp-contract=off)

if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
