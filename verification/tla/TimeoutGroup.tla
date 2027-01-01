--------------------------- MODULE TimeoutGroup ---------------------------
EXTENDS Naturals
CONSTANT Escalate
VARIABLES stage, shell, child, grace
vars == <<stage, shell, child, grace>>
Init == /\ stage = "running" /\ shell = TRUE /\ child = TRUE /\ grace = 2
Term == /\ stage = "running"
        /\ stage' = "term" /\ shell' \in BOOLEAN
        /\ UNCHANGED <<child, grace>>
Wait == /\ stage = "term" /\ grace > 0
        /\ grace' = grace - 1 /\ shell' \in {FALSE, shell}
        /\ UNCHANGED <<stage, child>>
Kill == /\ stage = "term" /\ grace = 0
        /\ stage' = "killed" /\ shell' = FALSE
        /\ child' = (child /\ ~(Escalate \/ shell))
        /\ UNCHANGED grace
Reap == /\ stage = "killed" /\ stage' = "timeout"
        /\ UNCHANGED <<shell, child, grace>>
Next == Term \/ Wait \/ Kill \/ Reap
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)
NoOrphan == stage = "timeout" => ~shell /\ ~child
Bounded == <>(stage = "timeout")
=============================================================================
