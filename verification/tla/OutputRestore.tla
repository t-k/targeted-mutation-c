---- MODULE OutputRestore ----
\* One program path during a run: what --restore-outputs saves before a link and puts back at the end.
\* "partial" is what a link left that failed, or whose output could not be recorded; with no program there before, it stays as after any build.
\* A link is logged before it starts and after it ends; an interrupt can stop it in between.
VARIABLES wrap, \* the linker ended, the rest of its command has not
  path, first, saved, log, instr, linking, done,
  base,    \* what stood at the path when the last link began
  unlogged, \* that link ended, and its end could not be logged: the build may go on
  doubt,   \* what stood there when the last link began may be what an unlogged one left
  aside,   \* what was moved out of the way at the end
  kept     \* the saved program was not put back, and its copy is named
vars == <<wrap, path, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
Init == /\ path \in {"none", "plain", "instrumented-before"} /\ first = path
        /\ saved = "none" /\ log = "none" /\ instr = FALSE /\ linking = FALSE /\ done = FALSE /\ base = path
        /\ wrap = FALSE /\ unlogged = FALSE /\ doubt = FALSE /\ aside = "none" /\ kept = FALSE
Begin == /\ ~done /\ ~linking /\ ~wrap /\ linking' = TRUE
         /\ saved' = IF saved = "none" /\ path \in {"plain", "foreign"} THEN path ELSE saved
         /\ log' = IF path = "none" /\ saved = "none" THEN log ELSE "begin"
         \* the next output is another file (inode, time) than the one standing there
         /\ base' = IF path = "instrumented" THEN "earlier" ELSE path
         /\ doubt' = (unlogged \/ (doubt /\ path = base)) /\ unlogged' = FALSE /\ UNCHANGED <<wrap, path, first, instr, done, aside, kept>>
\* The linker deletes its output, then writes it piece by piece
Work == /\ ~done /\ linking /\ path' \in {"none", "partial"} /\ UNCHANGED <<wrap, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
Linked == /\ ~done /\ linking /\ path' = "instrumented" /\ instr' = FALSE \* a new file: not the one an earlier link recorded
          /\ UNCHANGED <<wrap, first, saved, log, linking, done, base, unlogged, doubt, aside, kept>>
\* The linker ends. What it wrote is logged, unless that fails, and then the mark of a link that runs goes.
\* The rest of the command is still to come, and others may write the path by now
LinkerEnds == /\ ~done /\ linking /\ linking' = FALSE /\ wrap' = TRUE
              /\ \E logged \in BOOLEAN : /\ log' = (IF logged /\ path # base /\ path # "none" THEN "linker" ELSE log)
                                         /\ unlogged' = (log = "begin" /\ ~(logged /\ path # base /\ path # "none"))
              /\ UNCHANGED <<path, first, saved, instr, done, base, doubt, aside, kept>>
\* The output is recorded first, the end of the link after it
Record == /\ ~done /\ wrap /\ path = "instrumented" /\ instr' = TRUE
          /\ UNCHANGED <<path, first, saved, log, linking, wrap, done, base, unlogged, doubt, aside, kept>>
\* Also recorded first: a command may link and then fail a later step (signing)
End == /\ ~done /\ wrap /\ (path = "instrumented" => instr) /\ wrap' = FALSE
       /\ log' = (IF path = "partial" THEN "failed" ELSE "ok") /\ unlogged' = FALSE
       /\ UNCHANGED <<path, first, saved, instr, linking, done, base, doubt, aside, kept>>
\* What is logged is the file the link left, even when another one took its place
Unrecorded == /\ ~done /\ wrap /\ path = "instrumented" /\ ~instr /\ wrap' = FALSE /\ path' \in {"partial", "foreign"}
              /\ log' = "failed" /\ unlogged' = FALSE /\ UNCHANGED <<first, saved, instr, linking, done, base, doubt, aside, kept>>
\* When the end cannot be logged either, the link fails, and the build ends or goes on
Unlogged == /\ ~done /\ wrap /\ wrap' = FALSE
            /\ UNCHANGED <<path, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
Rewrite == /\ ~done /\ ~linking /\ path' = "foreign" /\ UNCHANGED <<wrap, first, saved, log, instr, linking, done, base, unlogged, doubt, aside, kept>>
\* A link that runs at the end was stopped: its mark is there still (linking). Only a file a failed link is known to have left, or a cut one may have, gives way
Settle ==
  LET left == IF instr /\ path = "instrumented" THEN "none" ELSE path
      cut == log = "begin" /\ path # base /\ (linking \/ unlogged)
      ours == (cut /\ linking) \/ (log = "linker" /\ path \in {"instrumented", "partial"}) \/ (path = "partial" /\ ~(doubt /\ path = base))
      unknown == ((cut /\ unlogged) \/ (doubt /\ path = base)) /\ left # "none"
      back == saved # "none" /\ ~unknown /\ (left = "none" \/ ours)
  IN /\ ~done /\ done' = TRUE
     /\ path' = IF back THEN saved ELSE left
     /\ aside' = IF back THEN left ELSE "none"
     /\ kept' = (saved # "none" /\ unknown)
     /\ UNCHANGED <<wrap, first, saved, log, instr, linking, base, unlogged, doubt>>
Next == Begin \/ Work \/ Linked \/ LinkerEnds \/ Record \/ End \/ Unrecorded \/ Unlogged \/ Rewrite \/ Settle
Safe == /\ saved \notin {"instrumented", "instrumented-before", "partial"}
        \* An end without a record leaves the output only where no program stood
        /\ (done /\ path = "instrumented") => ((~instr /\ saved = "none") \/ kept)
        \* The user's program is there again unless something else wrote the path
        /\ (done /\ first = "plain") => path \in {"plain", "foreign"} \/ kept
\* What something else wrote stays
Kept == [][(Settle /\ path = "foreign") => path' = "foreign"]_vars
====
