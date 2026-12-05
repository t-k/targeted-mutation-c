--------------------------- MODULE ForkTraceSoundness ---------------------------
(*
 * TLA+ model for fork-child trace completion, synchronous event publication,
 * verdict precedence, and baseline-shortcut soundness in targeted-mutation-c.
 *
 * Models:
 * - Separate baseline and replay root .done completion (base_root_done, replay_root_done)
 * - Forked child exiting normally (.done written) vs exec/_exit/SIGKILL (.done missing)
 * - Synchronous event publication under mutex (ev-*.reached / ev-*.diverged / ev-*.overflow):
 *   a probe only returns after event write either succeeds (published) or fails (ev_error).
 * - Precedence on passing replay: integrity error > missing root .done > margin overflow -> non_viable.
 * - Baseline shortcut gating: when any forked child lacks .done, baseline shortcuts are disabled.
 *)
EXTENDS Naturals

VARIABLES
  phase,               (* "init", "baseline_done", "replay_obs", "replay_pub", "done" *)
  base_root_done,      (* baseline root process wrote valid .done *)
  replay_root_done,    (* replay root process wrote valid .done *)
  fork_spawned,        (* a forked child was created *)
  fork_done,           (* forked child wrote valid .done in baseline *)
  reached_root,        (* site reached in root *)
  reached_fork,        (* site reached in forked child *)
  diverged_root,       (* mutant diverges in root *)
  diverged_fork,       (* mutant diverges in forked child *)
  overflow_fork,       (* CMP_MARGIN endpoint hit in forked child *)
  pub_reached,         (* ev-*.reached durably written before probe return *)
  pub_diverged,        (* ev-*.diverged durably written before probe return *)
  pub_overflow,        (* ev-*.overflow durably written before probe return *)
  ev_error,            (* event write failure emitted error marker *)
  did_replay,          (* mutant actually executed replay phase *)
  test_failed,         (* test command failed on replay *)
  shortcuts_allowed,   (* baseline shortcuts allowed *)
  verdict              (* "pending", "incomplete", "non_viable", "unreached", "input_gap", "assertion_gap", "killed" *)

vars == <<phase, base_root_done, replay_root_done, fork_spawned, fork_done,
          reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
          pub_reached, pub_diverged, pub_overflow, ev_error,
          did_replay, test_failed, shortcuts_allowed, verdict>>

TypeOK ==
  /\ phase \in {"init", "baseline_done", "replay_obs", "replay_pub", "done"}
  /\ base_root_done \in BOOLEAN
  /\ replay_root_done \in BOOLEAN
  /\ fork_spawned \in BOOLEAN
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
  /\ fork_done \in IF fork_spawned THEN BOOLEAN ELSE {FALSE}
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

(* Step 1: Evaluate baseline trace *)
RunBaseline ==
  /\ phase = "init"
  /\ IF ~base_root_done THEN
       /\ verdict' = "incomplete"
       /\ shortcuts_allowed' = FALSE
       /\ phase' = "done"
     ELSE
       /\ shortcuts_allowed' = (~fork_spawned \/ fork_done)
       /\ phase' = "baseline_done"
       /\ verdict' = "pending"
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, fork_done,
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
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, fork_done,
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
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, fork_done,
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
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, fork_done,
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
          ELSE IF ~tf /\ ~replay_root_done THEN
            verdict' = "incomplete"
          ELSE IF pub_overflow THEN
            verdict' = "non_viable"
          ELSE IF tf /\ pub_diverged THEN
            verdict' = "killed"
          ELSE IF pub_diverged THEN
            verdict' = "assertion_gap"
          ELSE IF pub_reached THEN
            verdict' = "input_gap"
          ELSE
            verdict' = "unreached"
  /\ phase' = "done"
  /\ UNCHANGED <<base_root_done, replay_root_done, fork_spawned, fork_done,
                 reached_root, reached_fork, diverged_root, diverged_fork, overflow_fork,
                 pub_reached, pub_diverged, pub_overflow, ev_error, did_replay, shortcuts_allowed>>

Next ==
  \/ RunBaseline
  \/ ShortcutUnreached
  \/ ShortcutInputGap
  \/ ReplayPublishEvents
  \/ FinalizeReplay

Spec == Init /\ [][Next]_vars

(* Safety Invariants *)
NoBaselineIncompleteBypass ==
  ~base_root_done => (verdict \in {"pending", "incomplete"})

NoReplayPassingMissingRootBypass ==
  (phase = "done" /\ did_replay /\ ~test_failed /\ ~replay_root_done) => (verdict = "incomplete")

NoEventErrorBypass ==
  (phase = "done" /\ ev_error) => (verdict = "incomplete")

NoFalseUnreached ==
  (verdict = "unreached") => (~reached_root /\ ~reached_fork)

NoFalseInputGap ==
  (verdict = "input_gap") => (~diverged_root /\ ~diverged_fork /\ ~overflow_fork /\ (reached_root \/ reached_fork))

NoShortcutWhenForkMissingDone ==
  (fork_spawned /\ ~fork_done) => ~shortcuts_allowed

=============================================================================
