------------------------ MODULE HeaderBuildContext ------------------------
EXTENDS FiniteSets, Naturals

\* Each key represents a distinct (source, directory, argv) context.
CONSTANTS Current, Failed, Stale, Owners, Earlier
ASSUME /\ Current \cap Stale = {}
       /\ Failed \cap (Current \cup Stale) = {}
       /\ Owners \subseteq (Current \cup Failed \cup Stale)
       /\ Earlier \subseteq ((Current \cup Failed \cup Stale) \X (Current \cup Failed \cup Stale))

EarlierFixture == {<<"old", "a">>, <<"old", "a2">>, <<"failed", "a">>, <<"a", "a2">>}

\* Two commands compile the same source. A skipped compile has no current record.
Sources == [k \in Current \cup Failed \cup Stale |-> IF k = "b" THEN "other.c" ELSE "app.c"]
VARIABLES writing, finished, published, selected, read, target, errors, attempts
vars == <<writing, finished, published, selected, read, target, errors, attempts>>
None == "none"

Init == /\ target \in {"app.c", "other.c", "skipped.c", "header.h"}
        /\ errors = 2
        /\ attempts = 0
        /\ writing = {}
        /\ finished = {}
        /\ published = Stale
        /\ selected = None
        /\ read = FALSE

Begin(k) == /\ k \in (Current \cup Failed) \ (writing \cup finished)
            /\ writing' = writing \cup {k}
            /\ UNCHANGED <<finished, published, selected, read, target, errors, attempts>>

Finish(k) == /\ k \in writing
             /\ writing' = writing \ {k}
             /\ finished' = finished \cup {k}
             /\ published' = (IF k \in Current THEN published \cup {k} ELSE published)
             /\ UNCHANGED <<selected, read, target, errors, attempts>>

Matching == IF target = "header.h" THEN Owners ELSE {k \in DOMAIN Sources: Sources[k] = target}
Candidates == published \cap Current \cap Matching

Read == /\ ~read
        /\ (Current \cup Failed) \subseteq finished
        /\ selected' = IF Candidates = {} THEN None ELSE
                         CHOOSE k \in Candidates:
                           ~\E other \in Candidates: <<other, k>> \in Earlier
        /\ read' = TRUE
        /\ UNCHANGED <<writing, finished, published, target, errors, attempts>>

Retry == /\ read /\ selected # None /\ errors > 0
         /\ \E diagnostics \in 0..2:
              /\ diagnostics < errors
              /\ errors' = diagnostics
         /\ attempts' = attempts + 1
         /\ UNCHANGED <<writing, finished, published, selected, read, target>>

RetryBound == /\ errors + attempts <= 2
              /\ attempts > 0 => read /\ selected # None

Next == Read \/ Retry \/ \E k \in (Current \cup Failed): Begin(k) \/ Finish(k)
Spec == Init /\ [][Next]_vars

AtomicVisibility == (writing \cup Failed) \cap published = {}
CurrentOwnerOnly == selected # None => selected \in (Current \cap Matching \cap published)
OrderIndependent == read =>
  IF Current \cap Matching = {} THEN selected = None ELSE
    /\ selected # None
    /\ ~\E other \in (Current \cap Matching): <<other, selected>> \in Earlier

=============================================================================
