--------------------------- MODULE BuildCopyMerge ---------------------------
EXTENDS Integers, FiniteSets

(*
  One source mutant compiled into several objects ("build copies"), evaluated
  by concurrent workers with a crash-recoverable checkpoint keyed by mutant ID.
  All copies share the ID, so the checkpoint holds at most one row per group.

  Mirrors campaign.c: collapse_build_copies (before evaluation),
  eval_worker_fn + tmt_checkpoint_append (no_checkpoint suppresses per-copy
  rows while several copies remain), merge_build_copies (after evaluation) and
  tmt_checkpoint_load (a row applies to every remaining copy).
*)

CONSTANTS Copies, MaxCrashes

ASSUME Copies # {} /\ MaxCrashes \in Nat

Verdicts == {"killed", "gap", "unreached"}

Rank(v) == CASE v = "killed" -> 3 [] v = "gap" -> 2 [] v = "unreached" -> 1 [] OTHER -> 0

\* Strongest verdict over a non-empty set of verdicts
Best(S) == CHOOSE v \in S : \A w \in S : Rank(v) >= Rank(w)

VARIABLES
  truth,       \* [Copies -> Verdicts]: what evaluating each copy yields (fixed for the campaign)
  dropAllowed, \* BOOLEAN: baseline "unreached" is trustworthy and --verify-unreached is off
  phase,       \* "start" | "eval" | "merged"
  kept,        \* SUBSET Copies still evaluated after the collapse step
  result,      \* [Copies -> Verdicts \cup {"none"}]
  checkpoint,  \* Verdicts \cup {"none"}: the single row for this mutant ID (survives crashes)
  final,       \* Verdicts \cup {"none"}: reported verdict
  crashes      \* Nat

vars == <<truth, dropAllowed, phase, kept, result, checkpoint, final, crashes>>

Reached == {c \in Copies : truth[c] # "unreached"}

Init ==
  /\ truth \in [Copies -> Verdicts]
  /\ dropAllowed \in BOOLEAN
  /\ phase = "start"
  /\ kept = {}
  /\ result = [c \in Copies |-> "none"]
  /\ checkpoint = "none"
  /\ final = "none"
  /\ crashes = 0

\* Collapse, then apply the checkpoint row to every remaining copy
Begin ==
  /\ phase = "start"
  /\ \E k \in SUBSET Copies :
       /\ k # {}
       /\ IF ~dropAllowed THEN k = Copies
          ELSE IF Reached # {} THEN k = Reached
          ELSE Cardinality(k) = 1
       /\ kept' = k
       /\ result' = [c \in Copies |-> IF c \in k THEN checkpoint ELSE "none"]
  /\ phase' = "eval"
  /\ UNCHANGED <<truth, dropAllowed, checkpoint, final, crashes>>

\* A worker evaluates one pending copy; a row is written only when it is the sole copy
Evaluate(c) ==
  /\ phase = "eval"
  /\ c \in kept
  /\ result[c] = "none"
  /\ result' = [result EXCEPT ![c] = truth[c]]
  /\ checkpoint' = IF Cardinality(kept) = 1 THEN truth[c] ELSE checkpoint
  /\ UNCHANGED <<truth, dropAllowed, phase, kept, final, crashes>>

\* Fold the remaining copies; a multi-copy group gets its single row here
Merge ==
  /\ phase = "eval"
  /\ \A c \in kept : result[c] # "none"
  /\ final' = Best({result[c] : c \in kept})
  /\ checkpoint' = IF Cardinality(kept) > 1 THEN Best({result[c] : c \in kept}) ELSE checkpoint
  /\ phase' = "merged"
  /\ UNCHANGED <<truth, dropAllowed, kept, result, crashes>>

\* Crash at any point before the report; only the checkpoint file survives
Crash ==
  /\ phase \in {"start", "eval"}
  /\ crashes < MaxCrashes
  /\ crashes' = crashes + 1
  /\ phase' = "start"
  /\ kept' = {}
  /\ result' = [c \in Copies |-> "none"]
  /\ final' = "none"
  /\ UNCHANGED <<truth, dropAllowed, checkpoint>>

Next ==
  \/ Begin
  \/ \E c \in Copies : Evaluate(c)
  \/ Merge
  \/ Crash
  \/ (phase = "merged" /\ UNCHANGED vars)

Spec == Init /\ [][Next]_vars

TypeOK ==
  /\ truth \in [Copies -> Verdicts]
  /\ phase \in {"start", "eval", "merged"}
  /\ kept \subseteq Copies
  /\ result \in [Copies -> Verdicts \cup {"none"}]
  /\ checkpoint \in Verdicts \cup {"none"}
  /\ final \in Verdicts \cup {"none"}

Strongest == Best({truth[c] : c \in Copies})

\* The reported verdict is the strongest evidence any copy can produce, with or without crashes
MergedVerdictIsStrongest == phase = "merged" => final = Strongest

\* A checkpoint row never records a weaker verdict than the group's merged verdict
CheckpointNeverWeaker == checkpoint # "none" => checkpoint = Strongest

\* A copy the tests never execute cannot mask a sibling that was killed or survived
UnreachedNeverMasks ==
  (phase = "merged" /\ Reached # {}) => final # "unreached"

=============================================================================
