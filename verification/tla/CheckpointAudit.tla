------------------------ MODULE CheckpointAudit ------------------------
EXTENDS Sequences

(* One candidate. An audit can check a fresh or restored verdict. Each
   successful append supersedes every earlier record for that candidate. *)
CONSTANTS Invalidate, StopOnFailure, Exclusive
VARIABLES records, verdict, phase
vars == <<records, verdict, phase>>
Final == {"killed", "survived"}
Load(log) == LET last == log[Len(log)] IN IF last \in Final THEN last ELSE "pending"

Init ==
  /\ records = <<>>
  /\ verdict = "pending"
  /\ phase = "trial"

Trial ==
  /\ phase = "trial"
  /\ verdict' \in Final
  /\ records' = Append(records, verdict')
  /\ phase' = "saved"

ResumeForAudit ==
  /\ phase = "saved"
  /\ verdict' = Load(records)
  /\ phase' = "audit"
  /\ UNCHANGED records

BeginAudit ==
  /\ phase \in {"saved", "audit"}
  /\ UNCHANGED verdict
  /\ \E writable \in BOOLEAN :
       /\ records' = IF Invalidate /\ writable THEN Append(records, "pending") ELSE records
       /\ phase' = IF writable \/ ~StopOnFailure THEN "checking" ELSE "ioError"

(* One other campaign tries to save its ordinary result while the audit owns
   the checkpoint. With the run lock it cannot load or append. *)
ConcurrentAppend ==
  /\ phase = "checking"
  /\ phase' = "contended"
  /\ UNCHANGED verdict
  /\ \E other \in Final : records' = IF Exclusive THEN records ELSE Append(records, other)

Audit ==
  /\ phase \in {"checking", "contended"}
  /\ verdict' \in {verdict, "disagreement", "interrupted"}
  /\ \E saved \in BOOLEAN :
       /\ records' = IF saved /\ verdict' # "interrupted" THEN Append(records, verdict') ELSE records
       /\ phase' = IF saved /\ verdict' \in Final THEN "agreed" ELSE "uncertain"

ResumeWithoutAudit ==
  /\ phase \in {"uncertain", "agreed"}
  /\ verdict' = Load(records)
  /\ phase' = IF phase = "uncertain" THEN "retry" ELSE "reuse"
  /\ UNCHANGED records

Next == Trial \/ ResumeForAudit \/ BeginAudit \/ ConcurrentAppend \/ Audit \/ ResumeWithoutAudit
Spec == Init /\ [][Next]_vars
RetryDisagreement == phase = "retry" => verdict = "pending"
KeepAgreement == phase = "reuse" => verdict = records[1]
=============================================================================
