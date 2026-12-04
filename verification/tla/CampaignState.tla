---------------------------- MODULE CampaignState ----------------------------
EXTENDS Integers, FiniteSets

CONSTANTS Mutants, MaxWorkers

ASSUME Mutants # {} /\ MaxWorkers \in Nat /\ MaxWorkers >= 1

(*
  States of each mutant in the campaign:
  - "pending": not started
  - "running": currently executing in a worker process group
  - "killed", "survived", "unreached", "incomplete": terminal verdicts
  - "unevaluated": left unexecuted because campaign was interrupted
*)
Verdicts == {"killed", "survived", "unreached", "incomplete"}

VARIABLES
  mState,         \* [Mutants -> {"pending", "running", "unevaluated"} \cup Verdicts]
  activeWorkers,  \* SUBSET Mutants (currently spawned process groups)
  checkpoint,     \* [Mutants -> Verdicts \cup {"none"}]
  interrupted,    \* BOOLEAN (SIGINT / SIGTERM received)
  reportFlushed,  \* BOOLEAN (final or partial report written)
  baselineWritten \* BOOLEAN (--write-baseline executed)

vars == <<mState, activeWorkers, checkpoint, interrupted, reportFlushed, baselineWritten>>

Init ==
  /\ mState = [m \in Mutants |-> "pending"]
  /\ activeWorkers = {}
  /\ checkpoint = [m \in Mutants |-> "none"]
  /\ interrupted = FALSE
  /\ reportFlushed = FALSE
  /\ baselineWritten = FALSE

StartWorker(m) ==
  /\ ~interrupted
  /\ ~reportFlushed
  /\ mState[m] = "pending"
  /\ Cardinality(activeWorkers) < MaxWorkers
  /\ mState' = [mState EXCEPT ![m] = "running"]
  /\ activeWorkers' = activeWorkers \cup {m}
  /\ UNCHANGED <<checkpoint, interrupted, reportFlushed, baselineWritten>>

FinishWorker(m, v) ==
  /\ ~reportFlushed
  /\ m \in activeWorkers
  /\ v \in Verdicts
  /\ mState' = [mState EXCEPT ![m] = v]
  /\ activeWorkers' = activeWorkers \ {m}
  /\ checkpoint' = [checkpoint EXCEPT ![m] = v]
  /\ UNCHANGED <<interrupted, reportFlushed, baselineWritten>>

ReceiveSignal ==
  /\ ~interrupted
  /\ ~reportFlushed
  /\ interrupted' = TRUE
  /\ UNCHANGED <<mState, activeWorkers, checkpoint, reportFlushed, baselineWritten>>

ReapWorkerOnInterrupt(m) ==
  /\ interrupted
  /\ ~reportFlushed
  /\ m \in activeWorkers
  /\ activeWorkers' = activeWorkers \ {m}
  /\ mState' = [mState EXCEPT ![m] = "unevaluated"]
  /\ UNCHANGED <<checkpoint, interrupted, reportFlushed, baselineWritten>>

FlushReport ==
  /\ ~reportFlushed
  /\ activeWorkers = {}
  /\ (interrupted \/ (\A m \in Mutants : mState[m] \in Verdicts))
  /\ mState' = [m \in Mutants |-> IF mState[m] = "pending" THEN "unevaluated" ELSE mState[m]]
  /\ reportFlushed' = TRUE
  /\ UNCHANGED <<activeWorkers, checkpoint, interrupted, baselineWritten>>

WriteBaseline ==
  /\ reportFlushed
  /\ ~baselineWritten
  /\ ~interrupted
  /\ \A m \in Mutants : mState[m] \in Verdicts /\ mState[m] # "incomplete"
  /\ \E m \in Mutants : mState[m] \in {"killed", "survived"}
  /\ baselineWritten' = TRUE
  /\ UNCHANGED <<mState, activeWorkers, checkpoint, interrupted, reportFlushed>>

Next ==
  \/ \E m \in Mutants : StartWorker(m)
  \/ \E m \in Mutants, v \in Verdicts : FinishWorker(m, v)
  \/ ReceiveSignal
  \/ \E m \in Mutants : ReapWorkerOnInterrupt(m)
  \/ FlushReport
  \/ WriteBaseline

Spec == Init /\ [][Next]_vars

\* Safety Invariants:
\* 1. Active worker bound never exceeded
WorkerBound == Cardinality(activeWorkers) <= MaxWorkers

\* 2. Every active worker is in "running" state and vice versa
ActiveMatchesRunning ==
  \A m \in Mutants : (m \in activeWorkers) <=> (mState[m] = "running")

\* 3. No orphan worker processes remain after report is flushed
NoOrphansAfterFlush ==
  reportFlushed => activeWorkers = {}

\* 4. Checkpoint never records non-terminal state and always agrees with terminal verdicts
CheckpointSound ==
  \A m \in Mutants :
    checkpoint[m] # "none" => (mState[m] = checkpoint[m] /\ mState[m] \in Verdicts)

\* 5. Baseline is never written if interrupted, incomplete, or all-unreached
BaselineSafety ==
  baselineWritten =>
    /\ reportFlushed
    /\ ~interrupted
    /\ \A m \in Mutants : mState[m] \in Verdicts /\ mState[m] # "incomplete"
    /\ \E m \in Mutants : mState[m] \in {"killed", "survived"}

TypeOK ==
  /\ activeWorkers \subseteq Mutants
  /\ interrupted \in BOOLEAN
  /\ reportFlushed \in BOOLEAN
  /\ baselineWritten \in BOOLEAN

=============================================================================
