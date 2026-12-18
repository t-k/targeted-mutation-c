---------------------------- MODULE CopyBaseline ----------------------------
(* Safety model for skipping the redundant project-dir baseline test when
   --source-only and --clone-exclude are both active and the build copy
   itself will run the unmutated build and test check.
   All 32 combinations of mode flags are explored in a single TLC run. *)

EXTENDS Naturals

VARIABLES
  source_only,
  clone_exclude,
  report_only,
  has_copy_mutants,
  copy_passes,
  phase,            \* "init", "project_base", "copy_check", "eval", "failed", "done"
  base_runs,        \* number of unmutated test runs executed
  verified_in_copy,
  verified_in_proj

mode_vars == <<source_only, clone_exclude, report_only, has_copy_mutants, copy_passes>>
vars == <<source_only, clone_exclude, report_only, has_copy_mutants, copy_passes,
          phase, base_runs, verified_in_copy, verified_in_proj>>

SkipProjBase ==
  source_only /\ clone_exclude /\ ~report_only /\ has_copy_mutants

Init ==
  /\ source_only \in BOOLEAN
  /\ clone_exclude \in BOOLEAN
  /\ report_only \in BOOLEAN
  /\ has_copy_mutants \in BOOLEAN
  /\ copy_passes \in BOOLEAN
  /\ phase = "init"
  /\ base_runs = 0
  /\ verified_in_copy = FALSE
  /\ verified_in_proj = FALSE

StepInit ==
  /\ phase = "init"
  /\ IF SkipProjBase
     THEN phase' = "copy_check"
     ELSE phase' = "project_base"
  /\ UNCHANGED <<mode_vars, base_runs, verified_in_copy, verified_in_proj>>

StepProjectBasePass ==
  /\ phase = "project_base"
  /\ base_runs' = base_runs + 1
  /\ verified_in_proj' = TRUE
  /\ IF clone_exclude /\ ~report_only /\ has_copy_mutants
     THEN phase' = "copy_check"
     ELSE phase' = IF report_only THEN "done" ELSE "eval"
  /\ UNCHANGED <<mode_vars, verified_in_copy>>

StepProjectBaseFail ==
  /\ phase = "project_base"
  /\ base_runs' = base_runs + 1
  /\ phase' = "failed"
  /\ UNCHANGED <<mode_vars, verified_in_copy, verified_in_proj>>

StepCopyCheck ==
  /\ phase = "copy_check"
  /\ base_runs' = base_runs + 1
  /\ IF copy_passes
     THEN /\ verified_in_copy' = TRUE
          /\ phase' = "eval"
     ELSE /\ verified_in_copy' = FALSE
          /\ phase' = "failed"
  /\ UNCHANGED <<mode_vars, verified_in_proj>>

StepEval ==
  /\ phase = "eval"
  /\ phase' = "done"
  /\ UNCHANGED <<mode_vars, base_runs, verified_in_copy, verified_in_proj>>

StepTerminal ==
  /\ phase \in {"done", "failed"}
  /\ UNCHANGED vars

Next ==
  \/ StepInit
  \/ StepProjectBasePass
  \/ StepProjectBaseFail
  \/ StepCopyCheck
  \/ StepEval
  \/ StepTerminal

EvalRequiresBaseline ==
  (phase = "eval") => (verified_in_proj \/ verified_in_copy)

CopyMutantsRequireCopyCheck ==
  (phase = "eval" /\ clone_exclude /\ has_copy_mutants) => verified_in_copy

NoDuplicateSourceOnlyBaseline ==
  (source_only /\ clone_exclude /\ ~report_only /\ has_copy_mutants) => (base_runs <= 1)

ReportOnlyNeverEvals ==
  report_only => (phase /= "eval")

=============================================================================
