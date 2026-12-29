------------------------ MODULE CheckpointKillTrust ------------------------
EXTENDS Naturals, FiniteSets

(*
  Which kills reach the checkpoint (save_verdict, trust_kills, recheck_parallel_kills and
  check_after_kills in src/c/campaign.c). A failing trial is no proof that its mutant did it:
  - trials of a pool of workers disturb each other (a port, a lock);
  - a trial can leave something behind that fails every trial and control after it, until the user
    cleans up between two runs (dirty).
  A resumed run takes saved kills as final, so a kill may be saved only once a check that
  covers its cause has passed, wherever the run is interrupted.

  Abstraction: every kill of the pool is judged again. The program judges a sample first, and the rest
  when one of the sample does not repeat: what the sample misses is outside this model.
*)
CONSTANTS
  Mutants,
  MaxRuns,
  SaveAtOnce,     \* broken: a kill is saved when its trial ends
  SkipOnOOM,      \* broken: failure to allocate the sample skips serial confirmation
  KeepUnstable,   \* broken: transient failures become final on resume
  TrustPoolKills  \* broken: a control during the recheck confirms kills of the pool as well

VARIABLES
  truth,    \* what each mutant's own trial would show, alone in a clean tree
  verdict,  \* of the current run
  held,     \* a kill to be confirmed: "pool" (beside other trials), "serial", or "no"
  saved,    \* the checkpoint
  phase, pool, dirty, runs

vars == <<truth, verdict, held, saved, phase, pool, dirty, runs>>

Verdicts == {"none", "killed", "survived", "unstable"}

Init ==
  /\ truth \in [Mutants -> {"killed", "survived"}]
  /\ verdict = [m \in Mutants |-> "none"]
  /\ held = [m \in Mutants |-> "no"]
  /\ saved = [m \in Mutants |-> "none"]
  /\ phase = "judge"
  /\ pool \in BOOLEAN
  /\ dirty = FALSE
  /\ runs = 1

(* A trial of m, beside others or alone *)
Trial(m, beside) ==
  \E v \in IF truth[m] = "killed" \/ dirty THEN {"killed"}
           ELSE IF beside THEN {"killed", "survived"} ELSE {"survived"} :
    /\ verdict' = [verdict EXCEPT ![m] = v]
    /\ held' = [held EXCEPT ![m] = IF v # "killed" THEN "no" ELSE IF beside THEN "pool" ELSE "serial"]
    /\ saved' = IF v = "killed" /\ ~SaveAtOnce THEN saved ELSE [saved EXCEPT ![m] = v]
    \* the failing test may have skipped its cleanup
    /\ dirty' \in IF truth[m] = "killed" THEN {dirty, TRUE} ELSE {dirty}
    /\ UNCHANGED <<truth, phase, pool, runs>>

Judge(m) == phase = "judge" /\ verdict[m] = "none" /\ Trial(m, pool)

Rejudge(m) == phase \in {"recheck", "serialAll"} /\ held[m] = "pool" /\ Trial(m, FALSE)

Confirm(S) ==
  /\ held' = [m \in Mutants |-> IF m \in S THEN "no" ELSE held[m]]
  /\ saved' = [m \in Mutants |-> IF m \in S THEN "killed" ELSE saved[m]]

(* A control some trials need, run while no other trial runs. A failing one confirms nothing *)
ControlBetween ==
  /\ phase \in {"recheck", "serialAll"} \/ (phase = "judge" /\ ~pool)
  /\ ~dirty
  /\ Confirm({m \in Mutants : held[m] = "serial" \/ (TrustPoolKills /\ held[m] = "pool")})
  /\ UNCHANGED <<truth, verdict, phase, pool, dirty, runs>>

EndJudge ==
  /\ phase = "judge"
  /\ \A m \in Mutants : verdict[m] # "none"
  /\ phase' \in IF pool THEN {"recheck", IF SkipOnOOM THEN "control" ELSE "serialAll"} ELSE {"control"}
  /\ UNCHANGED <<truth, verdict, held, saved, pool, dirty, runs>>

EndRecheck ==
  /\ phase \in {"recheck", "serialAll"}
  /\ \A m \in Mutants : held[m] # "pool"
  /\ phase' = "control"
  /\ UNCHANGED <<truth, verdict, held, saved, pool, dirty, runs>>

LastControl ==
  /\ phase = "control"
  /\ phase' = "done"
  /\ LET open == {m \in Mutants : held[m] # "no"} IN
     IF ~dirty
     THEN Confirm(open) /\ UNCHANGED verdict
     ELSE /\ verdict' = [m \in Mutants |-> IF m \in open THEN "unstable" ELSE verdict[m]]
          /\ saved' = [m \in Mutants |-> IF m \in open THEN "unstable" ELSE saved[m]]
          /\ held' = [m \in Mutants |-> "no"]
  /\ UNCHANGED <<truth, pool, dirty, runs>>

Interrupt ==
  /\ phase \in {"judge", "recheck", "serialAll", "control"}
  /\ phase' = "stopped"
  /\ UNCHANGED <<truth, verdict, held, saved, pool, dirty, runs>>

(* The next run, with any --jobs, after the user removed what was left (its baseline fails otherwise) *)
Resume ==
  /\ phase \in {"stopped", "done"}
  /\ runs < MaxRuns
  /\ runs' = runs + 1
  /\ phase' = "judge"
  /\ pool' \in BOOLEAN
  /\ dirty' = FALSE
  /\ verdict' = [m \in Mutants |-> IF saved[m] = "unstable" /\ ~KeepUnstable THEN "none" ELSE saved[m]]
  /\ held' = [m \in Mutants |-> "no"]
  /\ UNCHANGED <<truth, saved>>

Next ==
  \/ \E m \in Mutants : Judge(m) \/ Rejudge(m)
  \/ ControlBetween
  \/ EndJudge
  \/ EndRecheck
  \/ LastControl
  \/ Interrupt
  \/ Resume

Spec == Init /\ [][Next]_vars

TypeOK ==
  /\ verdict \in [Mutants -> Verdicts]
  /\ saved \in [Mutants -> Verdicts]
  /\ held \in [Mutants -> {"no", "pool", "serial"}]
  /\ phase \in {"judge", "recheck", "serialAll", "control", "done", "stopped"}
  /\ pool \in BOOLEAN /\ dirty \in BOOLEAN /\ runs \in 1..MaxRuns

RetryTransient == phase = "judge" => \A m \in Mutants : verdict[m] # "unstable"

\* A kill that is still to be confirmed is not in the checkpoint
UnconfirmedNotSaved == \A m \in Mutants : held[m] # "no" => saved[m] # "killed"

\* What a resumed run takes as final is a kill of the mutant's own
NoFalseKillSaved == \A m \in Mutants : saved[m] = "killed" => truth[m] = "killed"

\* So is every kill a run that was not interrupted reports, resumed or not
NoFalseKillReported == phase = "done" => \A m \in Mutants : verdict[m] = "killed" => truth[m] = "killed"

=============================================================================
