---- MODULE BaselineLogPublish ----
CONSTANT SkipRecheck
VARIABLES stage, target, interrupted
Init == /\ stage = "writing"
        /\ target = "safe"
        /\ interrupted = FALSE
Next == \/ /\ stage = "writing"
           /\ target' \in {"safe", "collision", "special"}
           /\ interrupted' \in BOOLEAN
           /\ stage' \in {"ready", "discarded"}
        \/ /\ stage = "ready"
           /\ stage' = IF SkipRecheck \/ (target = "safe" /\ ~interrupted)
                       THEN "published" ELSE "discarded"
           /\ UNCHANGED <<target, interrupted>>
Safe == stage = "published" => (target = "safe" /\ ~interrupted)
====
