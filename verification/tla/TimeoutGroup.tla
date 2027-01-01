--------------------------- MODULE TimeoutGroup ---------------------------
EXTENDS Naturals
CONSTANTS Escalate, KeepReader, VerifyGroup, FileStdout
VARIABLES stage, shell, child, grace, group, reader, pending
vars == <<stage, shell, child, grace, group, reader, pending>>
Init == /\ stage = "launch" /\ shell = TRUE /\ child = TRUE /\ grace = 2
        /\ group \in BOOLEAN /\ reader = TRUE /\ pending = FALSE
\* Either side may establish the group. On EPERM the child checks again
\* after giving the parent a chance to finish. A persistent failure stops launch.
Launch == /\ stage = "launch"
          /\ stage' = (IF group THEN "running" ELSE "retry")
          /\ UNCHANGED <<shell, child, grace, group, reader, pending>>
Retry == /\ stage = "retry" /\ group' \in BOOLEAN
         /\ stage' = (IF group' \/ ~VerifyGroup THEN "running" ELSE "refused")
         /\ UNCHANGED <<shell, child, grace, reader, pending>>
BuildDone == /\ stage = "running" /\ stage' = "test" /\ shell' = FALSE
             /\ reader' = KeepReader /\ UNCHANGED <<child, grace, group, pending>>
\* The first test exits. Its fixture keeps the file open during the next test.
TestDone == /\ stage = "test" /\ stage' = "nextTest"
            /\ reader' = FileStdout /\ UNCHANGED <<shell, child, grace, group, pending>>
LateWrite == /\ stage = "nextTest" /\ stage' = "done" /\ reader' = FALSE
             /\ child' = FALSE /\ UNCHANGED <<shell, grace, group, pending>>
Term == /\ stage = "running" /\ stage' = "term"
        /\ shell' \in BOOLEAN /\ child' \in BOOLEAN
        /\ UNCHANGED <<grace, group, reader, pending>>
Wait == /\ stage = "term" /\ grace > 0
        /\ grace' = grace - 1 /\ shell' \in {FALSE, shell}
        /\ UNCHANGED <<stage, child, group, reader, pending>>
\* A failed group signal leaves the tracked child for per-process delivery.
Kill == /\ stage = "term" /\ grace = 0
        /\ stage' = "killed" /\ shell' = FALSE
        /\ pending' \in {FALSE, child /\ (Escalate \/ shell)}
        /\ UNCHANGED <<grace, child, group, reader>>
Fallback == /\ stage = "killed" /\ stage' = "reaping"
            /\ pending' = (pending \/ (child /\ Escalate))
            /\ UNCHANGED <<shell, child, grace, group, reader>>
\* Assume a tracked child can eventually receive SIGKILL. No wall-clock bound.
Deliver == /\ stage = "reaping" /\ pending /\ pending' = FALSE /\ child' = FALSE
           /\ UNCHANGED <<stage, shell, grace, group, reader>>
Reap == /\ stage = "reaping" /\ ~pending /\ stage' = "timeout"
        /\ reader' = FALSE /\ UNCHANGED <<shell, child, grace, group, pending>>
Next == Launch \/ Retry \/ BuildDone \/ TestDone \/ LateWrite \/ Term \/ Wait \/ Kill \/ Fallback \/ Deliver \/ Reap
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)
NoOrphan == stage = "timeout" => ~shell /\ ~child
CanWrite == stage \in {"test", "nextTest"} => child /\ reader
Grouped == stage = "running" => group
Terminates == <>(stage \in {"timeout", "done", "refused"})
=============================================================================
