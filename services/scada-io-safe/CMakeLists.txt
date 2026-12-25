# scada-io-safe: scada-io's stop step (driver interface contract 13.4; #107,
# D-354): a thin main over libscada-io and libscada-driver. No install rule
# until slice 107-e2 (D-305, the install gate), as for scada-io: the
# install-layout test refuses it in the staged tree.
add_executable(scada-io-safe src/main.cpp)
target_link_libraries(scada-io-safe PRIVATE scada::io)
scada_target_defaults(scada-io-safe)
