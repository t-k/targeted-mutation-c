------------------------ MODULE CheckpointMode ------------------------
CONSTANTS IncludeMetadata, SkipSettings
VARIABLES current, saved, verdict, phase
vars == <<current, saved, verdict, phase>>
Inputs == [mode : SUBSET {"user", "group", "other"}, settings : BOOLEAN, metadata : BOOLEAN]
Outcome(i) == IF "user" \in i.mode THEN "survived" ELSE "killed"
Fingerprint(i) == <<i.mode, ~SkipSettings /\ i.settings, IncludeMetadata /\ i.metadata>>
Init == /\ current \in Inputs
        /\ saved = current
        /\ verdict = Outcome(current)
        /\ phase = "idle"
Change == /\ phase = "idle"
          /\ current' \in Inputs
          /\ UNCHANGED <<saved, verdict, phase>>
Resume == /\ phase = "idle"
          /\ phase' = IF Fingerprint(current) = Fingerprint(saved) THEN "reuse" ELSE "reject"
          /\ UNCHANGED <<current, saved, verdict>>
Reset == /\ phase = "reject"
         /\ saved' = current
         /\ verdict' = Outcome(current)
         /\ phase' = "idle"
         /\ UNCHANGED current
Finish == /\ phase \in {"reject", "reuse"}
          /\ phase' = "idle"
          /\ UNCHANGED <<current, saved, verdict>>
Spec == Init /\ [][Change \/ Resume \/ Reset \/ Finish]_vars
SameInputs == current.mode = saved.mode /\ current.settings = saved.settings
Sound == /\ (phase = "reuse" => (SameInputs /\ verdict = Outcome(current)))
         /\ (phase = "reject" => ~SameInputs)
         /\ verdict = Outcome(saved)
=======================================================================
