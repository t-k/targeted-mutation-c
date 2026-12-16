---- MODULE ProcessGuard ----
\* One command of a run and the guard (proc_guard.c), with tmtc killed at any moment. The pipe keeps
\* the order of the notes, and it ends for the guard once tmtc and every child before exec are gone.
VARIABLES tmtc,   \* tmtc is running
  cmd,            \* none, forked (before exec), running, zombie, reaped: its number may be another's
  orphan,         \* a process the command moved to a group of its own is running
  notes,          \* what the guard knows: the command is started and not ended
  guard           \* reading, done
vars == <<tmtc, cmd, orphan, notes, guard>>
Init == tmtc = TRUE /\ cmd = "none" /\ orphan = FALSE /\ notes = FALSE /\ guard = "reading"
Fork == /\ tmtc /\ cmd = "none" /\ cmd' = "forked" /\ UNCHANGED <<tmtc, orphan, notes, guard>>
\* The child says so itself, and only then runs the command
Exec == /\ cmd = "forked" /\ cmd' = "running" /\ notes' = TRUE /\ UNCHANGED <<tmtc, orphan, guard>>
Spawn == /\ cmd = "running" /\ ~orphan /\ orphan' = TRUE /\ UNCHANGED <<tmtc, cmd, notes, guard>>
\* It ends by itself. Without tmtc, init reaps it at once
Exit == /\ cmd = "running" /\ ~orphan /\ cmd' = IF tmtc THEN "zombie" ELSE "reaped"
        /\ UNCHANGED <<tmtc, orphan, notes, guard>>
Ended == /\ tmtc /\ cmd = "zombie" /\ notes /\ notes' = FALSE /\ UNCHANGED <<tmtc, cmd, orphan, guard>>
Reap == /\ tmtc /\ cmd = "zombie" /\ ~notes /\ cmd' = "reaped" /\ UNCHANGED <<tmtc, orphan, notes, guard>>
\* A timeout: the tree is killed before the note
Timeout == /\ tmtc /\ cmd = "running" /\ cmd' = "zombie" /\ orphan' = FALSE /\ UNCHANGED <<tmtc, notes, guard>>
Die == /\ tmtc /\ tmtc' = FALSE /\ cmd' = IF cmd = "zombie" THEN "reaped" ELSE cmd
       /\ UNCHANGED <<orphan, notes, guard>>
Stop == /\ guard = "reading" /\ ~tmtc /\ cmd # "forked" /\ guard' = "done"
        /\ IF notes /\ cmd = "running" THEN cmd' = "reaped" /\ orphan' = FALSE ELSE UNCHANGED <<cmd, orphan>>
        /\ UNCHANGED <<tmtc, notes>>
Next == Fork \/ Exec \/ Spawn \/ Exit \/ Ended \/ Reap \/ Timeout \/ Die \/ Stop
Spec == Init /\ [][Next]_vars /\ WF_vars(Exec) /\ WF_vars(Stop)
\* Nothing of the command runs on once the guard is done
Safe == guard = "done" => cmd \notin {"forked", "running"} /\ ~orphan
\* While tmtc runs, the note is gone before the number can be another's
Known == (tmtc /\ cmd = "reaped") => ~notes
Cleared == ~tmtc ~> (cmd \notin {"forked", "running"} /\ ~orphan)
====
