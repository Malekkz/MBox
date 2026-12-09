scada_add_fuzz_target(meta_fuzz
  SOURCES meta_fuzz.cpp
  DEPENDS scada::confstore)

scada_add_fuzz_target(apply_record_fuzz
  SOURCES apply_record_fuzz.cpp
  DEPENDS scada::confstore)

scada_add_fuzz_target(history_fuzz
  SOURCES history_fuzz.cpp
  DEPENDS scada::confstore)

scada_add_fuzz_target(lock_holder_fuzz
  SOURCES lock_holder_fuzz.cpp
  DEPENDS scada::confstore)

scada_add_fuzz_target(validator_fuzz
  SOURCES validator_fuzz.cpp
  DEPENDS scada::confstore)
