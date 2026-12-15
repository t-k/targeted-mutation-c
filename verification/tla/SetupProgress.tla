---- MODULE SetupProgress ----
EXTENDS Naturals
VARIABLES done, shown, quiet, disabled, repeats, hints
vars == <<done, shown, quiet, disabled, repeats, hints>>
Init == /\ done = 0 /\ shown = 0 /\ repeats = 0 /\ hints = 0
        /\ quiet \in BOOLEAN /\ disabled \in BOOLEAN
Next == /\ UNCHANGED <<quiet, disabled>>
        /\ \/ /\ done < 3
              /\ done' = done + 1
              /\ UNCHANGED <<shown, repeats, hints>>
           \/ /\ done < 3 /\ ~quiet /\ ~disabled
              /\ shown' = done + 1
              /\ UNCHANGED <<done, repeats, hints>>
           \/ /\ done = 3 /\ repeats < 4
              /\ repeats' = repeats + 1
              /\ hints' = IF repeats = 1 /\ ~quiet THEN hints + 1 ELSE hints
              /\ UNCHANGED <<done, shown>>
Spec == Init /\ [][Next]_vars
Safe == /\ shown <= 3 /\ shown <= done + 1
        /\ ((quiet \/ disabled) => shown = 0)
        /\ hints = IF quiet \/ repeats < 2 THEN 0 ELSE 1
====
