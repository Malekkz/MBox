# d2d design notes (local; plan approved by the lead)

Branch: phase2/107-d2d-live-reload, from origin/main 0ca404fc (d2c merged, DI 0.59).
Merge PR 665 (#664: simulator applies active_low; CF-672 refuses invert) when it lands.
Build on g3c-1 (release_lines then reconfigure_channel) when it lands; write NO
cross-channel ordering code in d2d (g3c-1 owns it).

## Today
- reload_loaded(): identical_local_reload() -> adopt_identical() (D-324); else
  reload_plan(); fallback_reason() returns a reason whenever scan_ (local), so every
  other local reload goes through begin_fallback() -> run loop ends -> detach ->
  reattach -> take_fallback() -> run_loaded().
- Remote protocols reload live: build_reload() (handovers per channel) ->
  command_->offer_reload() -> HOLDING -> offer_workers() -> HANDING (workers ack
  epoch) -> RELEASING (command ack) -> finish_reload().

## d2d: a live path for scan_ joining that sequence
In HOLDING (the command thread holds; orders in flight answered first, D-305):
0. gone_lines(old,new) at reload_loaded (step 0), handovers.
1. scan_->begin_end(ChannelEnd{every=false, gone, handovers}) -> await_local_end.
2. join scan + helpers: KeptLines plan/hold/written/seeds + carried fail-safe rows
   (condition, attempts, refusals, journal state, timers' start; #613 latch later).
3. record_running(new id). If it fails after step 1: the ended outputs come back by
   REOPEN (safe else as found, UNCERTAIN, journalled `reopen`), ERROR with reason;
   the rest stay handed (SCADA ruling 3). Or write the record before step 1 if
   compatible with D-354 (it is not: ends must be under the old record).
4. rebuild ScanRunner for the new config within the same attach (same ctx_, tag
   set kept); KeptLines::reconfigure -> seeds -> adopt_handed; carried rows seeded.
   Row rules: APPLIED at an action or safe value that changed -> PENDING, written
   once, journalled; new action `hold` -> nothing written, leaves APPLIED with a
   journal record; grace not restarted; an active condition's timers keep their
   start, a changed `after` applies from that start; REPLACE -> new row.
5. RELEASING: command thread releases with the new config: selections on an output
   whose keys changed end, others kept (DI 12).
Remove adopt_identical / identical_local_reload and the scan branch of
fallback_reason (D-324 superseded). Channel enabled/disabled and a device with
outputs disabled still go through the detach.

## Tests (D-404 d2d list) + mutants
on_shutdown reload then crash; scaling/debounce reload moves nothing; active
control-loss row carried (PENDING, no 2nd write); APPLIED row whose safe value
changed written once; selection on changed output ended, other kept; orders in
flight answered once; io-failsafe-end-failed at ERROR; reload stop order under
asan+tsan; failed record after step 1 -> REOPEN of ended outputs; remaining DI
section-12 rows within 2 s. Mutants: rows reset at reload; reload still detaching;
end-failed at WARNING; grace restarted; kept selection ended.

## APPROVED (lead + C++, 2026-12-28 15:47): join HOLDING/RELEASING, on six conditions (record in D-404)
1. Polled sub-steps in reload_step, never a blocking wait on the main thread. Steps 2-5
   (end, join, record, rebuild) each have a deadline: begin_end 500 ms; helper joins at
   call bound + 1 s; then the record write. Past its bound -> reload_stalled. Step 2 starts
   only once command_->holding_epoch() == reload.epoch.
2. Every order in flight on the old scan is answered by the old engine's begin_end before
   the join; nothing posted survives the join unanswered.
3. Order links: build_reload fills reload.links before HOLDING, but a local channel's new
   OrderLink exists only at step 5. Either keep OrderLink objects stable across the swap
   (owned outside the engine), or have the command thread read new links only at release.
   Check what CommandReload does. Free the old engine and its links only in finish_reload.
4. HANDING skips local channels: offer_workers / reload_handing assume one worker per
   channel (stall_limit_ns, offer, acknowledged_epoch); local channels share one
   ScanThread. Leave them out of offer/stall/ack loops; count the rebuilt ScanRunner as
   handed. Test that catches a null worker.
5. Heartbeat: while no scan runs, the scan-progress watch must not report a stall (pause
   it, or measure from the rebuild).
6. Record write fails at step 4: cancel via the existing pass path, take the command
   thread back without the new config, rebuild the ScanRunner on the OLD config, reopen
   the already-ended outputs at ERROR (SCADA), the stop step's record still names what runs.
Push nothing until the lead calls d2d's turn. Merge PR 665 (#664) when it lands; build on
g3c-1 when it lands.

## Findings while reading
- Condition 3: OrderLinks are owned by Driver::Impl::links_ (unique_ptr per channel,
  made by make_links() once per attach, cleared at detach, driver.cpp ~2547/5607);
  the scan's ScanBegin.link borrows links_[index] (driver.cpp ~2377). Remote live reload
  maps reload.links[new] = links_[old]. So links ARE stable outside the engine: the
  rebuilt scan's ScanBegin.link = links_[old_index] via the plan. Option A holds already.
- ScanRunner `scan_` is made once in Driver::Impl's constructor (driver.cpp ~545) and
  re-assigned each generation: assign_local() (~2167) -> writer_of(scan_owner) gives the
  ChannelThread (one writer per tag owner, per attach) -> workers_.push_back(scan) ->
  watch_.start(...) -> make_log_queues/scan_log_queue -> ScanRunner::retime ->
  scan_->assign(*scan, config_->channels, clock, io_priority, main_queue_, scan_queue).
  begin_workers() (~2146) starts them. stop_all() (~3406). poll_local() hands over.
- NEXT (to read before coding): can the same ChannelThread (writer_of the same owner,
  same attach) take a second scan_->assign after a stop without a detach? Look at
  ScanRunner::assign / ScanThread::build / ChannelThread lifecycle (stop / restart),
  writer_of(), watch_ (condition 5: the scan-progress watch), and how the generation
  change path tears threads down (stop_all + await_stopped + detach in reconnect).
- Then: LiveReload::Step gains local sub-steps (polled, condition 1): LOCAL_ENDING
  (begin_end, 500 ms) -> LOCAL_JOINING (helpers, call bound + 1 s) -> LOCAL_RECORDING ->
  LOCAL_REBUILDING -> then RELEASING as remote. build_reload: skip local channels in
  workers/handovers (condition 4).
- Writers: writer_of(owner) (driver.cpp ~1697) looks up writers_ (made per attach, one
  per tag owner, each started at attach via runner_->make_writer(ctx_, owner, clock,
  system_write()) then ->start()). ScanRunner::assign(thread, channels, ...) (scan_runner
  .cpp ~532) builds a new ChannelOpener/helpers/demotions etc; it joins earlier helpers.
  OPEN QUESTION: after the scan thread stops (its run returns), can the same ScanThread
  be assigned and begun again? If not, the rebuild makes a NEW writer for the same owner
  (runner_->make_writer + start), replacing writers_'s entry and workers_[0], only after
  the old one is joined (one writer per owner at a time, TD 13.2). Check ScanThread's run
  loop / ChannelThread::start / begin semantics next.
- ISSUE FOUND: ScanThread::run (scan_runner.cpp ~484) writes 9.1 (every owner tag
  NOT_INIT, write_owner_not_initialised) once at its start, then awaits begin, builds
  the engine (whose create publishes each point's first state: publish_system and the
  points' first states via the sinks), and runs once. A thread runs once (DONE after).
  At a live reload (same tag set) a new thread / engine would flash every tag BAD.
  PLAN: the scan thread is rebuilt in place, not remade: after the old worker's loop
  ends for a reload, the same ScanThread awaits a new begin with the new assignment and
  builds again, skipping 9.1, and the new engine takes every kept point's state (inputs
  and targets) through the correspondence instead of publishing a first state; only new
  points publish theirs. Told the lead.

## AGREED (lead, 15:49): rebuild in place
- Record in D-404: the same ScanThread stays the only writer (TD 13.2); it skips 9.1 at a
  reload; the new engine takes each kept point's state through the correspondence; only
  new points and REPLACE outputs publish a first state.
- Test: a no-op reload gives no record, no BAD, no NOT_INIT on any tag. Mutant: the state
  carry-over skipped. C++ reviews the thread lifecycle closely at the PR.

## Lead heads-up (2026-12-29 11:49)
scada-driver-scan-integration-test runs 293-296 s on main against its 300 s TIMEOUT.
Adding tests to that binary will time it out until #676 splits it into ctest shares
(#676 lands in CI first). NEVER change the timeout. If my gate times out on it, tell the
lead and wait.

## SLICING APPROVED (lead 2026-12-30): d2d-1 (ScanThread rebuild in place + engine carry;
no contract; unit-tested; can enter CI without a DI turn), d2d-2 (driver), d2d-3 if needed.
d2d-1 design sent to lead/C++ (phases PAUSING/PAUSED, pause_for_rebuild, rebuild(...,
carried), release_retired() only in finish_reload, retired_ owns old worker/engine/sinks/
hosts, stop in PAUSING/PAUSED -> publish_stopped with OLD sinks -> DONE; rebuild built on
the scan thread; no 9.1 again; carried points publish no first state; paused() for the
driver's watch). Named tests: ScanThreadRebuild.AStopWhilePausedPublishesTheStoppedStatesAndEnds,
.AStopDuringTheRebuildEndsAsAStop, .ARebuildWritesNoNotInitAndCarriesEveryKeptPoint (+mutant
skip carry), .RetiredObjectsLiveUntilReleased (asan), .ACallOutOfPhaseIsRefused.

## C++ conditions on the d2d-1 lifecycle (lead, 2026-12-30 04:06) - BUILD THESE IN
(a) pause_for_rebuild: once per RUNNING period, re-armed by release_retired (not once per
    thread life). A pause while retired_ is occupied is refused.
(b) Publish the new worker as run() does: store worker_ seq_cst, then read stop_ seq_cst,
    before the new loop; a stop racing the rebuild's end reaches the old or the new worker
    (the old one is harmless in retired_).
(c) ScanRunner's per-channel arrays are indexed by the OLD config: opener_, stalls_, slow_,
    slow_logged_cycles_, kinds_logged_, demotions_. ScanRunner::poll's log paths do nothing
    between pause_for_rebuild and the main thread acquiring the new RUNNING; the runner's
    arrays are swapped on the main thread at that observation, before the next poll.
(d) rebuild(...) stores its arguments, then sets a release flag, then raise(begin_fd), as
    begin does; the scan thread reads them only after acquiring the flag. channels_ (read
    via device_name/output_count) is written only by the main thread during PAUSED.
(e) Point of no return: build every object that writes nothing, check the stop flag, only
    then publish anything. Stop before the first publish: drop the new objects; the old
    sinks publish stopped. Stop after the first publish: end the new engine normally,
    publish_stopped with the NEW sinks, then free the retired objects.
(f) A failed rebuild (allocation, a sink, a hosts room) = a start's failed build: old sinks
    publish stopped, the thread ends with the failure, the driver takes its run-end path.
    Memory: old and new engines coexist under mlockall/LimitMEMLOCK as D-355 does at a
    generation change; extend IoMemoryPerf's case or state why the generation-change
    figure bounds it.
(g) Drop to SCHED_OTHER for the rebuild (outside any SCADA_RT code) so a big allocation
    does not starve the main/command threads; the new worker applies SCHED_FIFO again as at
    start. Check try_realtime and io-scan-realtime on a second application.
Tests to ADD to the five: 1. stop and rebuild both raised before the thread wakes: stop
wins, nothing built. 2. stop just before and just after the rebuild's first tag write.
3. a failed rebuild (allocation failure injected). 4. a stop right after the new RUNNING
reaches the new worker. 5. a 2nd pause before release_retired refused, after it accepted.
6. poll during PAUSED logs nothing out of order, uses new indices after RUNNING.
7. scheduling during/after the rebuild (--assume-realtime or recorded policy where FIFO is
unavailable). 8. the whole pause/rebuild/stop sequence under tsan (besides asan RetiredObjects).
C++'s six earlier conditions still apply. SCADA reviews (e)/(f) fail-safe effect at the PR.

## d2d-1 = PR 682 (ready, head 3f37a888; branch phase2/107-d2d-1-rebuild-in-place, clean from
main, no WIP). Backup branch phase2/107-d2d-live-reload = 682's code + these notes. d2d-2 on
the backup branch, locally; back up after each commit; don't end the turn.

## d2d-2 concrete plan (driver)
- reload_loaded(): for scan_: no identical_local_reload/adopt_identical (D-324 gone); plan as
  remote; fallback_reason keeps only enable/disable + device-with-outputs-disabled for local.
  Classify: gone_lines(*config_, *reload.config, *hal_, handovers) -> stored in LiveReload
  (local_end: ChannelEnd{every=false, gone, handovers}).
- build_reload(): for scan_, skip per-channel workers/handovers (workers_ has ONE scan thread
  for all channels; condition 4); links mapped by plan as now; build_command_reload as now.
- LiveReload::Step: HOLDING -> (scan_) LOCAL_ENDING (scan_->begin_end(..., local_end, ...),
  bound 500 ms, step_end polled) -> LOCAL_JOINING (runner.pause + paused; helpers joined at
  call bound + 1 s; KeptLines plan/hold/written/seeds; capture rows) -> LOCAL_RECORDING
  (record_running(new id); FAIL -> rollback: pass path, command back w/o new config, rebuild
  on OLD config, reopen ended outputs at ERROR) -> LOCAL_REBUILDING (runner.rebuild(new
  channels, begins resolved for new config, carry from handovers); poll(now, open=false)
  until !rebuilding; KeptLines reconfigure/seeds/adopt_handed into new opener; then
  poll(now, true)) -> RELEASING (command thread) -> finish_reload: scan_->release_retired /
  runner.release_retired BEFORE the old config is freed; workers_ unchanged; watch restarts.
- Watch (cond 5): pause the scan-progress watch from LOCAL_JOINING to the rebuild's RUNNING.
- Rows: FailSafeTable carry (SCADA): condition, attempts, refusals, journal state, timers'
  start; APPLIED at a changed action/safe value -> PENDING, written once, journalled; new
  action `hold` -> nothing written, leaves APPLIED with a journal record; grace not
  restarted; changed `after` applied from the kept start; #613 latch carried; grace_over
  (PR 626) carried; REPLACE -> new row.
- Selections (DI 12) via the command thread's release: changed output ends, other kept.
- Remove adopt_identical, identical_local_reload, the scan branch of fallback_reason.
- Tests (no new tests in the 300 s scan binary parts beyond its .shares; put process tests in
  the right part or .others): see the list above + no-op reload shows nothing on any tag;
  IoMemoryPerf.ALiveReloadAtTheSizeLimitIsMeasured.
