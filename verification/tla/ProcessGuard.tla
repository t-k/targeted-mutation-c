---- MODULE ProcessGuard ----
\* One command and its guard (proc_guard.c), with tmtc killed at any moment. The guard is in the
\* command's group: while either of them is there, the group's number is no other's.
VARIABLES tmtc,  \* tmtc is running
  cmd,           \* none, waiting (before exec), frozen (stopped there), running, zombie, gone
  guard,         \* none, forked, watching (in the group), done
  group,         \* others in the group: none, its (the command's), left (by one that ended by itself), other (the number went to another group)
  stopping,      \* tmtc has begun to stop the command, and said so to the guard
  harmed         \* a signal went to what is not the stopped command's
vars == <<tmtc, cmd, guard, group, stopping, harmed>>
Init == tmtc = TRUE /\ cmd = "none" /\ guard = "none" /\ group = "none" /\ stopping = FALSE /\ harmed = FALSE
Fork == tmtc /\ cmd = "none" /\ cmd' = "waiting" /\ UNCHANGED <<tmtc, guard, group, stopping, harmed>>
Guard == tmtc /\ cmd # "none" /\ guard = "none" /\ guard' = "forked" /\ UNCHANGED <<tmtc, cmd, group, stopping, harmed>>
Join == guard = "forked" /\ cmd # "gone" /\ guard' = "watching" /\ UNCHANGED <<tmtc, cmd, group, stopping, harmed>>
Freeze == cmd = "waiting" /\ cmd' = "frozen" /\ UNCHANGED <<tmtc, guard, group, stopping, harmed>>
\* Only once the guard is in the group
Exec == cmd = "waiting" /\ guard = "watching" /\ cmd' = "running" /\ UNCHANGED <<tmtc, guard, group, stopping, harmed>>
\* The end of the pipe: nobody is left to say go
Abandoned == /\ cmd = "waiting" /\ ~tmtc /\ guard \in {"none", "done"} /\ cmd' = "gone"
             /\ UNCHANGED <<tmtc, guard, group, stopping, harmed>>
Spawn == cmd = "running" /\ group = "none" /\ group' = "its" /\ UNCHANGED <<tmtc, cmd, guard, stopping, harmed>>
\* It ends: by itself, and what it started goes on, or told to, and that is to be stopped still.
\* It may also start one more as its last act. Without tmtc, init reaps it at once
Exit == /\ cmd = "running" /\ cmd' = (IF tmtc THEN "zombie" ELSE "gone")
        /\ group' \in (IF stopping THEN {group, "its"} ELSE {IF group = "its" THEN "left" ELSE group})
        /\ UNCHANGED <<tmtc, guard, stopping, harmed>>
Tell == tmtc /\ cmd = "running" /\ stopping' = TRUE /\ UNCHANGED <<tmtc, cmd, guard, group, harmed>>
\* tmtc kills the tree and the group, the guard too
Kill == /\ tmtc /\ stopping /\ cmd \in {"running", "zombie"} /\ cmd' = "zombie" /\ guard' = "done"
        /\ harmed' = (harmed \/ group = "left") /\ group' = "none" /\ UNCHANGED <<tmtc, stopping>>
\* Reaped, and then the guard is sent away. A stopped command is killed first
Reap == tmtc /\ cmd = "zombie" /\ (stopping => guard = "done") /\ cmd' = "gone" /\ UNCHANGED <<tmtc, guard, group, stopping, harmed>>
Dismiss == /\ tmtc /\ cmd = "gone" /\ guard \in {"forked", "watching"} /\ guard' = "done"
           /\ UNCHANGED <<tmtc, cmd, group, stopping, harmed>>
Pinned == guard = "watching" \/ cmd # "gone" \/ group # "none"
Reuse == ~Pinned /\ group' = "other" /\ UNCHANGED <<tmtc, cmd, guard, stopping, harmed>>
Die == tmtc /\ tmtc' = FALSE /\ cmd' = (IF cmd = "zombie" THEN "gone" ELSE cmd) /\ UNCHANGED <<guard, group, stopping, harmed>>
\* The guard sees that its parent is gone, whatever holds a pipe open
Stop == /\ ~tmtc /\ guard = "watching" /\ guard' = "done"
        /\ IF stopping \/ cmd # "gone"
           THEN cmd' = "gone" /\ group' = "none" /\ harmed' = (harmed \/ group \in {"left", "other"})
           ELSE UNCHANGED <<cmd, group, harmed>>
        /\ UNCHANGED <<tmtc, stopping>>
JoinFails == guard = "forked" /\ cmd = "gone" /\ guard' = "done" /\ UNCHANGED <<tmtc, cmd, group, stopping, harmed>>
Next == \/ Fork \/ Guard \/ Join \/ JoinFails \/ Freeze \/ Exec \/ Abandoned \/ Spawn \/ Exit \/ Tell \/ Kill
        \/ Reap \/ Dismiss \/ Reuse \/ Die \/ Stop
Spec == Init /\ [][Next]_vars /\ WF_vars(Join) /\ WF_vars(JoinFails) /\ WF_vars(Abandoned) /\ WF_vars(Stop)
Safe == ~harmed
\* tmtc's death ends the command, what it started, and the guard. One frozen before the guard exists
\* goes when it is resumed
Cleared == ~tmtc ~> (cmd \in {"none", "gone"} \/ (cmd = "frozen" /\ guard = "none")) /\ group # "its" /\ guard \in {"none", "done"}
LeftAlone == [][group = "left" => group' = "left"]_vars
====
