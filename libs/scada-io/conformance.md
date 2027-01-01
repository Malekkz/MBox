# Conformance index of `scada-io`

Each test of driver interface section 15 (DI 15), with the tests that run it
for `scada-io`, the local I/O driver, with its simulator backend, as of the
index's date (2026-12-27; #107, acceptance box 1). DI 15 asks each phase 2
driver to pass the tests against its simulator. A test that does not depend
on the backend is run by the framework with its test protocol or test HAL,
and its row here points to `libs/scada-driver/conformance.md` (#104). A test
of a protocol's requests on a wire (block merging, gateways, framing) has no
counterpart in local I/O, which sends no requests, and points to the Modbus
driver's issues (#105, #106). Keep it current: a pull request that adds or
removes a `scada-io` conformance test updates its row.
`scada-io-conformance-index` (a unit CTest test) checks the rows against
DI 15 and the sources with the framework's checker
(`libs/scada-driver/tests/conformance_index_check.cmake`): it fails on a test
of DI 15 without a row, a row for a test DI 15 does not have, two rows for
one test, an unknown status, or a named test that does not exist.

Status, as in the framework's index:

- **covered**: every clause of the DI text has a `scada-io` test.
- **partial**: the row names the clauses that have none.
- **elsewhere**: another issue, slice or phase owns the test.

Unit tests are in `libs/scada-io/tests` (`scada-io-unit-test`). Process
tests are the `Io*` suites of `scada-driver-scan-integration-test` in
`tests/integration` (one CTest test per suite), which run `scada-io`
against `scada-tagd` and the simulator's shared state, set through
`scada-io-sim`. Both run on x86-64 and ARM64 in the pipeline's
`build and test` and `release build and test` jobs.

The `gpio` backend's process tests (`IoGpioSim.*`, `IoGpioSimOutputs.*`,
`IoGpioSimReplace.*` and `IoGpioSimCrash.*`, against the kernel's gpio-sim, labels `root` and `board`)
are #107's box 2; its outputs' rows are named below (D-411), and the `iio`
backend's are 107-h; this index is the simulator's.

| DI | Status | Tests | Gaps and notes |
|----|--------|-------|----------------|
| 1 | elsewhere | | The thread check is the framework's test protocol's (#104). |
| 2 | elsewhere | | The stall watch is the framework's (#104). On `scada-io`, a call on a helper within its bound is not a stall: `IoCounters.AFourSecondCallOnAHelperIsNotAStall` (D-359). |
| 3 | covered | `IoCountedProcess.TheScanThreadAllocatesNothingIn10000Cycles`, `.TheCaptureNamesAFaultOfTheScanThread`; `IoCountedCommands.TheScanThreadAllocatesNothingWithRequestsFlowing`; `IoCountedOutputs.TheScanThreadAllocatesNothingWhileItWrites`; `GpioAllocation.*` | The scan thread of `scada-io` with the simulator over 10,000 cycles: reads, a HAL read error, requests and writes (D-312, D-335, D-355). The `gpio` backend's read path on the fake kernel. |
| 4 | partial | `IoProcess.AReadErrorMakesTheInputsBadUntilTheCallsAnswerAgain`, `.AHalErrorDemotesTheDeviceUntilTheCallsAnswerAgain` | A failed HAL read makes the inputs BAD with COMM_FAIL and demotes the device until the calls answer. A local backend gives a value or a failed call; the other outcomes of 5.2 are the framework's (#104). |
| 5 | elsewhere | | No bytes on a wire: a line is one bit and a simulator channel one number. The processing half of the golden vectors is the framework's (#104). |
| 6 | elsewhere | | Sample processing (#104). |
| 7 | elsewhere | | Sample processing (#104). |
| 8 | elsewhere | | Companions in the framework's plan (#104). |
| 9 | elsewhere | | The scheduler (#104). |
| 10 | elsewhere | | Block merging of a protocol's requests (#105, #106); local I/O sends none. |
| 11 | elsewhere | | A protocol's refused merged request (#105, #106). |
| 12 | elsewhere | | Pacing of a protocol's requests (#105, #106). |
| 13 | elsewhere | | A protocol's keep-alive (#105, #106). |
| 14 | elsewhere | | Clear-on-read ranges of a protocol (#105, #106). |
| 15 | partial | `IoProcess.AHalErrorDemotesTheDeviceUntilTheCallsAnswerAgain` | A failed HAL call demotes the device until the calls answer again (D-344). `demote_after`, probes and back-off are the framework's (#104). |
| 16 | partial | `IoProcess.AReadErrorMakesTheInputsBadUntilTheCallsAnswerAgain`; `GpioBackend.AChipUnpluggedIsGoneThenFoundAgainByItsLabel` | A failed read makes every point of the channel BAD with COMM_FAIL. A channel whose device is gone (GONE, #525) is reopened as ABSENT: on the fake kernel here, on gpio-sim in box 2. The connection's back-off is the framework's (#104). |
| 17 | elsewhere | | `max_age` (#104). |
| 18 | elsewhere | | The identity check (#104); a local device has no identity. |
| 19 | elsewhere | | A protocol's gateway (#105, #106). |
| 20 | elsewhere | | A restart indication (#104); a local device has none. |
| 21 | partial | `IoCommands.WhatIsDisabledAnswersConfigMismatch`; `IoOutputCommands.AnAutoOrderUnderLocalControlIsRefused`, `.APanelGoneLocalAfterQueueingRefusesTheOrder`, `.AWriteToADemotedDeviceIsRefused`, `.TheModeDecidesWhoMayWrite` | The checks a local output meets: a disabled device or channel, local control, a demoted device, the mode. Every other check of 8.2 is the framework's (#104). |
| 22 | partial | `IoOutputCommands.ASelectionGuardsItsOperate`, `.ASelectionLivesThroughAnIdenticalReload`, `.TheModeDecidesWhoMayWrite` | A selection guards its OPERATE, lives through an identical reload, and the mode decides who may write. Every rule of 8.6 is the framework's (#104). |
| 23 | elsewhere | | Expiry in the worker's queue (#104). |
| 24 | elsewhere | | A write that times out on a connection (#105, #106); a local write is a HAL call with a bound. |
| 25 | elsewhere | | No retry of a write (#104); a refused local write is a device fault, `IoOutputCommands.ARefusedWriteIsADeviceFault`. |
| 26 | elsewhere | | A whole-word command on a register (#105, #106). |
| 27 | elsewhere | | Rate limits (#104). |
| 28 | elsewhere | | A request taken by a killed driver (#104). |
| 29 | covered | `IoTracedProcess.TheScanThreadMakesOnlyTheCallsOf13_3`; `IoTracedCommands.OrdersAddOneWakeForEachCycleThatAnswered`; `IoTracedOutputs.WritesAddOnlyTheWakeOfTheirAnswers`; `IoGpioSimOutputs.TheScanThreadReadsAndWritesLinesOnly` | The scan thread's system calls over polls, a HAL read error, a live re-time and a generation change, with orders and with writes (D-329, D-331, D-335, D-355). |
| 30 | partial | `IoOutputChange.AKeptOutputIsNotMovedWhateverItsAtStart`, `.ARemovedOutputEndsOnce`, `.AnOutputDisabledByAGenerationChangeEndsOnce`, `.AnUnreadableVersionEndsEveryOutput`, `.PastTheLimitAKeptOutputGoesSafeAndStaysSafe`; `IoOutputHeldChange.ACommandThreadLateToTheStopIsJoinedBeforeTheEnds`, `.AVersionNotReadInTimeEndsEveryOutput`; `IoGpioSimOutputs.AGenerationChangeDoesNotTouchAKeptLine` | The outputs at a generation change (D-355). A request queued, taken and not started, or in flight at the change is the framework's (#104). |
| 31 | partial | `IoProcess.ThePeriodComesFromTheFileAndIsRetimedLive`, `.AFileWithoutAPeriodAtAReloadLeavesTheScanRunning`, `.ADebouncedInputKeepsItsDurationAcrossALiveRetime`; `IoCommands.ALiveReloadKeepsTakingRequests`; `IoOutputs.AChangedReloadEndsTheOutputOnceAndServesItAgain`, `.ADeviceDisabledLiveEndsItsOutputAndIsNotDrivenAgain`; `IoStopStep.ALiveReloadAppliesOnlyOnceItIsRecorded`; `IoGpioSimOutputs.AReloadDoesNotTouchAKeptLine`, `.TwoChannelsSwapTheirLinesWithoutAFallback`; `IoGpioSimReplace.AReloadEndsTheOldLineBeforeItRequestsItAgain`, `.LinesThatChangeChannelsAreGivenUpBeforeTheyAreTaken` | An identical reload, a period-only re-time, a changed output and a device disabled live. The general live swap of local channels and the rows of section 12 it serves are 107-d2 (#107); the planner rows are the framework's (#104). |
| 32 | covered | `IoDescribe.*`; `IoCheckMode.*`; `IoCorpus.EveryPinnedIoFileCompilesAndBothViewsOfEachOutputAgree` | The `io` compile refuses each error of annex B with its CS code, file and line, also in `scada-io --check` (D-358). |
| 33 | covered | `fuzz:io_describe_fuzz`, `fuzz:io_sim_command_fuzz`, `fuzz:io_sim_header_fuzz` | The `io` compile and the simulator's command and header; local I/O has no frames. |
| 34 | covered | `IoCounters.TheSystemTagsReadGoodWhileRunning`, `.TheCountersMoveWhileRunning`; `IoProcess.TheStopLeavesTheChannelNotConnectedAndTheLastCounts`; `IoOutputCommands.WritesAreCountedInTheSystemTags` | The channel's and devices' system tags and their counters (D-344). |
| 35 | elsewhere | | A protocol's gateway (#105, #106). |
| 36 | elsewhere | | A connection closed after a write time-out (#105, #106). |
| 37 | partial | `IoControlLost.AKilledControlSendsAnAutoOutputSafeAndManualTakesOver`, `.AStoredAutoWithItsOwnerDownGoesSafeToo`, `.AManualOutputIsLeftAlone`, `.AControlNeverUpIsLostOnceTheGraceHasPassed`, `.ARefusedSafeWriteIsRepeatedAndThenFailed`, `.ANewGenerationWithoutControlIsLostOnceItsGraceHasPassed`, `.ANewGenerationsControlSeenUpWithinTheGraceEndsIt`; `IoOutputHeldChange.TheGraceRunsFromTheAttach`; `IoGpioSimOutputs.ControlLostTakesTheLineToItsSafeLevel` | With a process `control` killed and no audit consumer (D-355): AUTO, its owner gone too, MANUAL, never up past the grace, a refused write repeated to FAILED; in a new generation in which `scada-io` attaches before `scada-control`, the grace runs from the change and a control seen up within it ends it (107-d2e, PR 646). The remote half is phase 5. |
| 38 | covered | `IoOutputs.AStopWritesTheSafeStateBeforeTheLinesAreReleased`; `IoStopStep.*`; `IoOutputCommands.AtStartSafeDrivesTheLineAndHoldLeavesIt`, `.AFailedSafeWriteAtAnEndReleasesTheLines`, `.ARefusedSafeWriteLeavesTimeForACleanStop`; `IoOutputs.AStopWritesTheReleaseValueOfAReleaseOutput`, `.AfterAKillTheStopStepWritesTheReleaseValue`; `IoGpioSimOutputs.AStopWritesTheLineBeforeItIsReleased`, `.AStopWritesTheReleaseValueBeforeTheLineIsReleased`, `.AHeldLineIsConfiguredOnceAndLeftAtItsLevel`, `.AnActiveLowLineIsRequestedAtItsSafeLevel`; `IoGpioSimCrash.*` | `on_shutdown` `safe` and `hold` at an orderly stop and through the stop step after a kill, with the configuration that ran; `at_start` `hold` and `safe` (D-354, D-355). `on_shutdown: release` the same way, its release value written and not its safe state. |
| 39 | partial | `IoCommands.AReadNowIsAnsweredAfterTheScansNextRead`, `.AReadNowOfAFailedReadTimesOut` | A `READ_NOW` is answered after the scan's next read, and times out on a failed read. Its recovery of a demoted device and the probe limit are the framework's (#104). |
| 40 | elsewhere | | `keep_last` (#104). |
| 41 | elsewhere | | An order queued across a reconnect (#104). |
| 42 | elsewhere | | `rtu_over_tcp` framing (#106). |
| 43 | elsewhere | | A command before the identity check (#104); a local device has none. |
| 44 | elsewhere | | Phase 5. |
| 45 | elsewhere | | Phase 5. |
| 46 | elsewhere | | A gateway's answer to a write (#105, #106). |
