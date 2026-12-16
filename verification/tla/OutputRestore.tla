---- MODULE OutputRestore ----
\* One program path during a run: what --restore-outputs saves before a link and puts back at the end.
\* "partial" is what a link left that failed, or whose output could not be recorded; with no program there before, it stays as after any build.
\* A link is logged before it starts and after it ends; an interrupt can stop it in between.
VARIABLES path, first, saved, log, instr, linking, done,
  base \* what stood at the path when the last link began
vars == <<path, first, saved, log, instr, linking, done, base>>
Init == /\ path \in {"none", "plain", "instrumented-before"} /\ first = path
        /\ saved = "none" /\ log = "none" /\ instr = FALSE /\ linking = FALSE /\ done = FALSE /\ base = path
Begin == /\ ~done /\ ~linking /\ linking' = TRUE
         /\ saved' = IF saved = "none" /\ path \in {"plain", "foreign"} THEN path ELSE saved
         /\ log' = IF path = "none" /\ saved = "none" THEN log ELSE "begin"
         \* the next output is another file (inode, time) than the one standing there
         /\ base' = IF path = "instrumented" THEN "earlier" ELSE path
         /\ UNCHANGED <<path, first, instr, done>>
\* The linker deletes its output, then writes it piece by piece
Work == /\ ~done /\ linking /\ path' \in {"none", "partial"} /\ UNCHANGED <<first, saved, log, instr, linking, done, base>>
Linked == /\ ~done /\ linking /\ path' = "instrumented" /\ instr' = FALSE \* a new file: not the one an earlier link recorded
          /\ UNCHANGED <<first, saved, log, linking, done, base>>
\* The output is recorded first, the end of the link after it
Record == /\ ~done /\ linking /\ path = "instrumented" /\ instr' = TRUE
          /\ UNCHANGED <<path, first, saved, log, linking, done, base>>
Succeed == /\ ~done /\ linking /\ path = "instrumented" /\ instr /\ linking' = FALSE /\ log' = "ok"
           /\ UNCHANGED <<path, first, saved, instr, done, base>>
Unrecorded == /\ ~done /\ linking /\ path = "instrumented" /\ ~instr /\ linking' = FALSE
              \* what is logged is the file the link left, even when another one took its place
              /\ path' \in {"partial", "foreign"} /\ log' = "failed" /\ UNCHANGED <<first, saved, instr, done, base>>
\* Also recorded first: a command may link and then fail a later step (signing)
Fail == /\ ~done /\ linking /\ (path = "instrumented" => instr) /\ linking' = FALSE /\ log' = (IF path = "partial" THEN "failed" ELSE "ok")
        /\ UNCHANGED <<path, first, saved, instr, done, base>>
\* When the end cannot be logged either, the link fails and the run ends as after an interrupt: linking stays TRUE.
Rewrite == /\ ~done /\ ~linking /\ path' = "foreign" /\ UNCHANGED <<first, saved, log, instr, linking, done, base>>
\* Also while a link runs: an interrupt stops the build
Settle ==
  LET left == IF instr /\ path = "instrumented" THEN "none" ELSE path
      ours == (log = "begin" /\ linking /\ path # base) \/ path = "partial"
  IN /\ ~done /\ done' = TRUE
     /\ path' = IF saved # "none" /\ (left = "none" \/ ours) THEN saved ELSE left
     /\ UNCHANGED <<first, saved, log, instr, linking, base>>
Next == Begin \/ Work \/ Linked \/ Record \/ Succeed \/ Unrecorded \/ Fail \/ Rewrite \/ Settle
Safe == /\ saved \notin {"instrumented", "instrumented-before", "partial"}
        \* An interrupt before the record leaves the output only where no program stood
        /\ (done /\ path = "instrumented") => (linking /\ saved = "none")
        \* The user's program is there again unless something else wrote the path
        /\ (done /\ first = "plain") => path \in {"plain", "foreign"}
\* What something else wrote stays
Kept == [][(Settle /\ path = "foreign") => path' = "foreign"]_vars
====
