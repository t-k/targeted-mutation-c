------------------------ MODULE CheckpointMode ------------------------
VARIABLES mode, saved, verdict, phase
vars == <<mode, saved, verdict, phase>>
Modes == SUBSET {"user", "group", "other"}
Outcome(m) == IF "user" \in m THEN "survived" ELSE "killed"
Init == /\ mode \in Modes
        /\ saved = mode
        /\ verdict = Outcome(mode)
        /\ phase = "idle"
Change == /\ phase = "idle"
          /\ mode' \in Modes
          /\ UNCHANGED <<saved, verdict, phase>>
Resume == /\ phase = "idle"
          /\ phase' = IF mode = saved THEN "reuse" ELSE "reject"
          /\ UNCHANGED <<mode, saved, verdict>>
Reset == /\ phase = "reject"
         /\ saved' = mode
         /\ verdict' = Outcome(mode)
         /\ phase' = "idle"
         /\ UNCHANGED mode
Finish == /\ phase \in {"reject", "reuse"}
          /\ phase' = "idle"
          /\ UNCHANGED <<mode, saved, verdict>>
Spec == Init /\ [][Change \/ Resume \/ Reset \/ Finish]_vars
Sound == /\ (phase = "reuse" => (mode = saved /\ verdict = Outcome(mode)))
         /\ (phase = "reject" => mode # saved)
         /\ verdict = Outcome(saved)
=======================================================================
