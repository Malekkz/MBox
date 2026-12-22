# Path names come from outside (an imported archive, reference 12.7): the
# classifier of stage 1 is fuzzed (CLAUDE.md, every parser of outside input).
scada_add_fuzz_target(path_class_fuzz
  SOURCES path_class_fuzz.cpp
  DEPENDS scada::conf)

# The YAML subset parser of stage 2. Its seed corpus holds the examples of the
# contract and every construct the subset refuses.
scada_add_fuzz_target(yaml_fuzz
  SOURCES yaml_fuzz.cpp
  DEPENDS scada::conf)

# Stage 3, the schema validator, over any parsed file. Its seeds are files of
# every type with a schema, valid and not.
scada_add_fuzz_target(schema_fuzz
  SOURCES schema_fuzz.cpp
  DEPENDS scada::conf)

# The scalar text forms and the typed reads, against a second writing of the
# grammar of contract 1.2. Its seeds are the edges of each form.
scada_add_fuzz_target(scalar_fuzz
  SOURCES scalar_fuzz.cpp
  DEPENDS scada::conf)

# `validate_tree` over a small tree written to a temporary directory: every
# stage together, the rules of stage 3 included. Its seeds are the trees of
# the conformance corpus, each file as its path, a line feed and its content,
# separated by NUL bytes.
scada_add_fuzz_target(tree_fuzz
  SOURCES tree_fuzz.cpp
  DEPENDS scada::conf)

# The expression grammar of section 5.6; its seeds are the cases of
# conformance test 11.
scada_add_fuzz_target(expression_fuzz
  SOURCES expression_fuzz.cpp
  DEPENDS scada::conf)

# The expression parser against its copy from before #253 (D-296); its seeds
# are those of expression_fuzz. Delete it with ../reference when the grammar
# of 5.6 next changes.
scada_add_fuzz_target(expression_differential_fuzz
  SOURCES expression_differential_fuzz.cpp
  DEPENDS scada::conf scada::conf-expression-reference)

# The loader of the expanded file (contract 13.3): a driver reads it as
# outside input. Its seeds are expanded files of the corpus, cut and
# changed.
scada_add_fuzz_target(expanded_config_fuzz
  SOURCES expanded_config_fuzz.cpp
  DEPENDS scada::conf)
# expanded_compare.h: the comparison of the round trip.
target_include_directories(expanded_config_fuzz
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../tests")

# The reader of a check mode's standard output (contract 13.1): outside
# input from a protocol's driver. Its seeds are outputs of every form.
scada_add_fuzz_target(check_output_fuzz
  SOURCES check_output_fuzz.cpp
  DEPENDS scada::conf)

# Root's readers of the validation child (contract 13.1; D-205): its stream
# and tag-set-names.json, outside input from a child that may be taken
# over. Its seeds are whole streams, cut and changed, and names files.
scada_add_fuzz_target(validation_stream_fuzz
  SOURCES validation_stream_fuzz.cpp
  DEPENDS scada::conf)

# The name-pattern matcher against its copy from before #446 (D-326): the
# same answer and step count. Its seeds are the gate trees' pattern shapes
# and the edges of `*`, `?` and `.`. Delete it with
# ../reference/src/name_pattern_reference.cpp.
scada_add_fuzz_target(name_pattern_differential_fuzz
  SOURCES name_pattern_differential_fuzz.cpp
  DEPENDS scada::conf scada::conf-name-pattern-reference)
