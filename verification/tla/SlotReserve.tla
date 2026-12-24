--------------------------- MODULE SlotReserve ---------------------------
(* One action per locked counter update in assign_site_ids. With Split,
   the decision uses a separate, earlier read of the counter. *)
EXTENDS Integers, FiniteSets

CONSTANT Split
Units == 1..4
SwitchLimit == 6
Capacity == 7
VARIABLES used, pending, observed, switched, reserved
vars == <<used, pending, observed, switched, reserved>>

Init ==
  /\ used = 0
  /\ pending = Units
  /\ observed = [u \in Units |-> -1]
  /\ switched = {}
  /\ reserved = {}

Read(u) ==
  /\ Split
  /\ observed[u] = -1
  /\ observed' = [observed EXCEPT ![u] = used]
  /\ UNCHANGED <<used, pending, switched, reserved>>

Reserve(u) ==
  LET check == IF Split THEN observed[u] ELSE used
      all == check + 3 <= SwitchLimit
      count == IF all THEN 3 ELSE IF used < Capacity THEN 1 ELSE 0
      ids == (used + 1)..(used + count)
  IN /\ check >= 0
     /\ pending' = pending \ {u}
     /\ used' = used + count
     /\ reserved' = reserved \cup ids
     /\ switched' = IF all THEN switched \cup ids ELSE switched
     /\ UNCHANGED observed

Next == \E u \in pending : Read(u) \/ Reserve(u)
WithinLimits == switched \subseteq 1..SwitchLimit /\ used <= Capacity /\ Cardinality(reserved) = used
=============================================================================
