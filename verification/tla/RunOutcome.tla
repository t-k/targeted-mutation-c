---------------------------- MODULE RunOutcome ----------------------------
(*
 * How an analyze run's outcome is decided when a stop signal and a failing step can each happen
 * at any stage (src/c/campaign.c tmt_run_analyze and its inner run).
 *
 * The inner run stops at the first failing step of the baseline stages (setup checks, the
 * baseline build, the baseline test, the copy check), reporting baseline-failed; in the mutant
 * stage a received signal ends the run as interrupted. A signal makes the running command fail,
 * so a baseline step running when it arrives fails too. The wrapper then turns baseline-failed
 * into interrupted when a signal was received.
 *)
EXTENDS TLC

Stages == {"setup", "build", "test", "copycheck", "mutants", "report", "done"}
Next_(s) == CASE s = "setup" -> "build"
              [] s = "build" -> "test"
              [] s = "test" -> "copycheck"
              [] s = "copycheck" -> "mutants"
              [] OTHER -> "report"
Baseline == {"setup", "build", "test", "copycheck"}

VARIABLES stage, signal, inner, outcome, signalBeforeFailure

vars == <<stage, signal, inner, outcome, signalBeforeFailure>>

Init ==
  /\ stage = "setup"
  /\ signal = FALSE
  /\ inner = "none"
  /\ outcome = "none"
  /\ signalBeforeFailure = FALSE

ReceiveSignal ==
  /\ ~signal
  /\ stage # "done"
  /\ signal' = TRUE
  /\ UNCHANGED <<stage, inner, outcome, signalBeforeFailure>>

\* A baseline step passes (not while a signal stops its command, except for setup checks)
StepPasses ==
  /\ stage \in Baseline
  /\ (signal => stage = "setup")
  /\ stage' = Next_(stage)
  /\ UNCHANGED <<signal, inner, outcome, signalBeforeFailure>>

\* A baseline step fails: on its own, or because a signal stopped its command
StepFails ==
  /\ stage \in Baseline
  /\ stage' = "report"
  /\ inner' = "baseline-failed"
  /\ signalBeforeFailure' = signal
  /\ UNCHANGED <<signal, outcome>>

MutantsEnd ==
  /\ stage = "mutants"
  /\ stage' = "report"
  /\ inner' = IF signal THEN "interrupted" ELSE "complete"
  /\ UNCHANGED <<signal, outcome, signalBeforeFailure>>

\* The wrapper (tmt_run_analyze): a baseline failure with a signal received is an interrupted run
Report ==
  /\ stage = "report"
  /\ stage' = "done"
  /\ outcome' = IF inner = "baseline-failed" /\ signal THEN "interrupted" ELSE inner
  /\ UNCHANGED <<signal, inner, signalBeforeFailure>>

Done == stage = "done" /\ UNCHANGED vars

Next == ReceiveSignal \/ StepPasses \/ StepFails \/ MutantsEnd \/ Report \/ Done

Spec == Init /\ [][Next]_vars /\ WF_vars(StepPasses \/ StepFails \/ MutantsEnd \/ Report)

TypeOK ==
  /\ stage \in Stages
  /\ signal \in BOOLEAN
  /\ inner \in {"none", "baseline-failed", "interrupted", "complete"}
  /\ outcome \in {"none", "baseline-failed", "interrupted", "complete"}
  /\ signalBeforeFailure \in BOOLEAN

\* Interrupted only when a signal was received
InterruptedHasSignal == outcome = "interrupted" => signal

\* A signal that stopped a baseline step is never reported as a baseline failure
SignalNotBaselineFailure == (stage = "done" /\ signalBeforeFailure) => outcome = "interrupted"

\* Without a signal, a failing baseline step is reported as one
FailureWithoutSignal == (stage = "done" /\ inner = "baseline-failed" /\ ~signal) => outcome = "baseline-failed"

\* With a signal received and the mutants not all judged, never complete
SignalNeverComplete == (stage = "done" /\ signal /\ inner # "complete") => outcome = "interrupted"

Terminates == <>(stage = "done")
=============================================================================
