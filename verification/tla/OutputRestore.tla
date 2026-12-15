---- MODULE OutputRestore ----
\* One program path during a run: what --restore-outputs saves before a link and puts back at the end.
VARIABLES path, saved, logged, foreign, done
vars == <<path, saved, logged, foreign, done>>
Init == /\ path \in {"none", "plain", "instrumented-before"}
        /\ saved = "none" /\ logged = FALSE /\ foreign = FALSE /\ done = FALSE
\* A link may run twice (the stale-object retry): only a program that is not instrumented is saved
Link == /\ ~done
        /\ saved' = IF saved = "none" /\ path \in {"plain", "foreign"} THEN path ELSE saved
        /\ path' = "instrumented" /\ logged' = TRUE /\ foreign' = FALSE /\ UNCHANGED done
Rewrite == /\ ~done /\ path' = "foreign" /\ foreign' = TRUE /\ UNCHANGED <<saved, logged, done>>
Settle == /\ ~done /\ done' = TRUE
          /\ path' = IF logged /\ path = "instrumented" THEN saved ELSE path
          /\ UNCHANGED <<saved, logged, foreign>>
Next == Link \/ Rewrite \/ Settle
Safe == /\ saved \notin {"instrumented", "instrumented-before"}
        /\ done => path # "instrumented"
        /\ (done /\ foreign) => path = "foreign"
====
