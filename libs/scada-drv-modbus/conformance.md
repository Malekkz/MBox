# Conformance index of `libscada-drv-modbus`

Each test of driver interface section 15 (DI 15), with the tests that run it
for the Modbus TCP driver against `scada-modbus-sim`, as of the index's date
(2026-12-13; issue #105, slices e-2a-1, e-2a-2a and f-3a). DI 15 asks each phase 2 driver to
pass the tests against its simulator; a test that does not depend on the
protocol is run by the framework with its test protocol, and its row here
points to `libs/scada-driver/conformance.md` (#104). Keep it current: a pull
request that adds or removes a Modbus conformance test updates its row.
`scada-drv-modbus-conformance-index` (a unit CTest test) checks the rows
against DI 15 and the sources with the framework's checker
(`libs/scada-driver/tests/conformance_index_check.cmake`): it fails on a
test of DI 15 without a row, a row for a test DI 15 does not have, two rows
for one test, an unknown status, or a named test that does not exist.

Status, as in the framework's index:

- **covered**: every clause of the DI text has a Modbus test.
- **partial**: the row names the clauses that have none.
- **elsewhere**: another issue, slice or phase owns the test.

Unit tests are in `libs/scada-drv-modbus/tests`. Process tests are the
suites `ModbusConformance`, `ModbusScheduling` and `ModbusProcess` of
`scada-drv-modbus-process-integration-test` in `tests/integration` (one
CTest test per suite), which run `scada-drv-modbus` against `scada-tagd`
and `scada-modbus-sim`, driven through the simulator's control socket.

Modbus writes are on the wire from #105's slice f-2 (D-257); the write
tests on the wire are slice f-3's. Modbus RTU framing is #106's (D-244).

| DI | Status | Tests | Gaps and notes |
|----|--------|-------|----------------|
| 1 | elsewhere | | The thread check is the framework's test protocol's (#104). |
| 2 | elsewhere | | The stall watch is the framework's (#104). |
| 3 | covered | `ModbusEngineAllocation.TenThousandRoundsOfEveryAnswerAllocateNothing`, `.TheCounterSeesAnAllocation`; `ModbusAlloc.ConfigureAndPlanOfTheLargestDeviceTakeNoLargeHeapBlock` | A channel engine running the Modbus protocol on a thread of its own allocates nothing over 10,000 rounds (`operator new`, the C library's allocator and every mapping counted, D-236, D-240), through every answer a read can get: values of registers and bits, exceptions 01, 02 (a merged read split), 03, 04, 06, 08, 0A and 0B, a broken frame, a short answer, another transaction id, silence (time-outs, demotion, probes) and a closed connection, with READ_NOW orders; each answer given more than 100 times. With an allocation added to `decode`, the test fails. Not under sanitizers. The engine's own paths, writes included, are #104's. |
| 4 | partial | `Decode.EachExceptionCodeIsTheDecodeResultOfAnnexA`; `ModbusConformance.IllegalFunctionAndIllegalValueAreAbsent`, `.ABusyAnswerNeverDemotes`, `.AGatewayWithoutARouteDemotesThatUnitOnly`, `.ASilentUnitIsDemotedProbedAtItsBackOffAndRecovers`, `.AServerFailureIsInvalidWithoutCommFail`, `.AFullPeriodOfServerFailuresIsRefusing`, `.AnotherExceptionCodeIsInvalidAndCounted` | Each answer of annex A to its outcome: 01 and 03 `ABSENT`, 04 and the other codes `DEVICE_INVALID` (BAD, no COMM_FAIL; D-278), 04 marked a refusal of service and `REFUSING` after a full poll period, recovered through `INITIALISING` (DI 0.19, D-278 part 2), 06 no sample, 0A and 0B and a time-out `COMM_FAIL` that counts. On a write, each code's decode result (`DecodeWrite.EachExceptionCodeIsTheOutcomeOfAnnexA`); the outcomes on the wire are #105, slice f-3. The outcomes themselves are #104's. |
| 5 | covered | `Golden.TheBytesOfEveryModbusVectorDecodeToItsRawValue`; `Decode.RegisterValuesInEachOrder`, `.BitsFieldsAndBytesOfARegister`, `.CoilsAreBitsLeastSignificantFirst`, `.PartsAreJoinedMostSignificantFirst` | The bytes half of the shared golden vectors (`libs/scada-driver/tests/golden/driver-vectors.txt`, D-243); the processing half is the framework's (#104). |
| 6 | elsewhere | | Sample processing (#104). |
| 7 | elsewhere | | Sample processing (#104). The Modbus time types are `Decode.AnEpochInItsResolution` and the tests after it. |
| 8 | elsewhere | | Companions in the framework's plan (#104); a Modbus value of several registers is atomic (`Parts.PartsThatOneRequestCannotReadAreCF650`). |
| 9 | elsewhere | | The scheduler (#104). |
| 10 | covered | `ModbusScheduling.AdjacentRegistersAreOneRequestOnTheWire`, `.NoReadAndExclusiveRangesAreHonouredOnTheWire`, `.AnAtomicRangeIsNeverSplitOnTheWire`; `Plan.AdjacentRegistersAreOneRequestAndTablesAreNeverMerged`, `.AGapIsNotBridgedUnlessTheDeviceAnswersIt`, `.AnotherUnitIdOfAPointIsARequestOfItsOwn` | On the wire: eight adjacent registers in one request at every poll; a `no_read` range never read, even where a gap would be bridged; an `exclusive` range read alone; an `atomic` range never split, where at most two registers per request would split it otherwise (without the range the test fails: the simulator refuses the split with 03). `side_effect` is test 14's row; a range larger than a request is refused (`Configure.AnAtomicRangeLargerThanARequestIsCF650`). |
| 11 | covered | `ModbusConformance.AnIllegalAddressSplitsAMergedReadOnce`; `Decode.EachExceptionCodeIsTheDecodeResultOfAnnexA` (02 is `SPLIT`) | The merged read of three registers is sent once; the device's missing register is `ABSENT`. |
| 12 | partial | `ModbusScheduling.NoTwoRequestsToADeviceAreCloserThanItsInterval`, `ModbusGateway.OneDeadUnitIsDemotedAloneWithNoReconnect` | A device's `min_request_interval` between every two requests on the wire (the simulator's times, 10 ms allowed for delivery jitter). With a dead unit on the channel, each live device gets at least half its polls over 20 periods (D-281's rate bound). Not yet: write spacing (#105, slice f). |
| 13 | covered | `ModbusScheduling.AnIdleDeviceGetsAKeepAliveOutsideItsSideEffectRange` | Polled every 10 s with `keepalive: 1s`: the requests between the polls never read the `side_effect` range. |
| 14 | covered | `ModbusScheduling.ALostSideEffectReadIsNeverReadAgainOnItsConnection`, `.AnIdleDeviceGetsAKeepAliveOutsideItsSideEffectRange`, `.ASideEffectRangeIsReadOncePerPollAndNeverByAProbe`; `ModbusConformance.AReadNowProbesADemotedDeviceOnceIn10Seconds`; `Plan.AnIdentityPointIsNeverReadWithASideEffect` | Read once per poll: no two reads of the range closer than half the poll period, which a second read in one poll would be (D-281). Never retried: a lost read closes the connection with no second read on it (7.3). Never read by the keep-alive, by the probes of a demoted device or by the first request after it answers again; a `READ_NOW` of a point in the range is refused `NOT_SUPPORTED`. The identity check reads identity points only, which the framework's plan never puts in a side-effect read. |
| 15 | covered | `ModbusConformance.ASilentUnitIsDemotedProbedAtItsBackOffAndRecovers`, `.TimeOutsWithinTheStartupGraceDoNotCount`, `.DevicesSharingAUnitIdShareTheirFailureCount` | Demotion after `demote_after`, probes at least `backoff` apart, recovery, and `startup_grace`. Two devices on one unit id are both demoted after `demote_after` time-outs between them: the time-outs they counted equal the requests the simulator saw, 2, not 4. |
| 16 | covered | `ModbusConformance.ALostConnectionFailsEveryDeviceAndARefusedOneIsConnecting`, `.TheReconnectBackOffResetsOnlyAfterAnAnswer` | A lost connection, then refused connections (`CONNECTING`, COMM_FAIL, `refused_connects`), then a reconnect. Connections that never answer keep growing the back-off (a gap of at least 1.6 s by the seventh); once one has answered, a close is followed by a connection within 2.5 s against a `max` of 5 s (D-281's reset bound). |
| 17 | elsewhere | | `max_age` (#104). |
| 18 | elsewhere | | The identity check (#104); a Modbus identity point is an ordinary point. |
| 19 | covered | `ModbusConformance.AGatewayWithoutARouteDemotesThatUnitOnly`, `.ABusyAnswerNeverDemotes`, `.ASentinelOnlyAnswerNeverDemotes`, `.CachedValuesWithAHealthRuleAreCommFail` | Exceptions 0A and 0B demote that unit only and keep the connection; busy never demotes. A device whose every value is its invalid marker is BAD without COMM_FAIL, its sentinels counted, and stays RUNNING. A health rule with `comm_fail: true` whose status register says the device is lost makes its point BAD with COMM_FAIL, keeping the cached value, while the device, which answers, stays RUNNING. |
| 20 | partial | `ModbusConformance.AnUptimeThatGoesBackIsARestart` | An uptime register that goes back after the simulator's `restart` is a restart: counted (`restarts`) and logged (`driver-device-restart`), and the device reads again, RUNNING. Not yet with Modbus: the new identity check and the end of selections, which are the engine's tests (#104); selections need Modbus writes (#105, slice f). |
| 21 | elsewhere | `ModbusProcess.ASelectAndOperateOfAModbusOutputIsWrittenOnTheWire` shows a SELECT and OPERATE written once; `ModbusProcess.AnOutputHeldByR22IsRefusedAndNothingIsWritten` shows check 3's R-22 refusal with nothing written | The other checks of 8.2 with Modbus writes are #105, slice f-3b. |
| 22 | elsewhere | | Selections with Modbus writes: #105, slice f. |
| 23 | elsewhere | | Expiry with Modbus writes: #105, slice f. |
| 24 | partial | `ModbusWrites.AWriteThatTimesOutIsResetAnsweredNoResponseAndNotResent` | The simulator never answers a write: after `write_timeout` the driver resets the connection (the simulator reads a reset, not an orderly close; logged `partial frame`, a write that may still arrive), the result is TIMEOUT `NO_RESPONSE`, the connection is reopened and read on, and the write was sent once. That the reset comes before the result is posted is the framework's test (`Commands.AWriteThatTimesOutIsResetBeforeItsResultAndNotSentAgain`). A frame the device's stack has acknowledged can still be executed late, which loopback does not show (as in the framework's row). |
| 25 | partial | `ModbusWrites.AConnectionLostDuringAWriteIsNoResponseAndNotResent`, `.AWriteThatTimesOutIsResetAnsweredNoResponseAndNotResent`, `.AGatewaysAnswerToAWriteIsSentOnceAndKeepsTheConnection` | A write is sent once whether it times out, its connection is lost (the simulator's `close` on function 6) or the device answers an exception; nothing is sent after the reconnect. A write refused before any byte left (`COMM_FAIL`) is the framework's test (`EngineOrders.ASendThatFailsIsCommFailWithNothingSent`): a socket's send of a 12-byte frame does not fail on loopback. |
| 26 | elsewhere | | A whole-word command: #105, slice f. |
| 27 | elsewhere | | Rate limits with Modbus writes: #105, slice f. |
| 28 | elsewhere | | A request taken by a killed driver: #105, slice f. |
| 29 | elsewhere | | The scan thread's trace (#104, #107). |
| 30 | partial | `ModbusProcess.AGenerationChangeOfTwoChannelsRunsTheNewGeneration` | The driver changes generation and reads again under the new version. The requests queued, taken and in flight across the change need Modbus writes (#105, slice f). |
| 31 | elsewhere | | The reload rows of section 12 (#104). |
| 32 | covered | `Configure.*`, `Types.*`, `Parts.*`, `Strings.*`, `DoublePoint.*`, `Writes.*` | Each refusal with its CS code, file and line; `Corpus.EveryPinnedModbusFileCompiles` compiles the corpus's Modbus files. |
| 33 | partial | `fuzz:frame_fuzz`, `fuzz:decode_fuzz`, `fuzz:configure_fuzz` | Modbus TCP's `frame_state`, `decode` and `configure`, of reads and of writes (functions 5, 6, 15 and 16). Modbus RTU's are #106's; the expanded file's loader is #104's. |
| 34 | elsewhere | | The system tags (#104). |
| 35 | covered | `ModbusGateway.OneDeadUnitIsDemotedAloneWithNoReconnect`, `.ASilentGatewayIsReconnected` (each for N = 5 and N = 20, the instantiation OfFiveAndTwenty); `ModbusConformance.AGatewayWithoutARouteDemotesThatUnitOnly` | One silent unit of N is demoted by its own count; every other unit stays GOOD and RUNNING and is read again after the demotion, with no connection closed. A silent gateway is reconnected. That the close comes once the run covers every live unit is shown by the two tests together (no close with one unit silent, a close with every unit silent); no single test checks the moment of the close. Every live unit keeps its period: at least half its polls over 20 periods, by the simulator's times (D-281's rate bound). A "no route" answer is test 19's row. |
| 36 | covered | `ModbusWrites.AWriteThatTimesOutIsResetAnsweredNoResponseAndNotResent` | After the reset and reconnect, d2 on the same connection, which has an identity check, keeps its value, state and identity: among every change the driver stored from the fault to the reconnect's reads, d2.p was never anything but GOOD (never COMM_FAIL) and `sys.dev.d2.state` never anything but `RUNNING`; it counted no error or time-out; and the simulator saw no identity read of it on the new connection. Its epoch, which these follow from, is the framework's `EngineOrders.AWriteTimeOutsReconnectKeepsTheOtherDevices`. |
| 37 | elsewhere | | Fail-safe of `scada-io` (#104, #287); the remote half is phase 5. |
| 38 | elsewhere | | Local outputs of `scada-io` (#104, #287). |
| 39 | covered | `ModbusConformance.AReadNowProbesADemotedDeviceOnceIn10Seconds` | On a demoted device whose back-off is 60 s, a `READ_NOW` is a probe: unanswered, TIMEOUT; a second within 10 s, REJECTED `BUSY`; after 10 s by the simulator's clock, with the device answering again, OK and the device RUNNING, well before its back-off. A point in a `side_effect` range is refused `NOT_SUPPORTED`. |
| 40 | elsewhere | | `keep_last` (#104). |
| 41 | covered | `ModbusWrites.AnOrderQueuedAcrossAReconnectIsWrittenOnceAfterIt`, `.AnOrderQueuedWhileNoReconnectComesIsCommFail` | d2's order is posted once d1's write is on the wire; it is written once, on the new connection, and answered OK. With new connections refused, it is REJECTED `COMM_FAIL` at its expiry with nothing sent. |
| 42 | elsewhere | | `rtu_over_tcp` framing (#106). |
| 43 | elsewhere | | A command before the identity check: #105, slice f. |
| 44 | elsewhere | | Phase 5. |
| 45 | elsewhere | | Phase 5. |
| 46 | covered | `ModbusWrites.AGatewaysAnswerToAWriteIsSentOnceAndKeepsTheConnection` | Exception 0B (target silent) to a write is TIMEOUT `NO_RESPONSE`, 0A (no path) REJECTED `COMM_FAIL` (annex A); each write sent once, and the connection neither closed nor reopened. |
