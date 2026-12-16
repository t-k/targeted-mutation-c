---- MODULE ProcessGuard ----
\* One command, a worker it started, and its guard (proc_guard.c), with tmtc killed at any moment. The
\* guard is in the command's group: while either of them is there, the group's number is no other's.
\* The guard alone stops the command. tmtc asks it to, lets the command start, and hears the end.
EXTENDS Naturals
VARIABLES tmtc,  \* tmtc is running
  cmd,           \* none, waiting (before exec), running, zombie, gone
  self,          \* it ended by itself, before the stop began
  guard,         \* none, forked, ready (in the group), stopping, done
  go,            \* tmtc let the command start
  late,          \* the limit has passed, or a signal come
  asked,         \* no, unless-ended, answered (it had ended), forced
  worker,        \* none, runs, cleaned (it had SIGTERM and time), killed
  terms          \* how often the worker got SIGTERM
vars == <<tmtc, cmd, self, guard, go, late, asked, worker, terms>>
Init == /\ tmtc = TRUE /\ cmd = "none" /\ self = FALSE /\ guard = "none" /\ go = FALSE /\ late = FALSE
        /\ asked = "no" /\ worker = "none" /\ terms = 0
Fork == tmtc /\ cmd = "none" /\ cmd' = "waiting" /\ UNCHANGED <<tmtc, self, guard, go, late, asked, worker, terms>>
Guard == tmtc /\ cmd = "waiting" /\ guard = "none" /\ guard' = "forked" /\ UNCHANGED <<tmtc, cmd, self, go, late, asked, worker, terms>>
Join == guard = "forked" /\ guard' = (IF cmd = "gone" THEN "done" ELSE "ready") /\ UNCHANGED <<tmtc, cmd, self, go, late, asked, worker, terms>>
Late == tmtc /\ ~late /\ late' = TRUE /\ UNCHANGED <<tmtc, cmd, self, guard, go, asked, worker, terms>>
Allow == tmtc /\ guard = "ready" /\ ~late /\ ~go /\ go' = TRUE /\ UNCHANGED <<tmtc, cmd, self, guard, late, asked, worker, terms>>
\* Too late before it was let start: both are killed, and nothing ran
Never == /\ tmtc /\ late /\ ~go /\ cmd = "waiting" /\ guard # "none" /\ cmd' = "gone" /\ guard' = "done"
         /\ UNCHANGED <<tmtc, self, go, late, asked, worker, terms>>
Exec == cmd = "waiting" /\ go /\ guard \in {"ready", "stopping"} /\ cmd' = "running" /\ UNCHANGED <<tmtc, self, guard, go, late, asked, worker, terms>>
\* The end of the pipe: nobody is left to let it start
Abandoned == /\ cmd = "waiting" /\ ~tmtc /\ guard \in {"none", "done"} /\ cmd' = "gone"
             /\ UNCHANGED <<tmtc, self, guard, go, late, asked, worker, terms>>
Spawn == cmd = "running" /\ worker = "none" /\ worker' = "runs" /\ UNCHANGED <<tmtc, cmd, self, guard, go, late, asked, terms>>
End == /\ cmd = "running" /\ cmd' = (IF tmtc THEN "zombie" ELSE "gone") /\ self' = (guard # "stopping")
       /\ UNCHANGED <<tmtc, guard, go, late, asked, worker, terms>>
Ask == tmtc /\ late /\ go /\ asked = "no" /\ cmd \in {"waiting", "running"} /\ asked' = "unless-ended" /\ UNCHANGED <<tmtc, cmd, self, guard, go, late, worker, terms>>
\* The guard looks: tmtc asks, or is gone before it told of the command's end
Begin == /\ guard = "ready" /\ (asked = "unless-ended" \/ ~tmtc)
         /\ IF tmtc /\ self THEN asked' = "answered" /\ UNCHANGED guard ELSE guard' = "stopping" /\ UNCHANGED asked
         /\ UNCHANGED <<tmtc, cmd, self, go, late, worker, terms>>
\* One process sends and remembers it. What another one would have to be told could be lost between the two
Term == /\ guard = "stopping" /\ worker = "runs" /\ terms = 0 /\ terms' = 1
        /\ UNCHANGED <<tmtc, cmd, self, guard, go, late, asked, worker>>
Clean == worker = "runs" /\ terms > 0 /\ worker' = "cleaned" /\ UNCHANGED <<tmtc, cmd, self, guard, go, late, asked, terms>>
\* The grace is over, or nothing runs: the group and the guard itself are killed
Kill == /\ guard = "stopping" /\ (worker = "runs" => terms > 0) /\ guard' = "done"
        /\ cmd' = (IF cmd \in {"waiting", "running"} THEN (IF tmtc THEN "zombie" ELSE "gone") ELSE cmd)
        /\ worker' = (IF worker = "runs" THEN "killed" ELSE worker)
        /\ UNCHANGED <<tmtc, self, go, late, asked, terms>>
\* tmtc reaps the command after its stop, or once it has ended by itself. Then it sends the guard away
Reap == /\ tmtc /\ cmd = "zombie" /\ (guard = "done" \/ (self /\ asked \in {"no", "answered"})) /\ cmd' = "gone"
        /\ UNCHANGED <<tmtc, self, guard, go, late, asked, worker, terms>>
Dismiss == /\ tmtc /\ cmd = "gone" /\ guard = "ready" /\ guard' = "done"
           /\ UNCHANGED <<tmtc, cmd, self, go, late, asked, worker, terms>>
Die == tmtc /\ tmtc' = FALSE /\ cmd' = (IF cmd = "zombie" THEN "gone" ELSE cmd) /\ UNCHANGED <<self, guard, go, late, asked, worker, terms>>
Next == \/ Fork \/ Guard \/ Join \/ Late \/ Allow \/ Never \/ Exec \/ Abandoned \/ Spawn \/ End \/ Ask \/ Begin \/ Term
        \/ Clean \/ Kill \/ Reap \/ Dismiss \/ Die
Spec == Init /\ [][Next]_vars /\ WF_vars(Join) /\ WF_vars(Abandoned) /\ WF_vars(Begin) /\ WF_vars(Term) /\ WF_vars(Kill)
\* SIGTERM comes once, and before SIGKILL. A command that was not let start never runs
Safe == terms <= 1 /\ (worker = "killed" => terms = 1) /\ (cmd = "running" => go)
\* tmtc's death ends the command, what it started, and the guard, unless the command's end had been told
Cleared == ~tmtc ~> cmd \in {"none", "gone"} /\ guard \in {"none", "done"} /\ (worker = "runs" => self)
\* What a command that ended by itself left is not touched while tmtc is there
LeftAlone == [][(tmtc /\ self /\ worker = "runs") => worker' = "runs" /\ terms' = terms]_vars
====
