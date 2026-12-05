---------------------------- MODULE RunnerLifecycle ----------------------------
EXTENDS Naturals

(*
  Models child process-group lifecycle for runner.c (F) and source_replay.c copy (L).
  Key safety properties:
    1. NoSignalAfterReap: kill(-pid, ...) is NEVER called once the child PID has been reaped
       (prevents signaling a reused PGID).
    2. NoOrphansAfterDone: When the runner returns, the child has been reaped and any
       timeout/interrupt cleanup has already signaled the process group while PID was valid.
    3. InterruptCancelsCopy: An interrupted copy transitions to canceled+reaped without
       hanging indefinitely.
*)

VARIABLES
  phase,        \* "init", "copying", "running", "done"
  childState,   \* "none", "alive", "zombie", "reaped"
  pgidValid,    \* BOOLEAN: TRUE while child is alive or zombie (unreaped), FALSE once reaped
  interrupted,  \* BOOLEAN: SIGINT/SIGTERM arrived
  timedOut,     \* BOOLEAN: timeout expired
  sentTerm,     \* BOOLEAN: SIGTERM sent to -pid
  sentKill,     \* BOOLEAN: SIGKILL sent to -pid
  badSignal     \* BOOLEAN: TRUE if kill(-pid, ...) was attempted when ~pgidValid

vars == <<phase, childState, pgidValid, interrupted, timedOut, sentTerm, sentKill, badSignal>>

Init ==
  /\ phase = "init"
  /\ childState = "none"
  /\ pgidValid = FALSE
  /\ interrupted = FALSE
  /\ timedOut = FALSE
  /\ sentTerm = FALSE
  /\ sentKill = FALSE
  /\ badSignal = FALSE

SpawnCopy ==
  /\ phase = "init"
  /\ phase' = "copying"
  /\ childState' = "alive"
  /\ pgidValid' = TRUE
  /\ UNCHANGED <<interrupted, timedOut, sentTerm, sentKill, badSignal>>

SpawnTest ==
  /\ phase = "init"
  /\ phase' = "running"
  /\ childState' = "alive"
  /\ pgidValid' = TRUE
  /\ UNCHANGED <<interrupted, timedOut, sentTerm, sentKill, badSignal>>

ChildExits ==
  /\ childState = "alive"
  /\ childState' = "zombie"
  /\ UNCHANGED <<phase, pgidValid, interrupted, timedOut, sentTerm, sentKill, badSignal>>

ArriveInterrupt ==
  /\ phase \in {"copying", "running"}
  /\ ~interrupted
  /\ interrupted' = TRUE
  /\ UNCHANGED <<phase, childState, pgidValid, timedOut, sentTerm, sentKill, badSignal>>

ArriveTimeout ==
  /\ phase = "running"
  /\ ~timedOut
  /\ timedOut' = TRUE
  /\ UNCHANGED <<phase, childState, pgidValid, interrupted, sentTerm, sentKill, badSignal>>

\* Send SIGTERM to process group while child is still unreaped (alive or zombie)
SendTerm ==
  /\ phase \in {"copying", "running"}
  /\ (interrupted \/ timedOut)
  /\ ~sentTerm
  /\ childState \in {"alive", "zombie"}
  /\ sentTerm' = TRUE
  /\ badSignal' = (badSignal \/ ~pgidValid)
  /\ UNCHANGED <<phase, childState, pgidValid, interrupted, timedOut, sentKill>>

\* Send SIGKILL to process group while child is still unreaped (waitid WNOWAIT detected zombie, or grace elapsed)
SendKillBeforeReap ==
  /\ phase \in {"copying", "running"}
  /\ (sentTerm \/ interrupted)
  /\ ~sentKill
  /\ childState \in {"alive", "zombie"}
  /\ sentKill' = TRUE
  /\ childState' = "zombie"
  /\ badSignal' = (badSignal \/ ~pgidValid)
  /\ UNCHANGED <<phase, pgidValid, interrupted, timedOut, sentTerm>>

\* Reap zombie child via waitpid; PGID becomes invalid immediately upon reap
ReapChild ==
  /\ phase \in {"copying", "running"}
  /\ childState = "zombie"
  /\ (sentTerm \/ interrupted) => sentKill
  /\ childState' = "reaped"
  /\ pgidValid' = FALSE
  /\ phase' = "done"
  /\ UNCHANGED <<interrupted, timedOut, sentTerm, sentKill, badSignal>>

Next ==
  \/ SpawnCopy
  \/ SpawnTest
  \/ ChildExits
  \/ ArriveInterrupt
  \/ ArriveTimeout
  \/ SendTerm
  \/ SendKillBeforeReap
  \/ ReapChild

Spec ==
  /\ Init
  /\ [][Next]_vars
  /\ WF_vars(\E dummy \in {0} : SendTerm \/ SendKillBeforeReap \/ ReapChild)

TypeOK ==
  /\ phase \in {"init", "copying", "running", "done"}
  /\ childState \in {"none", "alive", "zombie", "reaped"}
  /\ pgidValid \in BOOLEAN
  /\ interrupted \in BOOLEAN
  /\ timedOut \in BOOLEAN
  /\ sentTerm \in BOOLEAN
  /\ sentKill \in BOOLEAN
  /\ badSignal \in BOOLEAN

NoSignalAfterReap == ~badSignal

PgidMatchesUnreaped == pgidValid <=> (childState \in {"alive", "zombie"})

CleanCleanupOnDone ==
  (phase = "done") =>
    /\ childState = "reaped"
    /\ ~pgidValid
    /\ ((sentTerm \/ interrupted) => sentKill)

InterruptTerminates ==
  (interrupted /\ phase \in {"copying", "running"}) ~> (phase = "done")

=============================================================================
