----------------------- MODULE ReplayAccounting -----------------------
EXTENDS Naturals, FiniteSets
VARIABLES done, timed, incomplete
vars == <<done, timed, incomplete>>
Trials == {"probe", "source"} \X {"pass", "timeout", "timeout-killed", "error"}
Init == /\ done = {} /\ timed = 0 /\ incomplete = 0
Finish(t) ==
    /\ t \in Trials \ done
    /\ done' = done \cup {t}
    /\ timed' = timed + (IF t[2] \in {"timeout", "timeout-killed"} THEN 1 ELSE 0)
    /\ incomplete' = incomplete + (IF t[2] \in {"timeout", "error"} THEN 1 ELSE 0)
Next == \E t \in Trials : Finish(t)
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)
Counts == /\ timed = Cardinality({t \in done : t[2] = "timeout" \/ t[2] = "timeout-killed"})
          /\ incomplete = Cardinality({t \in done : t[2] = "timeout" \/ t[2] = "error"})
AllCounted == <>(done = Trials /\ timed = 4 /\ incomplete = 4)
=======================================================================
