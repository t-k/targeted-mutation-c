---- MODULE ProcessStop ----
\* Stopping a command (proc_stop.c): tmtc looks for what runs, sends SIGTERM once to each, and kills
\* what is left when the grace is over, or when nothing runs. 1 is the command; a process may start the
\* next one at any time, also in its SIGTERM handler right before it ends. tmtc does all of it: no other
\* process could lose track between a signal and the note of it.
EXTENDS Naturals
CONSTANT N
P == 1..N
VARIABLES frozen, \* stopped (SIGSTOP)
  away,          \* in another process group than the command
  run,   \* the processes that run
  born,          \* how many were started
  checked,       \* the command got past its last look at the clock before the exec
  execd,
  listed,        \* the pids a look has read so far, each of which it looks at then
  late,          \* the limit has passed
  phase,         \* watching, stopping, checked (none of the known ones ran), over, left (it had ended by itself)
  known, told,   \* found by a look, and sent SIGTERM
  grace,         \* some is left
  cutoff         \* processes killed without a SIGTERM while there was grace, or before any had one
vars == <<frozen, away, checked, listed, run, born, execd, late, phase, known, told, grace, cutoff>>
Init == /\ run = {} /\ born = 0 /\ frozen = {} /\ away = {} /\ checked = FALSE /\ listed = {} /\ execd = FALSE /\ late = FALSE /\ phase = "watching" /\ known = {} /\ told = {}
        /\ grace = TRUE /\ cutoff = {}
Launch == born = 0 /\ born' = 1 /\ run' = {1} /\ UNCHANGED <<frozen, away, checked, listed, execd, late, phase, known, told, grace, cutoff>>
\* Too late, it waits for the signal instead
Check == 1 \in run /\ ~checked /\ ~late /\ checked' = TRUE /\ UNCHANGED <<frozen, away, run, born, execd, late, phase, known, told, grace, cutoff, listed>>
Exec == 1 \in run /\ checked /\ ~execd /\ execd' = TRUE /\ UNCHANGED <<frozen, away, checked, listed, run, born, late, phase, known, told, grace, cutoff>>
Late == ~late /\ late' = TRUE /\ UNCHANGED <<frozen, away, checked, listed, run, born, execd, phase, known, told, grace, cutoff>>
Spawn == /\ execd /\ run \ frozen # {} /\ born < N /\ away' \in {away, away \cup {born + 1}} /\ born' = born + 1 /\ run' = run \cup {born + 1}
         /\ UNCHANGED <<frozen, checked, listed, execd, late, phase, known, told, grace, cutoff>>
End == \E p \in run \ frozen : (p \in told \/ execd) /\ run' = run \ {p} /\ UNCHANGED <<frozen, away, checked, listed, born, execd, late, phase, known, told, grace, cutoff>>
Begin == /\ phase = "watching" /\ late /\ born > 0
         /\ IF 1 \in run THEN phase' = "stopping" /\ known' \in {run, {}} ELSE phase' = "left" /\ UNCHANGED known
         /\ UNCHANGED <<frozen, away, checked, listed, run, born, execd, late, told, grace, cutoff>>
List == phase = "stopping" /\ listed = {} /\ listed' = run /\ UNCHANGED <<frozen, away, checked, run, born, execd, late, phase, known, told, grace, cutoff>>
Look == /\ phase = "stopping" /\ known' = known \cup (listed \cap run) /\ listed' = {}
        /\ UNCHANGED <<frozen, away, checked, run, born, execd, late, phase, told, grace, cutoff>>
TellGroup == /\ phase = "stopping" /\ told = {} /\ run # {} /\ known' = known \cup run /\ told' = run /\ listed' = {}
             /\ UNCHANGED <<frozen, away, checked, run, born, execd, late, phase, grace, cutoff>>
Term == \E p \in known \ told : phase = "stopping" /\ told' = told \cup {p} /\ UNCHANGED <<frozen, away, checked, listed, run, born, execd, late, phase, known, grace, cutoff>>
\* None of the known ones runs. One of them may have started another one after the look, so it looks
\* again. When one that was listed has ended before it was looked at, that one may have, and the look does not count
NoneRuns == /\ phase = "stopping" /\ (known # {} \/ run = {}) /\ known \cap run = {} /\ phase' = "checked" /\ listed' = run
            /\ UNCHANGED <<frozen, away, checked, run, born, execd, late, known, told, grace, cutoff>>
Again == /\ phase = "checked" /\ known' = known \cup (listed \cap run) /\ listed' = {}
         /\ phase' = (IF listed \subseteq known THEN "over" ELSE "stopping")
         /\ UNCHANGED <<frozen, away, checked, run, born, execd, late, told, grace, cutoff>>
\* The grace is counted from the first SIGTERM: without a process table that one may come late, and goes to the group
GraceOver == phase = "stopping" /\ told # {} /\ grace /\ grace' = FALSE /\ UNCHANGED <<frozen, away, checked, listed, run, born, execd, late, phase, known, told, cutoff>>
\* The end: all that is known is stopped, and looked for until a look that began after that finds no other one
Freeze == /\ (phase = "over" \/ (phase = "stopping" /\ ~grace)) /\ phase' = "killing" /\ cutoff' = (IF grace \/ told = {} THEN run \ told ELSE {})
          /\ UNCHANGED <<frozen, away, checked, listed, run, born, execd, late, known, told, grace>>
StopOne == \E p \in (known \cap run) \ frozen : phase = "killing" /\ frozen' = frozen \cup {p}
           /\ UNCHANGED <<away, checked, listed, run, born, execd, late, phase, known, told, grace, cutoff>>
LastLook == /\ phase = "killing" /\ known \cap run \subseteq frozen /\ known' = known \cup run /\ phase' = (IF run \subseteq known THEN "kill" ELSE "killing")
            /\ UNCHANGED <<frozen, away, checked, listed, run, born, execd, late, told, grace, cutoff>>
\* SIGKILL reaches the group, and what is known
Kill == /\ phase = "kill" /\ phase' = "killed" /\ run' = (run \cap away) \ known
        /\ UNCHANGED <<frozen, away, checked, listed, born, execd, late, known, told, grace, cutoff>>
Next == Launch \/ Check \/ Exec \/ Late \/ Spawn \/ End \/ Begin \/ List \/ Look \/ TellGroup \/ Term \/ NoneRuns \/ Again \/ GraceOver \/ Freeze \/ StopOne \/ LastLook \/ Kill
Spec == Init /\ [][Next]_vars /\ WF_vars(Begin) /\ WF_vars(TellGroup) /\ WF_vars(NoneRuns) /\ WF_vars(Again) /\ WF_vars(GraceOver) /\ WF_vars(Freeze) /\ WF_vars(StopOne) /\ WF_vars(LastLook) /\ WF_vars(Kill)
Safe == cutoff = {} /\ (born > 1 => execd)
\* One that was held up between its look at the clock and the exec may still start, and is stopped as any other
NotAfterLimit == [][late => checked' = checked]_vars
\* What an ended command left is not touched
LeftAlone == [][((phase = "watching" /\ born > 0 /\ 1 \notin run) => phase' # "stopping") /\ (phase = "left" => told' = told /\ cutoff' = cutoff /\ phase' = "left")]_vars
Cleared == (phase = "stopping") ~> (phase = "killed" /\ run = {})
====
