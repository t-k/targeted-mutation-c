------------------------- MODULE SharedTmpdir -------------------------
EXTENDS FiniteSets
VARIABLES phase, shared, inside, rebuild, built
Workers == {"one", "two"}
vars == <<phase, shared, inside, rebuild, built>>
Init == /\ phase = [w \in Workers |-> "ready"]
        /\ built = FALSE
        /\ shared \in BOOLEAN
        /\ inside \in BOOLEAN
        /\ rebuild \in BOOLEAN
Active == {w \in Workers: phase[w] \in {"copy", "run"}}
Build == /\ ~built /\ built' = TRUE
         /\ inside' \in BOOLEAN
         /\ UNCHANGED <<phase, shared, rebuild>>
Start(w) == /\ phase[w] = "ready"
            /\ (shared /\ inside /\ rebuild) => Active = {}
            /\ phase' = [phase EXCEPT ![w] = IF rebuild THEN "copy" ELSE "run"]
Advance(w) == /\ w \in Active
              /\ phase' = [phase EXCEPT ![w] = IF @ = "copy" THEN "run" ELSE "done"]
Next == Build \/ (built /\ (\E w \in Workers: Start(w) \/ Advance(w))
                        /\ UNCHANGED <<shared, inside, rebuild, built>>)
Spec == Init /\ [][Next]_vars
NoRace == shared /\ inside => ~\E a, b \in Workers: phase[a] = "copy" /\ phase[b] = "run"
=============================================================================
