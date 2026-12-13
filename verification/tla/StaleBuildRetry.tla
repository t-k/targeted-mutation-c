------------------------- MODULE StaleBuildRetry -------------------------
EXTENDS Naturals, FiniteSets

Inputs == {"old", "rewritten", "plain", "external", "stale-link", "independent-link"}
VARIABLES phase, files, removed, retries, keep, locked, valid
vars == <<phase, files, removed, retries, keep, locked, valid>>

Init == /\ phase = "first"
        /\ files = Inputs
        /\ removed = {}
        /\ retries = 0
        /\ keep \in BOOLEAN
        /\ locked \in BOOLEAN
        /\ valid \in BOOLEAN

\* The old object and its dependent link retain their logged identities and paths.
Retry == /\ phase = "first" /\ valid /\ ~keep /\ locked
         /\ retries = 0 /\ "old" \in files
         /\ removed' = removed \cup {"old", "stale-link"}
         /\ files' = files \ {"old", "stale-link"}
         /\ retries' = retries + 1
         /\ phase' = "retry"
         /\ UNCHANGED <<keep, locked, valid>>

Rebuild == /\ phase = "retry"
           /\ files' \in {files, files \cup {"new"}}
           /\ phase' = "done"
           /\ UNCHANGED <<removed, retries, keep, locked, valid>>

Finish == /\ phase = "first"
          /\ phase' = "done"
          /\ UNCHANGED <<files, removed, retries, keep, locked, valid>>

Spec == Init /\ [][Retry \/ Rebuild \/ Finish]_vars

Protected == /\ {"rewritten", "plain", "external", "independent-link"} \subseteq files
             /\ removed \subseteq {"old", "stale-link"}
Bounded == /\ retries \in 0..1
           /\ (retries = 1 => removed = {"old", "stale-link"} /\ valid /\ ~keep /\ locked)
           /\ (files \notin {Inputs} => retries = 1)
=============================================================================
