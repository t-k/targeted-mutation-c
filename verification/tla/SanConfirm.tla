---------------------- MODULE SanConfirm ----------------------
EXTENDS Naturals, FiniteSets
VARIABLES phase, failures
vars == <<phase, failures>>
Ids == 1..3
At(p) == {i \in Ids : phase[i] = p}
Init == /\ phase = [i \in Ids |-> "queued"]
        /\ failures = [i \in Ids |-> 0]
Start(i) ==
  /\ i \in At("queued")
  /\ Cardinality(At("running")) < 2
  /\ phase' = [phase EXCEPT ![i] = "running"]
  /\ UNCHANGED failures
Confirm(i) ==
  /\ i \in At("pending")
  /\ At("queued") \cup At("running") \cup At("retry") = {}
  /\ phase' = [phase EXCEPT ![i] = "retry"]
  /\ UNCHANGED failures
Finish(i) ==
  /\ i \in At("running") \cup At("retry")
  /\ \/ /\ phase' = [phase EXCEPT ![i] = "preserved"]
        /\ UNCHANGED failures
     \/ /\ phase' = [phase EXCEPT ![i] = IF @ = "retry" THEN "killed" ELSE "pending"]
        /\ failures' = [failures EXCEPT ![i] = @ + 1]
Next == \E i \in Ids : Start(i) \/ Confirm(i) \/ Finish(i)
Spec == Init /\ [][Next]_vars
Isolated == /\ Cardinality(At("running")) <= 2
            /\ Cardinality(At("retry")) <= 1
            /\ At("retry") # {} => At("running") \cup At("queued") = {}
Confirmed == \A i \in Ids : (phase[i] = "killed") <=> (failures[i] = 2)
CompletedCount == Cardinality(At("preserved") \cup At("killed"))
RunningCount == Cardinality(At("running") \cup At("retry"))
PendingCount == Cardinality(At("pending") \cup At("retry"))
WaitingCount == Cardinality(Ids) - CompletedCount - RunningCount
RemainingCount == Cardinality(Ids) - CompletedCount
Confirming == At("retry") # {}
SerialRem == IF Confirming THEN RemainingCount ELSE PendingCount
ParallelRem == IF Confirming THEN 0 ELSE RemainingCount - PendingCount
ProgressAccounting ==
  /\ CompletedCount + RunningCount <= Cardinality(Ids)
  /\ WaitingCount = Cardinality(At("queued") \cup At("pending"))
  /\ PendingCount <= RemainingCount
  /\ ParallelRem + SerialRem = RemainingCount
  /\ (~Confirming) => ParallelRem = Cardinality(At("queued") \cup At("running"))
===============================================================
