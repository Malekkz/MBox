# scada-io: the local I/O process `io` (driver interface contract 13; #107):
# a thin main over libscada-io and libscada-driver. No install rule until
# slice 107-e2 (D-305, the install gate): no scada-io runs installed before
# its stop step is installed with it, and the install-layout test refuses
# any scada-io program, unit or drop-in. So the target is not made with
# scada_add_executable, which installs.
add_executable(scada-io src/main.cpp)
target_link_libraries(scada-io PRIVATE scada::io)
scada_target_defaults(scada-io)
