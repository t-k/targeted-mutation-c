---- MODULE OutputRestore ----
\* One program path during a run: what --restore-outputs saves before a link and puts back at the end.
\* "partial" is what a link left that failed, or whose output could not be recorded; with no program there before, it stays as after any build.
\* A link is logged before it starts and after it ends; an interrupt can stop it in between.
VARIABLES made, \* what the linker was seen to have left
  wrap, \* the linker ended, the rest of its command has not
  path, first, saved, log, instr, linking, done,
  base,    \* what stood at the path when the last link began
  unlogged, \* that link ended, and its end could not be logged: the build may go on
  doubt,   \* what stood there when the last link began may be what an unlogged one left
  aside,   \* what was moved out of the way at the end
  kept     \* the saved program was not put back, and its copy is named
vars == <<made, wrap, path, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
Init == /\ path \in {"none", "plain", "instrumented-before"} /\ first = path
        /\ saved = "none" /\ log = "none" /\ instr = FALSE /\ linking = FALSE /\ done = FALSE /\ base = path
        /\ made = "none" /\ wrap = FALSE /\ unlogged = FALSE /\ doubt = FALSE /\ aside = "none" /\ kept = FALSE
Begin == /\ ~done /\ ~linking /\ ~wrap /\ linking' = TRUE
         /\ saved' = IF saved = "none" /\ path \in {"plain", "foreign"} THEN path ELSE saved
         /\ log' = IF path = "none" /\ saved = "none" THEN log ELSE "begin"
         \* the next output is another file (inode, time) than the one standing there
         /\ base' = IF path = "instrumented" THEN "earlier" ELSE path
         /\ doubt' = (unlogged \/ (doubt /\ path = base)) /\ unlogged' = FALSE /\ UNCHANGED <<made, wrap, path, first, instr, done, aside, kept>>
\* The linker deletes its output, then writes it piece by piece
Work == /\ ~done /\ linking /\ ~wrap /\ path' \in {"none", "partial"} /\ UNCHANGED <<made, wrap, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
Linked == /\ ~done /\ linking /\ ~wrap /\ path' = "instrumented" /\ instr' = FALSE \* a new file: not the one an earlier link recorded
          /\ UNCHANGED <<made, wrap, first, saved, log, linking, done, base, unlogged, doubt, aside, kept>>
\* The linker ends. tmt-cc looks at what it left (made), takes the mark of a link that runs away, and then logs
\* that and the end of the link in one record, or nothing. (Another program that takes the path between the end of
\* the linker and that look is not told apart: the README says so.) The rest of the command is still to come
LinkerEnds == /\ ~done /\ linking /\ ~wrap /\ wrap' = TRUE /\ made' = (IF path = base THEN "none" ELSE path)
              /\ UNCHANGED <<path, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
Unmark == /\ ~done /\ wrap /\ linking /\ linking' = FALSE /\ unlogged' = (log = "begin")
          /\ UNCHANGED <<made, path, first, saved, log, instr, wrap, done, base, doubt, aside, kept>>
\* A link may be followed by a later step of its command that fails (signing)
Log == /\ ~done /\ wrap /\ ~linking /\ unlogged /\ unlogged' = FALSE
       /\ log' = (IF made = "partial" THEN "failed" ELSE "ok") /\ instr' = (made = "instrumented")
       /\ UNCHANGED <<made, path, first, saved, linking, wrap, done, base, doubt, aside, kept>>
\* No program was there before: nothing but the output is logged
LogNew == /\ ~done /\ wrap /\ ~linking /\ log # "begin" /\ made = "instrumented" /\ ~instr /\ instr' = TRUE
          /\ UNCHANGED <<made, path, first, saved, log, linking, wrap, done, base, unlogged, doubt, aside, kept>>
\* Logged or not: without it the command fails, and the build ends or goes on
CommandEnds == /\ ~done /\ wrap /\ ~linking /\ wrap' = FALSE
               /\ UNCHANGED <<made, path, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
Rewrite == /\ ~done /\ ~linking /\ path' = "foreign" /\ UNCHANGED <<made, wrap, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
\* A link that runs at the end was stopped: its mark is there still (linking). Only a file a failed link is known to have left, or a cut one may have, gives way
Settle ==
  LET left == IF instr /\ path = "instrumented" THEN "none" ELSE path
      cut == log = "begin" /\ path # base /\ (linking \/ unlogged)
      ours == (cut /\ linking) \/ (path = "partial" /\ ~(doubt /\ path = base))
      unknown == ((cut /\ unlogged) \/ (doubt /\ path = base)) /\ left # "none"
      back == saved # "none" /\ ~unknown /\ (left = "none" \/ ours)
  IN /\ ~done /\ done' = TRUE
     /\ path' = IF back THEN saved ELSE left
     /\ aside' = IF back THEN left ELSE "none"
     /\ kept' = (saved # "none" /\ unknown)
     /\ UNCHANGED <<made, wrap, first, saved, log, instr, linking, base, unlogged, doubt>>
Next == Begin \/ Work \/ Linked \/ LinkerEnds \/ Unmark \/ Log \/ LogNew \/ CommandEnds \/ Rewrite \/ Settle
Safe == /\ saved \notin {"instrumented", "instrumented-before", "partial"}
        \* An end without a record leaves the output only where no program stood
        /\ (done /\ path = "instrumented") => ((~instr /\ saved = "none") \/ kept)
        \* The user's program is there again unless something else wrote the path
        /\ (done /\ first = "plain") => path \in {"plain", "foreign"} \/ kept
\* What something else wrote stays
Kept == [][(Settle /\ path = "foreign") => path' = "foreign"]_vars
====
