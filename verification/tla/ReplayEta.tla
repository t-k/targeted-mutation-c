----------------------------- MODULE ReplayEta -----------------------------
EXTENDS Naturals, Sequences, FiniteSets
CONSTANT Window
Tasks == 1..4
Workers == 1..2
VARIABLES pending, active, done, recent
vars == <<pending, active, done, recent>>
Init == /\ pending = Tasks
        /\ active = {}
        /\ done = <<>>
        /\ recent = <<>>
Start(t) == /\ t \in pending
            /\ Cardinality(active) < Cardinality(Workers)
            /\ pending' = pending \ {t}
            /\ active' = active \cup {t}
            /\ UNCHANGED <<done, recent>>
Finish(t) == /\ t \in active
             /\ active' = active \ {t}
             /\ done' = Append(done, t)
             /\ recent' = Append(IF Len(recent) = Window THEN Tail(recent) ELSE recent, t)
             /\ UNCHANGED pending
Next == \E t \in Tasks: Start(t) \/ Finish(t)
Spec == Init /\ [][Next]_vars
Remaining == Cardinality(Tasks) - Len(done)
Batches == (Remaining + Cardinality(Workers) - 1) \div Cardinality(Workers)
Snapshot == /\ Remaining = Cardinality(pending \cup active)
            /\ recent = SubSeq(done, IF Len(done) > Window THEN Len(done) - Window + 1 ELSE 1, Len(done))
            /\ Batches * Cardinality(Workers) >= Remaining
            /\ Batches * Cardinality(Workers) < Remaining + Cardinality(Workers)
=============================================================================
