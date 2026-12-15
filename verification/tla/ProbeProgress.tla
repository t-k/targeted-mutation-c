---- MODULE ProbeProgress ----
EXTENDS Naturals, Sequences, FiniteSets
VARIABLES active, started, tick
Workers == {1, 2, 3}
vars == <<active, started, tick>>
Init == /\ active = <<>>
        /\ started = [w \in Workers |-> 0]
        /\ tick = 0
Start(w) == /\ started[w] = 0 /\ tick < 5
            /\ tick' = tick + 1
            /\ started' = [started EXCEPT ![w] = tick + 1]
            /\ active' = <<w>> \o active
Finish(w) == /\ started[w] > 0
             /\ started' = [started EXCEPT ![w] = 0]
             /\ active' = SelectSeq(active, LAMBDA x: x # w)
             /\ UNCHANGED tick
Next == \E w \in Workers: Start(w) \/ Finish(w)
Spec == Init /\ [][Next]_vars
Live == {w \in Workers: started[w] > 0}
Snapshot == /\ Len(active) = Cardinality(Live)
            /\ {active[i]: i \in DOMAIN active} = Live
            /\ \A w \in Live: started[active[Len(active)]] <= started[w]
====
