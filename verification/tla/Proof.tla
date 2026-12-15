---- MODULE Proof ----
EXTENDS Naturals
VARIABLES phase, eligible, clean, failures
Init == /\ phase = "select" /\ eligible \in BOOLEAN /\ clean \in BOOLEAN /\ failures = 0
Next == /\ UNCHANGED <<eligible, clean>>
        /\ \/ /\ phase = "select" /\ phase' = IF eligible THEN "baseline" ELSE "keep"
              /\ UNCHANGED failures
           \/ /\ phase = "baseline" /\ phase' = IF clean THEN "trial" ELSE "stop"
              /\ UNCHANGED failures
           \/ /\ phase \in {"trial","confirm"}
              /\ \/ /\ phase' = "keep" /\ UNCHANGED failures
                 \/ /\ phase' = IF phase = "trial" THEN "confirm" ELSE "kill"
                    /\ failures' = failures + 1
Safe == (phase = "kill") <=> (eligible /\ clean /\ failures = 2)
====
