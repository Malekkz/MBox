# Conformance index of `libscada-driver`

Each test of driver interface section 15 (DI 15), with the tests that run it
for `libscada-driver` and its test protocol, as of the index's date
(2026-12-07; D-231, D-235, D-236, D-252). Keep it current: a pull request that adds or
removes a conformance test updates its row. `scada-driver-conformance-index`
(a unit CTest test) checks the rows against DI 15 and the sources.

Status:

- **covered**: every clause of the DI text has a test.
- **partial**: the row names the clauses that have none.
- **elsewhere**: another issue or phase owns the test.

The tag database's conformance tests have their own index,
`tests/conformance.md`, which `scada-conformance-index` checks. A test
named `Conformance<NN>...` belongs to that index, so the tests listed here
do not use the prefix.

Unit tests are in `libs/scada-driver/tests`. Process tests are suites of
`scada-driver-process-integration-test` in `tests/integration` (one CTest
test per suite).

| DI | Status | Tests | Gaps and notes |
|----|--------|-------|----------------|
| 1 | covered | Every process test: the test protocol's thread check (`drv_test_support.h`, `ThreadCheckedProtocol`) ends `scada-drv-test` with status 3 on a call from the wrong thread; the check fires: `ThreadCheck.AWorkersCallOnTheMainThreadEndsTheProcess`, `.AMainCallOnAnotherThreadEndsTheProcess`, `.ASecondWorkerThreadForOneDeviceEndsTheProcess`, with `.EachCallOnItsThreadGoesOn` as their control |  |
| 2 | covered | `DriverProcess.AStalledWorkerEndsTheProcessAtItsLimit`, `.AnIdleWorkerAndAConnectingOneDoNotStall`, `.ASpinningWorkerIsAStallToo`; `StallWatch.*`; `IdleWorker.AWorkerIdleForAMinuteDoesNotStall` | The stalled worker ends the process within the limit plus 1 s of the connection it hangs on; an idle worker waits 60 s between two polls (group 3 of `scada-drv-test`, D-236). |
| 3 | partial | `EngineAllocation.TheWritePathAllocatesNothingOnAnyOfItsEnds`, `.TheReadNowPathAllocatesNothing`, `.TheCountSeesTheCLibrarysAllocator` (`scada-driver-alloc-test`); `ScanAllocation.TenThousandCyclesWithTheirErrorsAllocateNothing`, `.TheCountSeesTheCLibrarysAllocatorAndAMapping` (`scada-driver-scan-alloc-test`) | The scan-thread half (#287, D-252): 10,000 cycles of the scan loop on a thread of its own, with HAL read errors, a run of them past `max_age` and the stop, on the test HAL; the full order queue among its errors comes with slice 287-b2 (orders). The protocol worker half: the engine steps on a thread of its own, as a worker's does, and `operator new`, `malloc`, `calloc` and `realloc` are counted (`.TheCountSeesTheCLibrarysAllocator`; D-236). Not counted: aligned `operator new`, `aligned_alloc`, `posix_memalign`, and allocations inside shared libraries. |
| 4 | covered | `SampleProcessing.*` (each outcome's quality and flags), `ChannelEngine.AnAbsentAnswerWritesThePointsAbsentNotCommFail`, `Failure.AnAnswerEmptiesTheCountAndBusyCountsNeitherWay`; `ChannelEngine.NoValueAndDeviceInvalidAnswersNeverDemote` | The test protocol answers every point `NO_VALUE` or `DEVICE_INVALID` on the simulator's faults (D-236). |
| 5 | partial | `GoldenVectors.EveryVectorOfTheSharedFile`, `GoldenSamples.*`, `GoldenWrite.*` | The framework's half. The raw bytes and word order on the wire come with each protocol (#105, #106). |
| 6 | covered | `SampleProcessing.SeveralSamplesAreProcessedOneByOneInOrder`; `ChannelEngine.SeveralSamplesOfOnePointInOneDeliveryAreWrittenInOrder`; `TagWriterTest.EverySampleOfAStringInOneDeliveryIsAChange`, `.AFullDeliveryMixingStringsKeepsEveryRepeat`, `.ARepeatAfterANonValueSampleKeepsTheOldText`; `PendingTexts.RandomStepsWriteEveryTextGiven`; `EngineTexts.ANoValueWriteBeforeAValueInOneDeliveryKeepsTheOldText` | A protocol that delivers three samples of one point in one answer: three writes of the point, in order (D-236). A numeric tag gets one change entry per change; a string tag too, since each repeat within a delivery gets its own pending write (D-237), each with its own text (D-238). |
| 7 | covered | `SampleProcessing.ValueIsGoodWithLocalTime`, `.LocalDeviceTimeInTheRepeatedAndSkippedHour`, `.DeviceTimeWithTrustUnknownIsTimeUncertain`, `.DeviceTimeOlderThanTheLastIsWrittenAsReceived` | |
| 8 | covered | `SampleProcessing.FailedCompanionMakesTheDependentBad`; `Plan.ACompanionThatDoesNotFitIsChainedBackToBack`, `.ASplitFormKeepsAValueWithItsCompanion`; `Scheduling.AChainOfCompanionsHasNoOtherPollToItsDeviceBetween`; the plan property test | |
| 9 | covered | `Scheduling.OrdersComeBeforeDuePolls`, `.DuePollGroupsGoByPriority`, `.AtEqualPriorityTheEarlierDueGoesFirst` | |
| 10 | covered | `Scheduling.AdjacentPointsSendThePlannedNumberOfRequests`, `.NoReadRegistersAreNeverOnTheWire`; `Plan.AnAtomicRangeIsReadWholeAndNeverSplit`, `.AnExclusiveRangeIsReadAloneAndNeverBridged`, `.ASideEffectRangeIsReadOverItsPointsOnceAndMayBeMerged` | `atomic`, `exclusive` and `side_effect` at the planner. |
| 11 | covered | `Scheduling.ARefusedMergedRequestUsesItsSplitFormOnce`, `.PointsRefusedAgainAreNotReadUntilReconnect` | |
| 12 | covered | `Scheduling.NoTwoRequestsToADeviceCloserThanItsInterval`, `.WritesFirstKeepTheWriteInterval`; `ChannelEngine.DeadDevicesDoNotStarveALiveOne`, `.TheProbeBudgetKeepsTheLivePeriod` | With 5 and 20 dead devices. The 300-device part is #108's. |
| 13 | covered | `Scheduling.AnIdleDeviceGetsAKeepAliveOutsideEverySideEffect`; `Plan.KeepAliveIsTheShortestRequestOutsideEverySideEffect` | |
| 14 | covered | `Scheduling.ASideEffectRangeIsReadOncePerPoll`, `.ASideEffectReadIsNeverRetried`; `ChannelEngine.ALostSideEffectReadOnTcpClosesAndIsNotReadAgain` (and on a serial line); `Plan.AnIdentityPointIsNeverReadWithASideEffect`; `EngineReadNow.ARequestWithASideEffectIsNeverSent` | The probe is the keep-alive request. |
| 15 | covered | `ChannelEngine.ADeadDeviceIsDemotedAfterItsRetriesAndProbedThenRecovers`, `.TimeOutsWithinStartupGraceDoNotCount`, `.DevicesSharingAUnitIdShareTheirCount`; `Failure.ProbesBackOffDoublingToTheMaximumThenRecover` | |
| 16 | covered | `ChannelEngine.ALostConnectionFailsEveryDeviceAtOnce`, `.ARefusedConnectionIsConnectingWithCommFail`, `.TheBackOffResetsAfterTheFirstValidAnswerNotAfterConnect`; `DriverProcess.ALostConnectionSetsEveryDeviceBadWithCommFail`, `.ARefusedConnectionIsCommFail` | |
| 17 | covered | `ChannelEngine.StaleAfterMaxAgeClearedByTheNextGoodRead`; `SampleProcessing.StaleAfterMaxAgeOnceAndClearedByTheNextGoodRead`; `DriverProcess.StaleAfterMaxAgeAndClearedByTheNextRead` | |
| 18 | covered | `EngineIdentity.AMismatchWithRefuseIsMismatchAndReadsOnlyTheCycle`; `Identity.AMismatchRefusesTheDeviceAndIsLogged`; `CommandCheck.Check8ADisabledOrMismatchedDeviceIsAConfigMismatch` | `CONFIG_MISMATCH` at the check only. |
| 19 | covered | `ChannelEngine.AGatewayThatCannotReachAUnitDemotesThatUnitOnly`, `.AGatewaysUnitThatDidNotAnswerIsUnreachableForReads`, `.BusyAnswersNeverDemoteAndAreNotRetried`; `SampleProcessing.HealthRuleWithCommFail`; `ChannelEngine.ASentinelOnlyAnswerNeverDemotes`, `.NoValueAndDeviceInvalidAnswersNeverDemote` |  |
| 20 | covered | `EngineIdentity.ARestartChecksTheDeviceAgain`; `Identity.ARestartIsCountedLoggedAndCheckedAgain`; `CommandCoreSelect.AModeChangeOwnerDownOrRestartEndsIt` | |
| 21 | covered | `CommandCheck.Check2*` to `Check9*`; `CommandCore.Check10AFullChannelIsBusy`; `EngineOrders.AnOrderExpiredInTheQueueSendsNothing`, `.ASendThatFailsIsCommFailWithNothingSent`, `.AnAutoOrderWhosePanelWentLocalIsNotAuthorisedAndSendsNothing`, `.AnAutoListIsCheckedOnceAndNeverBetweenItsSteps`; `Commands.ChecksTwoToFourAnswerWithTheirReasons`, `.Check5AutoInManualIsNotAuthorised`, `.AFullChannelAnswersBusy`, `.Check11AQueuedAutoOrderWhosePanelWentLocalSendsNothing`; `AutoAcrossAReload.AReloadThatTurnsThePanelLocalRefusesAQueuedAutoOrder`, `.AReloadToAnotherPanelTagRefusesAQueuedAutoOrder`, `.AReloadToAPanelTagTheSetLacksRefusesAQueuedAutoOrder`, `.EachOutputIsCheckedAgainstItsOwnPanel`; `CommandCheck.TheWorkersCheck6RefusesEveryPanelThatIsNotGoodAndRemote` | Check 11's re-check of check 6 at an AUTO order's first byte (R-21) by a tag change and by a reload (D-233). Check 1 is the tag library's (tag database tests). |
| 22 | covered | `SelectionRule.Check7Table`, `SelectionLapse.Table`; `CommandCoreSelect.*`; `Commands.AChangeOfTheModeTagEndsTheSelection`, `.ASelectionEndsAtItsTimeoutAndTheEndIsLogged`; `GenerationChange.ASelectionOfTheOldGenerationCannotBeOperated`; `Commands.ADriverRestartEndsASelection` | Native select is room: the test protocol has none (D-235). |
| 23 | covered | `EngineOrders.AnOrderExpiredInTheQueueSendsNothing`, `.AListThatExpiresPartWayIsPartial`, `.AListStepAfterTheExpiryIsNotSent` | |
| 24 | partial | `Commands.AWriteNotAnsweredTimesOutAndIsNeverSentAgain`; `EngineOrders.AWriteThatTimesOutClosesTheStreamAndIsNotSentAgain`; `Commands.AWriteThatTimesOutIsResetBeforeItsResultAndNotSentAgain` | The reset's effect on unacknowledged bytes (DI 7.3) is not shown on loopback, where the device's kernel acknowledges a small frame at once; the test shows the reset is sent before the result and the frame is never re-sent. A frame the device's kernel has acknowledged can still be executed late: that is why the result is TIMEOUT `NO_RESPONSE` (outcome unknown), never a failure that implies not executed (D-235). |
| 25 | covered | `EngineOrders.AWriteIsNeverRetriedWhateverItsEnd`, `.ASendThatFailsIsCommFailWithNothingSent`, `.APeerThatClosedBeforeTheWriteGetsNothing`, `.APartialSendMayHaveArrived`; `Commands.ABusyDeviceIsRejectedBusyAndNotRetried`; `Commands.AConnectionLostWhileAWriteWaitsIsNoResponseAndNotSentAgain` | The simulator executes the write and closes the connection before the answer (`--close-at-write`, D-235). |
| 26 | covered | `EngineOrders.ASingleWithoutEncodingsWritesTheWholeRegisterZeroOrOne`, `.ASetpointIsWrittenOnceWithTheOrdersValue`; `Commands.AWholeWordCommandReadsNothingBeforeItsOneWrite` | A double command on a whole register, polled every 10 s: after its poll, the next request to the register is the write (D-235). |
| 27 | covered | `CommandCheck.Check9AWriteBeyondItsLimitsIsRateLimited`, `WriteLimiter.*`; `CommandCore.AnOutcomeWithAByteSentCountsTheWrite`, `.AnOutcomeWithNothingSentReleasesItsReservation`; `CommandCore.EverySourcesWriteCountsAtItsFirstByteSent`, `.TheLimitRefusesTheRequestOverItFromEverySource` | OPERATOR, REMOTE and AUTO, each in its mode (D-235). |
| 28 | covered | `KilledWithRequests.ARequestTakenByAKilledDriverIsNeverExecutedTwice`, `.AListCutByAKillIsNotResumedAfterTheRestart` | |
| 29 | partial | `ScanTrace.PollsAndReadErrorsMakeOnlyTheCallsOf13_3` (`scada-driver-scan-trace-integration-test`, process test of the probe `scada-driver-scan-trace-probe`) | Polls and HAL read errors on the test HAL, which reaches no device as the simulator backend does (#287, D-252): only `clock_nanosleep` and `clock_gettime`, and `restart_syscall`, the kernel resuming an interrupted `clock_nanosleep`. The writes come with slice 287-b2 (orders); a generation change, `scada_tag_notify` on the scan thread and the hardware backends against the kernel's mock devices with `scada-io` (#107). |
| 30 | covered | `GenerationChange.EachRequestIsAnsweredOnceAndNoneIsActedOnAfterIt`, `.ASelectionOfTheOldGenerationCannotBeOperated`, `.EveryTagIsNotInitAfterTheReattachUntilItsFirstPoll`; `RestoredTag.TheWritesAfterAttachLeaveItAlone` | |
| 31 | partial | `ReloadPlan.*` (each row of section 12); `LiveReload.ARefusedReloadKeepsTheRunningConfiguration`; `LiveReloadCommands.*`; `ReferenceReload.ALiveReloadOfTheReferenceLoadTakesUnderTwoSeconds` | Each row of section 12 is tested at the planner. Only some rows have a process test, and the 2 s bound is shown only for the reference reload. |
| 32 | covered | `CompileKeys.TheTestProtocolRefusesWhatItCannotBind`, `.TheTestProtocolSaysWhenItRefuses`; `Compile.AProtocolRefusalStandsAtTheInstance`; `CheckMode.ARefusalIsExitOneInTheLineForm` | |
| 33 | partial | Fuzz targets `fuzz:expanded_config_fuzz` (`libscada-conf`) and `fuzz:check_fuzz` (`libscada-driver`) | The loader of the expanded file is covered. The protocols' `frame_state`, `decode` and `configure` targets are #105's and #106's. |
| 34 | covered | `SystemTags.ShowTheChannelAndItsDevices`, `.ACounterIsWrittenAtMostOnceASecond`; `DriverProcess.AMissingOrMistypedSystemTagFailsTheStart`; `SystemTags.ACounterIsWrittenAtMostOncePerPeriod` (unit) | |
| 35 | covered | `Failure.ADeadUnitAmongLiveOnesIsDemotedWithoutLosingTheConnection`, `.ARunOfTimeoutsOverEveryLiveUnitLosesTheConnection`; `ChannelEngine.AGatewayThatCannotReachAUnitDemotesThatUnitOnly`, `.ARunOfTimeOutsOverEveryUnitClosesTheConnection`; `ChannelEngine.OneDeadUnitOfAGatewayOfNIsDemotedAlone`, `.ANoRouteUnitOfAGatewayOfNIsDemotedAndTheConnectionKept`, `.ASilentGatewayOfNClosesOnceTheRunCoversEveryUnit` | N = 5 and N = 20 on the engine with a TCP channel's rules, over the loopback and its clock, not a socket (D-236). The 300-device part is #108's. |
| 36 | covered | `ChannelEngine.ABrokenFrameOnTcpClosesAndAQuickReconnectKeepsTheTags`; `EngineOrders.AWriteThatTimesOutClosesTheStreamAndIsNotSentAgain`; `EngineOrders.AWriteTimeOutsReconnectKeepsTheOtherDevices` | The other device keeps its state, its epoch (no loss, no identity check again) and its GOOD value at every millisecond across the reconnect (D-236). |
| 37 | elsewhere | | The framework and unit rows are #287's (the fail-safe of local outputs), the process rows `scada-io`'s simulator backend (#107); the remote half in phase 5. |
| 38 | elsewhere | | The framework and unit rows are #287's, the process rows `scada-io`'s simulator backend (#107). |
| 39 | covered | `Commands.AReadNowRecoversADemotedDeviceBeforeItsBackOff`, `.OneReadNowProbeOfADemotedDeviceIn10Seconds`; `EngineReadNow.ARequestWithASideEffectIsNeverSent`, `.OneProbeOfAUnitIn10Seconds` | |
| 40 | covered | `SampleProcessing.KeepLastIsUncertainStaleThenBadAfterMaxAge`, `.KeepLastWithoutAValidValueIsBad` | |
| 41 | covered | `EngineOrders.AnOrderQueuedAcrossAReconnectRunsOnceAfterIt`, `.AnOrderQueuedWhileNoReconnectComesIsCommFailAtItsExpiry`; `Commands.AnOrderQueuedAcrossAReconnectIsWrittenOnceAfterIt` | |
| 42 | partial | `ChannelEngine.OnRtuOverTcpAReadTimeOutNeverClosesTheConnection` | An answer with another unit id, and a late answer of an abandoned write, are Modbus RTU framing (#106). |
| 43 | covered | `CommandCheck.Check8ADemotedRefusingOrInitialisingDeviceIsUnavailable`; `Failure.AConnectOrARecoveryStartsTheCheckAndResumingDoesNot`; `EngineIdentity.ARecoveredDeviceIsCheckedBeforeItIsPolled` | In two steps: a recovery is INITIALISING, and INITIALISING is refused. |
| 44 | elsewhere | | Phase 5. |
| 45 | elsewhere | | Phase 5. |
| 46 | covered | `Commands.AWriteAGatewayForwardedWithoutAnswerIsATimeOut`, `.AWriteAGatewayDidNotForwardIsCommFail`; `EngineOrders.AWriteAGatewayForwardedKeepsItsConnection`, `.AWriteIsNeverRetriedWhateverItsEnd` | |

Comments in the tests that say "conformance test N" may count another
contract's tests: `compile_test.cpp`, `driver_check_integration_test.cpp` and
`check_trace.h` cite configuration schemas test 22 (check mode), and
`queue_integration_test.cpp` and `tagd_integration_test.cpp` cite tag
database tests.
