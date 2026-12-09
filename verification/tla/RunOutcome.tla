---------------------------- MODULE RunOutcome ----------------------------
(*
 * How an analyze run's outcome is decided when a stop signal and a failing step can each happen
 * at any stage (src/c/campaign.c tmt_run_analyze and its inner run).
 *
 * The inner run stops at the first failing step of the baseline stages (setup checks, the
 * baseline build, the baseline test, the copy check), reporting baseline-failed. A signal usually
 * makes the running command fail, but a command may also trap it and exit 0, so a step may pass
 * after a signal too; the run then goes on and may end incomplete (no trace) instead of noticing
 * the signal. The wrapper therefore reports any run that received a signal as interrupted.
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

\* A baseline step passes (also after a signal, when its command traps it and exits 0)
StepPasses ==
  /\ stage \in Baseline
  /\ stage' = Next_(stage)
  /\ UNCHANGED <<signal, inner, outcome, signalBeforeFailure>>

\* A baseline step fails: on its own, or because a signal stopped its command
StepFails ==
  /\ stage \in Baseline
  /\ stage' = "report"
  /\ inner' = "baseline-failed"
  /\ signalBeforeFailure' = signal
  /\ UNCHANGED <<signal, outcome>>

\* The mutant stage ends complete, or incomplete (a trace missing); one that saw the signal stops
\* as interrupted, but a signal that came before it may go unnoticed there
MutantsEnd ==
  /\ stage = "mutants"
  /\ stage' = "report"
  /\ inner' \in (IF signal THEN {"interrupted", "incomplete"} ELSE {"complete", "incomplete"})
  /\ UNCHANGED <<signal, outcome, signalBeforeFailure>>

\* The wrapper (tmt_run_analyze): a run that received a signal is an interrupted run
Report ==
  /\ stage = "report"
  /\ stage' = "done"
  /\ outcome' = IF signal THEN "interrupted" ELSE inner
  /\ UNCHANGED <<signal, inner, signalBeforeFailure>>

Done == stage = "done" /\ UNCHANGED vars

Next == ReceiveSignal \/ StepPasses \/ StepFails \/ MutantsEnd \/ Report \/ Done

Spec == Init /\ [][Next]_vars /\ WF_vars(StepPasses \/ StepFails \/ MutantsEnd \/ Report)

TypeOK ==
  /\ stage \in Stages
  /\ signal \in BOOLEAN
  /\ inner \in {"none", "baseline-failed", "interrupted", "complete", "incomplete"}
  /\ outcome \in {"none", "baseline-failed", "interrupted", "complete", "incomplete"}
  /\ signalBeforeFailure \in BOOLEAN

\* Interrupted only when a signal was received
InterruptedHasSignal == outcome = "interrupted" => signal

\* A signal that stopped a baseline step is never reported as a baseline failure
SignalNotBaselineFailure == (stage = "done" /\ signalBeforeFailure) => outcome = "interrupted"

\* Without a signal, a failing baseline step is reported as one
FailureWithoutSignal == (stage = "done" /\ inner = "baseline-failed" /\ ~signal) => outcome = "baseline-failed"

\* A run that received a signal is reported interrupted, whatever its inner result
SignalIsInterrupted == (stage = "done" /\ signal) => outcome = "interrupted"

Terminates == <>(stage = "done")
=============================================================================
