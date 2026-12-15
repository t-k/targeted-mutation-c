---- MODULE SourceMargin ----
VARIABLES phase, valid, guarded, copies
Init == /\ phase = "read" /\ valid \in BOOLEAN /\ guarded \in BOOLEAN /\ copies = {}
Next == \/ /\ phase = "read" /\ phase' = IF valid THEN "form" ELSE "reject"
           /\ UNCHANGED <<valid, guarded, copies>>
        \/ /\ phase = "form" /\ phase' = IF guarded THEN "build" ELSE "skip"
           /\ UNCHANGED <<valid, guarded, copies>>
        \/ /\ phase = "build" /\ phase' = "test" /\ copies' = {1,2}
           /\ UNCHANGED <<valid, guarded>>
Safe == phase = "test" => valid /\ guarded /\ copies = {1,2}
====
