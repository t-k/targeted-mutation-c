---- MODULE ReplayEnv ----
EXTENDS Naturals
Workers == {"one","two"}
VARIABLES pending, child
vars == <<pending, child>>
Empty == [w \in Workers |-> "idle"]
Init == pending = Empty /\ child = Empty
Prepare(w) ==
    /\ pending[w] = "idle"
    /\ \E kind \in {"baseline", "control", "mutant"} :
         pending' = [pending EXCEPT ![w] = kind]
    /\ UNCHANGED child
Launch(w) ==
    /\ pending[w] # "idle" /\ child[w] = "idle"
    /\ child' = [child EXCEPT ![w] = IF pending[w] = "mutant" THEN w ELSE "clean"]
    /\ UNCHANGED pending
Finish(w) ==
    /\ child[w] # "idle"
    /\ child' = [child EXCEPT ![w] = "idle"]
    /\ pending' = [pending EXCEPT ![w] = "idle"]
Next == \E w \in Workers : Prepare(w) \/ Launch(w) \/ Finish(w)
Isolated == \A w \in Workers : child[w] # "idle" =>
    IF pending[w] \in {"baseline","control"} THEN child[w] = "clean" ELSE child[w] = w
====
