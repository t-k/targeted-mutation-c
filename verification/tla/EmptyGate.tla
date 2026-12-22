---- MODULE EmptyGate ----
CONSTANT SkipEmptyGate
VARIABLES phase, empty, gate, diagnostic, fatal, tested
Init == /\ phase = "scan"
        /\ empty \in BOOLEAN /\ gate \in BOOLEAN /\ diagnostic \in BOOLEAN /\ fatal \in BOOLEAN
        /\ tested = FALSE
Next == /\ UNCHANGED <<empty, gate, diagnostic, fatal>>
        /\ CASE phase = "scan" -> /\ phase' = IF fatal THEN "error" ELSE IF empty /\ gate /\ ~diagnostic /\ ~SkipEmptyGate THEN "empty" ELSE "baseline"
                                  /\ UNCHANGED tested
              [] phase = "baseline" -> /\ tested' = TRUE
                                       /\ phase' = "report"
              [] OTHER -> UNCHANGED <<phase, tested>>
Safe == /\ (phase = "empty" => empty /\ gate /\ ~diagnostic /\ ~fatal /\ ~tested)
        /\ (phase = "report" => tested /\ ~fatal /\ (diagnostic \/ ~empty \/ ~gate))
        /\ (phase = "error" => fatal)
====
