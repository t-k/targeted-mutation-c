------------------------ MODULE HeaderBuildContext ------------------------
EXTENDS FiniteSets

\* Each key represents a distinct (source, directory, argv) context.
CONSTANTS Current, Failed, Stale, Owners, Earlier
ASSUME /\ Current \cap Stale = {}
       /\ Failed \cap (Current \cup Stale) = {}
       /\ Owners \subseteq (Current \cup Failed \cup Stale)
       /\ Earlier \subseteq ((Current \cup Failed \cup Stale) \X (Current \cup Failed \cup Stale))

EarlierFixture == {<<"old", "a">>, <<"old", "a2">>, <<"failed", "a">>, <<"a", "a2">>}

VARIABLES writing, finished, published, selected, read
vars == <<writing, finished, published, selected, read>>
None == "none"

Init == /\ writing = {}
        /\ finished = {}
        /\ published = Stale
        /\ selected = None
        /\ read = FALSE

Begin(k) == /\ k \in (Current \cup Failed) \ (writing \cup finished)
            /\ writing' = writing \cup {k}
            /\ UNCHANGED <<finished, published, selected, read>>

Finish(k) == /\ k \in writing
             /\ writing' = writing \ {k}
             /\ finished' = finished \cup {k}
             /\ published' = (IF k \in Current THEN published \cup {k} ELSE published)
             /\ UNCHANGED <<selected, read>>

Candidates == published \cap Current \cap Owners

Read == /\ ~read
        /\ (Current \cup Failed) \subseteq finished
        /\ selected' = IF Candidates = {} THEN None ELSE
                         CHOOSE k \in Candidates:
                           ~\E other \in Candidates: <<other, k>> \in Earlier
        /\ read' = TRUE
        /\ UNCHANGED <<writing, finished, published>>

Next == Read \/ \E k \in (Current \cup Failed): Begin(k) \/ Finish(k)
Spec == Init /\ [][Next]_vars

AtomicVisibility == (writing \cup Failed) \cap published = {}
CurrentOwnerOnly == selected # None => selected \in (Current \cap Owners \cap published)
OrderIndependent == read =>
  IF Current \cap Owners = {} THEN selected = None ELSE
    /\ selected # None
    /\ ~\E other \in (Current \cap Owners): <<other, selected>> \in Earlier

=============================================================================
