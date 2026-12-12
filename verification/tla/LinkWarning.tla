-------------------- MODULE LinkWarning --------------------
EXTENDS Naturals
VARIABLES over, finished, marker
Workers == 1..3
vars == <<over, finished, marker>>
Init == /\ over \in SUBSET Workers
        /\ finished = {}
        /\ marker = FALSE
Finish(w) == /\ w \notin finished
             /\ marker' = (marker \/ w \in over)
             /\ finished' = finished \cup {w}
             /\ UNCHANGED over
Next == \E w \in Workers: Finish(w)
Spec == Init /\ [][Next]_vars
WarningPreserved == marker = ((over \cap finished) # {})
============================================================
