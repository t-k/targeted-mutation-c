---- MODULE OutputRestore ----
\* One program path during a run: what --restore-outputs saves before a link and puts back at the end.
\* A link is logged before it starts and after it ends; an interrupt can stop it in between.
VARIABLES path, first, saved, log, instr, linking, done
vars == <<path, first, saved, log, instr, linking, done>>
Init == /\ path \in {"none", "plain", "instrumented-before"} /\ first = path
        /\ saved = "none" /\ log = "none" /\ instr = FALSE /\ linking = FALSE /\ done = FALSE
Begin == /\ ~done /\ ~linking /\ linking' = TRUE
         /\ saved' = IF saved = "none" /\ path \in {"plain", "foreign"} THEN path ELSE saved
         /\ log' = IF path = "none" THEN log ELSE "begin"
         /\ UNCHANGED <<path, first, instr, done>>
\* The linker deletes its output, then writes it piece by piece
Work == /\ ~done /\ linking /\ path' \in {"none", "partial"} /\ UNCHANGED <<first, saved, log, instr, linking, done>>
Succeed == /\ ~done /\ linking /\ linking' = FALSE /\ path' = "instrumented" /\ instr' = TRUE
           /\ log' = "ok" /\ UNCHANGED <<first, saved, done>>
Fail == /\ ~done /\ linking /\ linking' = FALSE /\ log' = "failed" /\ UNCHANGED <<path, first, saved, instr, done>>
Rewrite == /\ ~done /\ ~linking /\ path' = "foreign" /\ UNCHANGED <<first, saved, log, instr, linking, done>>
\* Also while a link runs: an interrupt stops the build
Settle ==
  LET left == IF instr /\ path = "instrumented" THEN "none" ELSE path
      ours == (log = "begin" /\ linking) \/ (log = "failed" /\ path = "partial")
  IN /\ ~done /\ done' = TRUE
     /\ path' = IF saved # "none" /\ (left = "none" \/ ours) THEN saved ELSE left
     /\ UNCHANGED <<first, saved, log, instr, linking>>
Next == Begin \/ Work \/ Succeed \/ Fail \/ Rewrite \/ Settle
Safe == /\ saved \notin {"instrumented", "instrumented-before", "partial"}
        /\ done => path # "instrumented"
        \* The user's program is there again unless something else wrote the path
        /\ (done /\ first = "plain") => path \in {"plain", "foreign"}
\* What something else wrote stays
Kept == [][(Settle /\ path = "foreign") => path' = "foreign"]_vars
====
