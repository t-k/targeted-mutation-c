---- MODULE ProcessGuard ----
\* Two commands of a run and the guard (proc_guard.c), with tmtc killed at any moment. A child can be
\* stopped for good before exec: it then holds the pipe open, and the guard sees only that tmtc died.
EXTENDS FiniteSets
Cmds == {"a", "b"}
VARIABLES tmtc,  \* tmtc is running
  cmd,           \* none, forked (before exec), frozen (stopped there), running, zombie, gone, other: its number is another process's
  below,         \* what the command started: none, its (found below it), left (by one that ended by itself)
  notes,         \* commands the guard knows as started and not ended
  guard,         \* reading, done
  harmed         \* the guard or tmtc signalled what is not a stopped command's
vars == <<tmtc, cmd, below, notes, guard, harmed>>
Init == /\ tmtc = TRUE /\ cmd = [c \in Cmds |-> "none"] /\ below = [c \in Cmds |-> "none"]
        /\ notes = {} /\ guard = "reading" /\ harmed = FALSE
Set(c, s) == cmd' = [cmd EXCEPT ![c] = s]
Fork(c) == tmtc /\ cmd[c] = "none" /\ Set(c, "forked") /\ UNCHANGED <<tmtc, below, notes, guard, harmed>>
Freeze(c) == cmd[c] = "forked" /\ Set(c, "frozen") /\ UNCHANGED <<tmtc, below, notes, guard, harmed>>
\* The child says so itself, and only then runs the command
Exec(c) == cmd[c] = "forked" /\ Set(c, "running") /\ notes' = notes \cup {c} /\ UNCHANGED <<tmtc, below, guard, harmed>>
Spawn(c) == /\ cmd[c] = "running" /\ below[c] = "none" /\ below' = [below EXCEPT ![c] = "its"]
            /\ UNCHANGED <<tmtc, cmd, notes, guard, harmed>>
\* It ends by itself, and what it started goes on. Without tmtc, init reaps it at once
Exit(c) == /\ cmd[c] = "running" /\ Set(c, IF tmtc THEN "zombie" ELSE "gone")
           /\ below' = [below EXCEPT ![c] = IF @ = "its" THEN "left" ELSE @] /\ UNCHANGED <<tmtc, notes, guard, harmed>>
Ended(c) == tmtc /\ cmd[c] = "zombie" /\ notes' = notes \ {c} /\ UNCHANGED <<tmtc, cmd, below, guard, harmed>>
Reap(c) == tmtc /\ cmd[c] = "zombie" /\ c \notin notes /\ Set(c, "gone") /\ UNCHANGED <<tmtc, below, notes, guard, harmed>>
Reuse(c) == cmd[c] = "gone" /\ Set(c, "other") /\ UNCHANGED <<tmtc, below, notes, guard, harmed>>
\* A timeout: the tree is killed before the note
Timeout(c) == /\ tmtc /\ cmd[c] = "running" /\ Set(c, "zombie") /\ below' = [below EXCEPT ![c] = "none"]
              /\ UNCHANGED <<tmtc, notes, guard, harmed>>
Die == /\ tmtc /\ tmtc' = FALSE /\ cmd' = [c \in Cmds |-> IF cmd[c] = "zombie" THEN "gone" ELSE cmd[c]]
       /\ UNCHANGED <<below, notes, guard, harmed>>
\* The guard looks whether the number is still that process before it signals
Same(c) == cmd[c] = "running"
Detects == ~tmtc
Stop(c) == /\ guard = "reading" /\ Detects /\ c \in notes /\ notes' = notes \ {c}
           /\ IF Same(c) THEN /\ harmed' = (harmed \/ cmd[c] # "running")
                              /\ Set(c, "gone") /\ below' = [below EXCEPT ![c] = "none"]
                         ELSE UNCHANGED <<cmd, below, harmed>>
           /\ UNCHANGED <<tmtc, guard>>
\* The end of the pipe
Finish == /\ guard = "reading" /\ ~tmtc /\ notes = {} /\ \A c \in Cmds : cmd[c] \notin {"forked", "frozen"}
          /\ guard' = "done" /\ UNCHANGED <<tmtc, cmd, below, notes, harmed>>
Next == Die \/ Finish \/ \E c \in Cmds : \/ Fork(c) \/ Freeze(c) \/ Exec(c) \/ Spawn(c) \/ Exit(c) \/ Ended(c)
                                        \/ Reap(c) \/ Reuse(c) \/ Timeout(c) \/ Stop(c)
Spec == Init /\ [][Next]_vars /\ WF_vars(Finish) /\ \A c \in Cmds : WF_vars(Exec(c)) /\ WF_vars(Stop(c))
Safe == /\ ~harmed
        /\ guard = "done" => \A c \in Cmds : cmd[c] \notin {"forked", "running"} /\ below[c] # "its"
\* While tmtc runs, the note is gone before the number can be another's
Known == tmtc => \A c \in notes : cmd[c] \notin {"gone", "other"}
\* Also while the other child stays frozen
Cleared == \A c \in Cmds : ~tmtc ~> (cmd[c] # "running" /\ below[c] # "its")
\* What a command that ended by itself left is never stopped
LeftAlone == [][\A c \in Cmds : below[c] = "left" => below'[c] = "left"]_vars
====
