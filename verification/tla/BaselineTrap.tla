-------------------------- MODULE BaselineTrap --------------------------
CONSTANT StartChildAfterReady
VARIABLES phase, term
Init == /\ phase = "install"
        /\ term = "absent"

Next == \/ /\ phase = "install"
           /\ phase' = "ready"
           /\ UNCHANGED term
        \/ /\ phase = "ready"
           /\ phase' = IF StartChildAfterReady THEN "launch" ELSE "sleep"
           /\ UNCHANGED term
        \/ /\ phase = "launch"
           /\ phase' = "sleep"
           /\ UNCHANGED term
        \/ /\ phase \in {"ready", "launch", "sleep"}
           /\ term = "absent"
           /\ term' = "pending"
           /\ UNCHANGED phase
        \/ /\ term = "pending"
           /\ phase' = "done"
           \* A shell starting a child can defer the trap past the runner's grace period.
           /\ term' = IF phase = "launch" THEN "missed" ELSE "trapped"

TrapObserved == phase = "done" => term = "trapped"
=========================================================================
