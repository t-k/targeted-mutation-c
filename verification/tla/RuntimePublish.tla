---------------------------- MODULE RuntimePublish ----------------------------
(*
 * TLA+ model for low-lock baseline observation recording, flush, and fork safety
 * in tmt_c_rt.c.
 *
 * Verifies:
 * 1. Lock-free "already subsumed" fast-path never misses an observation that
 *    would widen [max_below, min_above] or set a new order-class/eq bit,
 *    provided values (max_below/min_above) are written BEFORE publishing
 *    has_below/has_above flags (or under lock with release/acquire ordering).
 * 2. Any observation recorded after flush begins is detected via post_flush_obs
 *    rather than silently dropped (preserving --deterministic soundness).
 * 3. Fork child starts with clean slot state and never inherits parent's flushed
 *    flag or partial observations.
 *)
EXTENDS Naturals, FiniteSets

CONSTANTS Threads, Values, DropPostFlush, ForkKeepsState

VARIABLES
  (* Published slot state: values and flags *)
  has_below,
  max_below,
  has_eq,
  has_above,
  min_above,
  (* Lock and flush protocol *)
  lock_holder,     (* 0 = unlocked, t in Threads = held *)
  flushed,
  post_flush_obs,
  (* Ground truth of all values observed by threads before flush *)
  observed_pre_flush,
  (* Ground truth of whether any thread observed a value after flush *)
  saw_post_flush,
  (* This process is a fork child that has recorded nothing of its own yet *)
  fresh_child,
  (* Per-thread PC and pending value *)
  pc,
  pending_val

vars == <<has_below, max_below, has_eq, has_above, min_above,
          lock_holder, flushed, post_flush_obs, observed_pre_flush,
          saw_post_flush, fresh_child, pc, pending_val>>

K == 2  (* threshold *)

TypeOK ==
  /\ has_below \in BOOLEAN
  /\ max_below \in Values \cup {0}
  /\ has_eq \in BOOLEAN
  /\ has_above \in BOOLEAN
  /\ min_above \in Values \cup {99}
  /\ lock_holder \in Threads \cup {0}
  /\ flushed \in BOOLEAN
  /\ post_flush_obs \in BOOLEAN
  /\ observed_pre_flush \subseteq Values
  /\ saw_post_flush \in BOOLEAN
  /\ fresh_child \in BOOLEAN
  /\ pc \in [Threads -> {"idle", "check_fast", "locked_write_val", "locked_pub_flag", "done"}]
  /\ pending_val \in [Threads -> Values]

Init ==
  /\ has_below = FALSE
  /\ max_below = 0
  /\ has_eq = FALSE
  /\ has_above = FALSE
  /\ min_above = 99
  /\ lock_holder = 0
  /\ flushed = FALSE
  /\ post_flush_obs = FALSE
  /\ observed_pre_flush = {}
  /\ saw_post_flush = FALSE
  /\ fresh_child = FALSE
  /\ pc = [t \in Threads |-> "idle"]
  /\ pending_val = [t \in Threads |-> K]

(* Predicate: value v is already subsumed by published state *)
Subsumed(v) ==
  IF v < K THEN (has_below /\ v <= max_below)
  ELSE IF v = K THEN has_eq
  ELSE (has_above /\ min_above <= v)

(* Thread starts observing value v *)
StartObs(t, v) ==
  /\ pc[t] = "idle"
  /\ pc' = [pc EXCEPT ![t] = "check_fast"]
  /\ pending_val' = [pending_val EXCEPT ![t] = v]
  /\ fresh_child' = FALSE
  /\ UNCHANGED <<has_below, max_below, has_eq, has_above, min_above,
                 lock_holder, flushed, post_flush_obs, observed_pre_flush, saw_post_flush>>

(* Lock-free fast-path: if already subsumed and not flushed, skip lock *)
FastSkip(t) ==
  /\ pc[t] = "check_fast"
  /\ ~flushed
  /\ Subsumed(pending_val[t])
  /\ observed_pre_flush' = observed_pre_flush \cup {pending_val[t]}
  /\ pc' = [pc EXCEPT ![t] = "done"]
  /\ UNCHANGED <<has_below, max_below, has_eq, has_above, min_above,
                 lock_holder, flushed, post_flush_obs, saw_post_flush, fresh_child, pending_val>>

(* Slow path: acquire lock *)
AcquireLock(t) ==
  /\ pc[t] = "check_fast"
  /\ (flushed \/ ~Subsumed(pending_val[t]))
  /\ lock_holder = 0
  /\ lock_holder' = t
  /\ pc' = [pc EXCEPT ![t] = "locked_write_val"]
  /\ UNCHANGED <<has_below, max_below, has_eq, has_above, min_above,
                 flushed, post_flush_obs, observed_pre_flush, saw_post_flush, fresh_child, pending_val>>

