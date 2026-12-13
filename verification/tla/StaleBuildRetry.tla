------------------------- MODULE StaleBuildRetry -------------------------
EXTENDS Naturals, FiniteSets

ProtectedFiles == {"rewritten", "plain", "external", "independent-link"}
Inputs == ProtectedFiles \cup {"old", "stale-link"}
VARIABLES phase, files, removed, retries, keep, locked, valid, ticked
vars == <<phase, files, removed, retries, keep, locked, valid, ticked>>

Init == /\ phase = "first"
        /\ files = Inputs
        /\ removed = {}
        /\ retries = 0
        /\ keep \in BOOLEAN
        /\ locked \in BOOLEAN
        /\ valid \in BOOLEAN
        /\ ticked = FALSE

\* The old object retains its identity. Make may compare seconds for the link.
Prepare == /\ phase = "first" /\ valid /\ ~keep /\ locked
           /\ retries = 0 /\ "old" \in files
           /\ removed' = removed \cup {"old"}
           /\ files' = files \ {"old"}
           /\ phase' = "wait"
           /\ UNCHANGED <<retries, keep, locked, valid, ticked>>

Tick == /\ phase = "wait"
        /\ phase' = "retry"
        /\ ticked' = TRUE
        /\ UNCHANGED <<files, removed, retries, keep, locked, valid>>

Rebuild == /\ phase = "retry" /\ ticked
           /\ files' \in {files, (files \ {"stale-link"}) \cup {"new-object", "new-link"}}
           /\ phase' = "done"
           /\ retries' = retries + 1
           /\ UNCHANGED <<removed, keep, locked, valid, ticked>>

Finish == /\ phase = "first"
          /\ phase' = "done"
          /\ UNCHANGED <<files, removed, retries, keep, locked, valid, ticked>>

Next == Prepare \/ Tick \/ Rebuild \/ Finish
Spec == Init /\ [][Next]_vars

Protected == /\ ProtectedFiles \subseteq files
             /\ removed \subseteq {"old"}
Bounded == /\ retries \in 0..1
           /\ (retries = 1 => removed = {"old"} /\ valid /\ ~keep /\ locked /\ ticked)
           /\ ("new-link" \in files => retries = 1)
=============================================================================
