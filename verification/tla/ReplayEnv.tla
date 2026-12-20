---- MODULE ReplayEnv ----
EXTENDS Naturals
Workers == {1,2}
VARIABLES pending, child
vars == <<pending, child>>
Empty == [w \in Workers |-> 0]
Init == pending = Empty /\ child = Empty
Prepare(w) ==
    /\ pending[w] = 0
    /\ \E kind \in {"baseline", "control", "mutant"} :
         pending' = [pending EXCEPT ![w] = kind]
    /\ UNCHANGED child
Launch(w) ==
    /\ pending[w] # 0 /\ child[w] = 0
    /\ child' = [child EXCEPT ![w] = IF pending[w] = "mutant" THEN w ELSE "clean"]
    /\ UNCHANGED pending
Finish(w) ==
    /\ child[w] # 0
    /\ child' = [child EXCEPT ![w] = 0]
    /\ pending' = [pending EXCEPT ![w] = 0]
Next == \E w \in Workers : Prepare(w) \/ Launch(w) \/ Finish(w)
Isolated == \A w \in Workers : child[w] # 0 =>
    IF pending[w] \in {"baseline","control"} THEN child[w] = "clean" ELSE child[w] = w
====