(* Under lock: write payload value FIRST before publishing flag (release order) *)
WriteVal(t) ==
  /\ pc[t] = "locked_write_val"
  /\ lock_holder = t
  /\ LET v == pending_val[t] IN
     IF flushed THEN
       /\ post_flush_obs' = IF DropPostFlush THEN post_flush_obs ELSE TRUE
       /\ saw_post_flush' = TRUE
       /\ UNCHANGED <<has_below, max_below, has_eq, has_above, min_above, observed_pre_flush>>
     ELSE
       /\ observed_pre_flush' = observed_pre_flush \cup {v}
       /\ max_below' = IF v < K /\ (~has_below \/ v > max_below) THEN v ELSE max_below
       /\ min_above' = IF v > K /\ (~has_above \/ v < min_above) THEN v ELSE min_above
       /\ UNCHANGED <<has_below, has_eq, has_above, post_flush_obs, saw_post_flush>>
  /\ pc' = [pc EXCEPT ![t] = "locked_pub_flag"]
  /\ UNCHANGED <<lock_holder, flushed, fresh_child, pending_val>>

(* Under lock: publish flag AFTER value is written, then release lock *)
PublishAndUnlock(t) ==
  /\ pc[t] = "locked_pub_flag"
  /\ lock_holder = t
  /\ LET v == pending_val[t] IN
     IF ~flushed THEN
       /\ has_below' = IF v < K THEN TRUE ELSE has_below
       /\ has_eq'    = IF v = K THEN TRUE ELSE has_eq
       /\ has_above' = IF v > K THEN TRUE ELSE has_above
     ELSE
       /\ UNCHANGED <<has_below, has_eq, has_above>>
  /\ lock_holder' = 0
  /\ pc' = [pc EXCEPT ![t] = "done"]
  /\ UNCHANGED <<max_below, min_above, flushed, post_flush_obs, observed_pre_flush, saw_post_flush, fresh_child, pending_val>>

(* Flush acquires lock, marks flushed = TRUE, releases lock *)
Flush ==
  /\ ~flushed
  /\ lock_holder = 0
  /\ flushed' = TRUE
  /\ fresh_child' = FALSE
  /\ UNCHANGED <<has_below, max_below, has_eq, has_above, min_above,
                 lock_holder, post_flush_obs, observed_pre_flush, saw_post_flush, pc, pending_val>>

(* Fork child resets slot/flush state under atfork prepare/child lock.
   ForkKeepsState is the bug of leaving the parent's published state in the child: the ground truth
   of the child starts empty either way *)
ForkChildReset ==
  /\ lock_holder = 0
  /\ \A t \in Threads : pc[t] \in {"idle", "done"}
  /\ IF ForkKeepsState THEN
       UNCHANGED <<has_below, max_below, has_eq, has_above, min_above, flushed, post_flush_obs>>
     ELSE
       /\ has_below' = FALSE
       /\ max_below' = 0
       /\ has_eq' = FALSE
       /\ has_above' = FALSE
       /\ min_above' = 99
       /\ flushed' = FALSE
       /\ post_flush_obs' = FALSE
  /\ observed_pre_flush' = {}
  /\ saw_post_flush' = FALSE
  /\ fresh_child' = TRUE
  /\ pc' = [t \in Threads |-> "idle"]
  /\ UNCHANGED <<lock_holder, pending_val>>

Next ==
  \/ (\E t \in Threads, v \in Values : StartObs(t, v))
  \/ (\E t \in Threads : FastSkip(t) \/ AcquireLock(t) \/ WriteVal(t) \/ PublishAndUnlock(t))
  \/ Flush
  \/ ForkChildReset

Spec == Init /\ [][Next]_vars

(* Safety Invariant 1: Well-formedness of published state at ALL times (even mid-update!) *)
PublishedWellFormed ==
  /\ (has_below => max_below < K /\ max_below \in Values)
  /\ (has_above => min_above > K /\ min_above \in Values)

(* Safety Invariant 2: Once flushed and lock released, every pre-flush observation is captured *)
FlushSound ==
  (flushed /\ lock_holder = 0) =>
    \A v \in observed_pre_flush :
      /\ (v < K => (has_below /\ v <= max_below))
      /\ (v = K => has_eq)
      /\ (v > K => (has_above /\ min_above <= v))

(* Safety Invariant 3: Any post-flush observation is always flagged via post_flush_obs *)
PostFlushDetected ==
  saw_post_flush => post_flush_obs

(* Safety Invariant 4: a fork child starts with clean slots, unflushed: nothing of the parent *)
ForkChildClean ==
  fresh_child =>
    /\ ~has_below /\ max_below = 0
    /\ ~has_eq
    /\ ~has_above /\ min_above = 99
    /\ ~flushed /\ ~post_flush_obs
    /\ lock_holder = 0

(* Safety Invariant 5: nothing is published that this process did not observe, so a value seen only
   by the parent never reaches the child's trace *)
PublishedObserved ==
  /\ has_below => max_below \in observed_pre_flush
  /\ has_eq => K \in observed_pre_flush
  /\ has_above => min_above \in observed_pre_flush

=============================================================================
