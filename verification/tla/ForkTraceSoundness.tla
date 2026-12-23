--------------------------- MODULE ForkTraceSoundness ---------------------------
(*
 * TLA+ model for lazy fork-child .start emission, inherited O_CLOEXEC flock
 * liveness detection, pre-opened status_fd error reporting, trace completion,
 * synchronous event publication, verdict precedence, and baseline-shortcut
 * soundness in targeted-mutation-c.
 *
 * Models:
 * - Separate baseline and replay root .done completion (base_root_done, replay_root_done)
 * - Explicit fork child lifecycle steps before baseline collection:
 *     "none"          : no fork spawned
 *     "alive_unprobed": forked child has not touched a probe and is STILL ALIVE
 *                       (un-exec'd) when parent exits -> inherited flock(LOCK_SH)
 *                       causes EWOULDBLOCK in collect_trace_dir -> shortcuts disabled
 *     "exited_unprobed": forked child called exec/_exit/SIGKILL without touching a probe
 *                       -> O_CLOEXEC/exit releases flock, no .start emitted
 *                       -> baseline shortcuts preserved
 *     "probed_ok"     : child reached a probe; cancellation-disabled lazy .start succeeded
 *                       (mod-*.start FORKED 1 emitted)
 *     "probed_start_err": child reached a probe; lazy .start failed (e.g. EMFILE)
 *                       -> pre-opened inherited status_fd records error marker -> incomplete
 * - Forked child reaching a probe and exiting normally (.done written) vs exec/_exit/SIGKILL
 *   (.done missing -> baseline shortcuts disabled).
 * - A child a traced process started with exec (child_kind = "exec"): its runtime writes .start
 *   (FORKED 0, PPID = the traced parent) as it starts, whether or not it reaches a probe, and holds
 *   no inherited lock (O_CLOEXEC). Stopped by a signal it leaves no .done; collect_trace_dir finds
 *   its parent among the traced pids and counts it with the fork children (shortcuts off) instead
 *   of as a missing root .done.
 * - Synchronous event publication under mutex (ev-*.reached / ev-*.diverged / ev-*.overflow).
 * - Precedence on passing replay: integrity error > missing root .done > margin overflow -> non_viable.
 *)
EXTENDS Naturals

CONSTANTS IgnoreForkLock, KillOnPass

VARIABLES
  phase,               (* "init", "fork_step", "baseline_done", "replay_pub", "done" *)
  base_root_done,      (* baseline root process wrote valid .done *)
  replay_root_done,    (* replay root process wrote valid .done *)
  fork_spawned,        (* a forked child was created *)
  child_kind,          (* "fork" (un-exec'd fork child) or "exec" (started by a traced process) *)
  fork_lifecycle,      (* "none", "alive_unprobed", "exited_unprobed", "probed_ok", "probed_start_err" *)
  fork_done,           (* forked child wrote valid .done in baseline *)
  reached_root,        (* site reached in root *)
  reached_fork,        (* site reached in forked child *)
  diverged_root,       (* mutant diverges in root *)
  diverged_fork,       (* mutant diverges in forked child *)
  overflow_fork,       (* CMP_MARGIN endpoint hit in forked child *)
  pub_reached,         (* ev-*.reached durably written before probe return *)
  pub_diverged,        (* ev-*.diverged durably written before probe return *)
  pub_overflow,        (* ev-*.overflow durably written before probe return *)
  ev_error,            (* event or status_fd write failure emitted error marker *)
  did_replay,          (* mutant actually executed replay phase *)
  test_failed,         (* test command failed on replay *)
  shortcuts_allowed,   (* baseline shortcuts allowed *)
  verdict              (* "pending", "incomplete", "non_viable", "unreached", "input_gap", "assertion_gap", "killed" *)

vars == <<phase, base_root_done, replay_root_done, fork_spawned, child_kind, fork_lifecycle, fork_done,
          reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
          pub_reached, pub_diverged, pub_overflow, ev_error,
          did_replay, test_failed, shortcuts_allowed, verdict>>

ForkLockHeld == fork_lifecycle = "alive_unprobed"
ForkStartEmitted == fork_lifecycle = "probed_ok"
ForkStartError == fork_lifecycle = "probed_start_err"

TypeOK ==
  /\ phase \in {"init", "fork_step", "baseline_done", "replay_pub", "done"}
  /\ base_root_done \in BOOLEAN
  /\ replay_root_done \in BOOLEAN
  /\ fork_spawned \in BOOLEAN
  /\ child_kind \in {"fork", "exec"}
  /\ fork_lifecycle \in {"none", "alive_unprobed", "exited_unprobed", "probed_ok", "probed_start_err"}
  /\ fork_done \in BOOLEAN
  /\ reached_root \in BOOLEAN
  /\ reached_fork \in BOOLEAN
  /\ diverged_root \in BOOLEAN
  /\ diverged_fork \in BOOLEAN
  /\ overflow_fork \in BOOLEAN
  /\ pub_reached \in BOOLEAN
  /\ pub_diverged \in BOOLEAN
  /\ pub_overflow \in BOOLEAN
  /\ ev_error \in BOOLEAN
  /\ did_replay \in BOOLEAN
  /\ test_failed \in BOOLEAN
  /\ shortcuts_allowed \in BOOLEAN
  /\ verdict \in {"pending", "incomplete", "non_viable", "unreached", "input_gap", "assertion_gap", "killed"}

Init ==
  /\ phase = "init"
  /\ base_root_done \in BOOLEAN
  /\ replay_root_done \in BOOLEAN
  /\ fork_spawned \in BOOLEAN
  /\ child_kind \in {"fork", "exec"}
  /\ fork_lifecycle = IF fork_spawned THEN "alive_unprobed" ELSE "none"
  /\ fork_done = FALSE
  /\ reached_root \in BOOLEAN
  /\ reached_fork \in IF fork_spawned THEN BOOLEAN ELSE {FALSE}
  /\ diverged_root \in IF reached_root THEN BOOLEAN ELSE {FALSE}
  /\ diverged_fork \in IF reached_fork THEN BOOLEAN ELSE {FALSE}
  /\ overflow_fork \in IF reached_fork THEN BOOLEAN ELSE {FALSE}
  /\ pub_reached = FALSE
  /\ pub_diverged = FALSE
  /\ pub_overflow = FALSE
  /\ ev_error = FALSE
  /\ did_replay = FALSE
  /\ test_failed = FALSE
  /\ shortcuts_allowed = FALSE
  /\ verdict = "pending"

(* Step 0: Fork child progresses before baseline collection *)
ForkChildStep ==
  /\ phase = "init"
  /\ IF ~fork_spawned THEN
       /\ fork_lifecycle' = "none"
       /\ fork_done' = FALSE
       /\ phase' = "fork_step"
     ELSE IF child_kind = "exec" THEN
       (* Started with exec: .start at once (reached or not), .done only if it exits normally *)
       /\ fork_lifecycle' = "probed_ok"
       /\ \E fd \in BOOLEAN : fork_done' = fd
       /\ phase' = "fork_step"
     ELSE IF ~reached_fork THEN
       (* Child never reaches a probe: either still alive at collection or already exec/exited *)
       /\ \E lc \in {"alive_unprobed", "exited_unprobed"} :
            fork_lifecycle' = lc
       /\ fork_done' = FALSE
       /\ phase' = "fork_step"
     ELSE
       (* Child reaches a probe: either still alive before probe at collection,
          or reaches probe and emits .start (succeeding or failing via status_fd) *)
       /\ \E lc \in {"alive_unprobed", "probed_ok", "probed_start_err"} :
            /\ fork_lifecycle' = lc
            /\ IF lc = "probed_ok" THEN
                 \E fd \in BOOLEAN : fork_done' = fd
               ELSE
                 fork_done' = FALSE
       /\ phase' = "fork_step"
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, child_kind,
                 reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
                 pub_reached, pub_diverged, pub_overflow, ev_error,
                 did_replay, test_failed, shortcuts_allowed, verdict>>

(* Step 1: Collect and evaluate baseline trace *)
RunBaseline ==
  /\ phase = "fork_step"
  /\ IF ~base_root_done \/ ForkStartError THEN
       /\ verdict' = "incomplete"
       /\ shortcuts_allowed' = FALSE
       /\ phase' = "done"
     ELSE
       /\ shortcuts_allowed' = ((IgnoreForkLock \/ ~ForkLockHeld) /\ (~ForkStartEmitted \/ fork_done))
       /\ phase' = "baseline_done"
       /\ verdict' = "pending"
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, child_kind, fork_lifecycle, fork_done,
                 reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
                 pub_reached, pub_diverged, pub_overflow, ev_error, did_replay, test_failed>>

(* Step 2a: Baseline UNREACHED shortcut (only when shortcuts_allowed) *)
ShortcutUnreached ==
  /\ phase = "baseline_done"
  /\ shortcuts_allowed
  /\ ~reached_root
  /\ ~(fork_done /\ reached_fork)
  /\ verdict' = "unreached"
  /\ phase' = "done"
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, child_kind, fork_lifecycle, fork_done,
                 reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
                 pub_reached, pub_diverged, pub_overflow, ev_error, did_replay, test_failed, shortcuts_allowed>>

(* Step 2b: Baseline INPUT_GAP shortcut (only when shortcuts_allowed and no divergence/overflow) *)
ShortcutInputGap ==
  /\ phase = "baseline_done"
  /\ shortcuts_allowed
  /\ (reached_root \/ (fork_done /\ reached_fork))
  /\ ~diverged_root
  /\ ~(fork_done /\ diverged_fork)
  /\ ~(fork_done /\ overflow_fork)
  /\ verdict' = "input_gap"
  /\ phase' = "done"
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, child_kind, fork_lifecycle, fork_done,
                 reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
                 pub_reached, pub_diverged, pub_overflow, ev_error, did_replay, test_failed, shortcuts_allowed>>

(* Step 2c: Replay executes and publishes events synchronously under mutex *)
ReplayPublishEvents ==
  /\ phase = "baseline_done"
  /\ LET need_r == reached_root \/ reached_fork
         need_d == diverged_root \/ diverged_fork
         need_o == overflow_fork
     IN
     \E fail_io \in BOOLEAN :
       IF fail_io /\ (need_r \/ need_d \/ need_o) THEN
         /\ ev_error' = TRUE
         /\ pub_reached' = FALSE
         /\ pub_diverged' = FALSE
         /\ pub_overflow' = FALSE
       ELSE
         /\ ev_error' = FALSE
         /\ pub_reached' = need_r
         /\ pub_diverged' = need_d
         /\ pub_overflow' = need_o
  /\ did_replay' = TRUE
  /\ phase' = "replay_pub"
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, child_kind, fork_lifecycle, fork_done,
                 reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
                 test_failed, shortcuts_allowed, verdict>>

(* Step 3: Replay test completes (pass or fail) and campaign classifies verdict *)
FinalizeReplay ==
  /\ phase = "replay_pub"
  /\ \E tf \in BOOLEAN :
       /\ (tf => (diverged_root \/ diverged_fork))
       /\ test_failed' = tf
       /\ IF ev_error THEN
            verdict' = "incomplete"
          ELSE IF ~tf /\ (~replay_root_done \/ ForkLockHeld) THEN
            verdict' = "incomplete"
          ELSE IF pub_overflow THEN
            verdict' = "non_viable"
          (* KillOnPass is the bug of calling a passing test a kill *)
          ELSE IF (tf \/ KillOnPass) /\ pub_diverged THEN
            verdict' = "killed"
          ELSE IF pub_diverged THEN
            verdict' = "assertion_gap"
          ELSE IF pub_reached THEN
            verdict' = "input_gap"
          ELSE
            verdict' = "unreached"
  /\ phase' = "done"
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, child_kind, fork_lifecycle, fork_done,
                 reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
                 pub_reached, pub_diverged, pub_overflow, ev_error, did_replay, shortcuts_allowed>>

Next ==
  \/ ForkChildStep
  \/ RunBaseline
  \/ ShortcutUnreached
  \/ ShortcutInputGap
  \/ ReplayPublishEvents
  \/ FinalizeReplay

Spec == Init /\ [][Next]_vars

(* Safety Invariants *)
NoBaselineIncompleteBypass ==
  (phase \notin {"init", "fork_step"} /\ (~base_root_done \/ ForkStartError)) => (verdict = "incomplete")

NoReplayPassingMissingRootBypass ==
  (phase = "done" /\ did_replay /\ ~test_failed /\ (~replay_root_done \/ ForkLockHeld)) => (verdict = "incomplete")

NoEventErrorBypass ==
  (phase = "done" /\ ev_error) => (verdict = "incomplete")

NoFalseUnreached ==
  (verdict = "unreached") => (~reached_root /\ ~reached_fork)

NoFalseInputGap ==
  (verdict = "input_gap") => (~diverged_root /\ ~diverged_fork /\ ~overflow_fork /\ (reached_root \/ reached_fork))

(* A mutant counts as killed only when it ran, it changed something, and the test failed *)
NoFalseKilled ==
  (verdict = "killed") => (did_replay /\ test_failed /\ (diverged_root \/ diverged_fork))

NoShortcutWhenActiveOrAliveFork ==
  (ForkLockHeld \/ (ForkStartEmitted /\ ~fork_done)) => ~shortcuts_allowed

(* A child started with exec that left no .done never makes the baseline incomplete on its own,
   and never lets a shortcut through *)
ExecChildMissingDoneNotRoot ==
  (phase \notin {"init", "fork_step"} /\ base_root_done /\ fork_spawned /\ child_kind = "exec" /\ ~fork_done)
    => /\ ~shortcuts_allowed
       /\ (verdict = "incomplete" => (ev_error \/ (did_replay /\ ~test_failed /\ ~replay_root_done)))

ShortcutsPreservedWhenForkExitedUnprobed ==
  (phase \notin {"init", "fork_step"} /\ base_root_done /\ fork_lifecycle = "exited_unprobed") => shortcuts_allowed

=============================================================================
