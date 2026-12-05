module TmtCInterval

module U32 = FStar.UInt32
module U64 = FStar.UInt64
module T = TmtCTypes

// Order-class bitmask constants (4-bit: supports NaN unordered for F64)
let mask_below     : U32.t = 1ul
let mask_eq        : U32.t = 2ul
let mask_above     : U32.t = 4ul
let mask_unordered : U32.t = 8ul

// Unsigned-ranked observation summary for a comparison `lhs <op> k`.
// Signed domains (I32/I64) map values via order-preserving rank `u ^ (1ULL << 63)`
// into U64 before calling this module, so INT64_MIN maps to 0 and INT64_MAX to UINT64_MAX.
type obs_u64 = {
  has_below: bool;
  max_below: U64.t;
  has_eq: bool;
  has_above: bool;
  min_above: U64.t
}

type threshold_plan_u64 = {
  has_lower: bool;
  lower_threshold: U64.t;
  lower_witness: U64.t;
  undist_lo: U64.t;
  has_upper: bool;
  upper_threshold: U64.t;
  upper_witness: U64.t;
  undist_hi: U64.t;
  boundary_flip_diverges: bool
}

// Pure mathematical semantics of relational/equality operators over integers.
let eval_cmp_spec (op: U32.t) (x: int) (k: int) : bool =
  if op = T.op_lt then x < k
  else if op = T.op_le then x <= k
  else if op = T.op_gt then x > k
  else if op = T.op_ge then x >= k
  else if op = T.op_eq then x = k
  else if op = T.op_ne then x <> k
  else false

// Well-formedness of an observation relative to threshold k and domain bounds [lo_b, hi_b].
let obs_wf (obs: obs_u64) (k: int) (lo_b: int) (hi_b: int) : prop =
  lo_b <= k /\ k <= hi_b /\
  (obs.has_below ==> (lo_b <= U64.v obs.max_below /\ U64.v obs.max_below < k)) /\
  (obs.has_above ==> (k < U64.v obs.min_above /\ U64.v obs.min_above <= hi_b))

// Executable well-formedness check used on decoded trace files before trusting observations.
let obs_wf_check_u64 (obs: obs_u64) (k: U64.t) (lo_b: U64.t) (hi_b: U64.t) : bool =
  U64.lte lo_b k && U64.lte k hi_b &&
  (if obs.has_below then U64.lte lo_b obs.max_below && U64.lt obs.max_below k else true) &&
  (if obs.has_above then U64.lt k obs.min_above && U64.lte obs.min_above hi_b else true)

let obs_wf_check_iff (obs: obs_u64) (k: U64.t) (lo_b: U64.t) (hi_b: U64.t)
  : Lemma (ensures obs_wf_check_u64 obs k lo_b hi_b == true <==> obs_wf obs (U64.v k) (U64.v lo_b) (U64.v hi_b))
  = ()

// Consistency predicate: every observed value x in [lo_b, hi_b] is captured by obs.
let obs_consistent (obs: obs_u64) (k: int) (x: int) : prop =
  (x < k ==> (obs.has_below /\ x <= U64.v obs.max_below)) /\
  (x == k ==> obs.has_eq) /\
  (x > k ==> (obs.has_above /\ U64.v obs.min_above <= x))

// Merging two observations preserves both obs_wf and obs_consistent.
let merge_obs_u64 (a: obs_u64) (b: obs_u64) : obs_u64 =
  let has_below = a.has_below || b.has_below in
  let max_below =
    if a.has_below && b.has_below then (if U64.gt a.max_below b.max_below then a.max_below else b.max_below)
    else if a.has_below then a.max_below
    else b.max_below
  in
  let has_above = a.has_above || b.has_above in
  let min_above =
    if a.has_above && b.has_above then (if U64.lt a.min_above b.min_above then a.min_above else b.min_above)
    else if a.has_above then a.min_above
    else b.min_above
  in
  {
    has_below;
    max_below;
    has_eq = a.has_eq || b.has_eq;
    has_above;
    min_above
  }

let merge_preserves_wf (a b: obs_u64) (k lo_b hi_b: int)
  : Lemma (requires obs_wf a k lo_b hi_b /\ obs_wf b k lo_b hi_b)
          (ensures obs_wf (merge_obs_u64 a b) k lo_b hi_b)
  = ()

let merge_preserves_consistent (a b: obs_u64) (k x: int)
  : Lemma (requires obs_consistent a k x \/ obs_consistent b k x)
          (ensures obs_consistent (merge_obs_u64 a b) k x)
  = ()

// Bounded O(1) verified threshold synthesizer over domain [lo_b, hi_b].
// Produces nearest adjacent thresholds (k-1, k+1), exact distinguishing witnesses,
// and the full undistinguished threshold interval [undist_lo, undist_hi].
let synthesize_bounded_u64
  (op: U32.t) (k: U64.t) (lo_b: U64.t) (hi_b: U64.t) (obs: obs_u64)
  : threshold_plan_u64 =
  if not (obs_wf_check_u64 obs k lo_b hi_b) then
    {
      has_lower = false; lower_threshold = k; lower_witness = k; undist_lo = k;
      has_upper = false; upper_threshold = k; upper_witness = k; undist_hi = k;
      boundary_flip_diverges = false
    }
  else
    let can_dec = U64.gt k lo_b in
    let can_inc = U64.lt k hi_b in
    let k_minus_1 = if can_dec then U64.sub k 1UL else k in
    let k_plus_1 = if can_inc then U64.add k 1UL else k in
    if op = T.op_lt || op = T.op_ge then
      let has_lower = can_dec && (if obs.has_below then U64.lt obs.max_below k_minus_1 else true) in
      let has_upper = can_inc && (not obs.has_eq) && (if obs.has_above then U64.gt obs.min_above k else true) in
      let undist_lo =
        if not has_lower then k
        else if obs.has_below then U64.add obs.max_below 1UL
        else lo_b
      in
      let undist_hi =
        if not has_upper then k
        else if obs.has_above then obs.min_above
        else hi_b
      in
      {
        has_lower;
        lower_threshold = k_minus_1;
        lower_witness = k_minus_1;
        undist_lo;
        has_upper;
        upper_threshold = k_plus_1;
        upper_witness = k;
        undist_hi;
        boundary_flip_diverges = obs.has_eq
      }
    else if op = T.op_le || op = T.op_gt then
      let has_lower = can_dec && (not obs.has_eq) && (if obs.has_below then U64.lt obs.max_below k else true) in
      let has_upper = can_inc && (if obs.has_above then U64.gt obs.min_above k_plus_1 else true) in
      let undist_lo =
        if not has_lower then k
        else if obs.has_below then obs.max_below
        else lo_b
      in
      let undist_hi =
        if not has_upper then k
        else if obs.has_above then U64.sub obs.min_above 1UL
        else hi_b
      in
      {
        has_lower;
        lower_threshold = k_minus_1;
        lower_witness = k;
        undist_lo;
        has_upper;
        upper_threshold = k_plus_1;
        upper_witness = k_plus_1;
        undist_hi;
        boundary_flip_diverges = obs.has_eq
      }
    else
      {
        has_lower = false; lower_threshold = k; lower_witness = k; undist_lo = k;
        has_upper = false; upper_threshold = k; upper_witness = k; undist_hi = k;
        boundary_flip_diverges = false
      }

// Domain-specific entry points exported to C via KaRaMeL
let u32_max_u64 : U64.t = 4294967295UL
let u64_max_u64 : U64.t = 18446744073709551615UL
let i32_min_rank : U64.t = 9223372034707292160UL // (1ULL<<63) - (1ULL<<31)
let i32_max_rank : U64.t = 9223372039002259455UL // (1ULL<<63) + (1ULL<<31) - 1

let synthesize_u64 (op: U32.t) (k: U64.t) (obs: obs_u64) : threshold_plan_u64 =
  synthesize_bounded_u64 op k 0UL u64_max_u64 obs

let synthesize_i64 (op: U32.t) (k_rank: U64.t) (obs: obs_u64) : threshold_plan_u64 =
  synthesize_bounded_u64 op k_rank 0UL u64_max_u64 obs

let synthesize_u32 (op: U32.t) (k: U64.t) (obs: obs_u64) : threshold_plan_u64 =
  synthesize_bounded_u64 op k 0UL u32_max_u64 obs

let synthesize_i32 (op: U32.t) (k_rank: U64.t) (obs: obs_u64) : threshold_plan_u64 =
  synthesize_bounded_u64 op k_rank i32_min_rank i32_max_rank obs

// Theorem 1: Flipping a comparison boundary (< <-> <=, > <-> >=) diverges at x iff x == k.
let boundary_flip_diverges_iff_eq (op: U32.t) (x: int) (k: int)
  : Lemma (requires U32.v op >= 1 /\ U32.v op <= 4)
          (ensures (eval_cmp_spec op x k <> eval_cmp_spec (T.flip_cmp_op op) x k) <==> x == k)
  = ()

// Theorem 2: Lower synthesized threshold agrees with original on every observed input
// and strictly disagrees on the synthesized witness, staying within [lo_b, hi_b].
let lower_threshold_sound (op: U32.t) (k lo_b hi_b: U64.t) (obs: obs_u64) (x: int)
  : Lemma
      (requires
        U32.v op >= 1 /\ U32.v op <= 4 /\
        obs_wf obs (U64.v k) (U64.v lo_b) (U64.v hi_b) /\
        obs_consistent obs (U64.v k) x /\
        (synthesize_bounded_u64 op k lo_b hi_b obs).has_lower)
      (ensures
        (let p = synthesize_bounded_u64 op k lo_b hi_b obs in
         U64.v lo_b <= U64.v p.lower_threshold /\ U64.v p.lower_threshold <= U64.v hi_b /\
         U64.v lo_b <= U64.v p.lower_witness /\ U64.v p.lower_witness <= U64.v hi_b /\
         eval_cmp_spec op x (U64.v k) == eval_cmp_spec op x (U64.v p.lower_threshold) /\
         eval_cmp_spec op (U64.v p.lower_witness) (U64.v k) <>
           eval_cmp_spec op (U64.v p.lower_witness) (U64.v p.lower_threshold)))
  = ()

// Theorem 3: Upper synthesized threshold agrees with original on every observed input
// and strictly disagrees on the synthesized witness, staying within [lo_b, hi_b].
let upper_threshold_sound (op: U32.t) (k lo_b hi_b: U64.t) (obs: obs_u64) (x: int)
  : Lemma
      (requires
        U32.v op >= 1 /\ U32.v op <= 4 /\
        obs_wf obs (U64.v k) (U64.v lo_b) (U64.v hi_b) /\
        obs_consistent obs (U64.v k) x /\
        (synthesize_bounded_u64 op k lo_b hi_b obs).has_upper)
      (ensures
        (let p = synthesize_bounded_u64 op k lo_b hi_b obs in
         U64.v lo_b <= U64.v p.upper_threshold /\ U64.v p.upper_threshold <= U64.v hi_b /\
         U64.v lo_b <= U64.v p.upper_witness /\ U64.v p.upper_witness <= U64.v hi_b /\
         eval_cmp_spec op x (U64.v k) == eval_cmp_spec op x (U64.v p.upper_threshold) /\
         eval_cmp_spec op (U64.v p.upper_witness) (U64.v k) <>
           eval_cmp_spec op (U64.v p.upper_witness) (U64.v p.upper_threshold)))
  = ()

// Theorem 4: Every threshold t in [undist_lo, undist_hi] agrees with k on every observed input x.
let undist_interval_sound (op: U32.t) (k lo_b hi_b: U64.t) (obs: obs_u64) (x: int) (t: int)
  : Lemma
      (requires
        U32.v op >= 1 /\ U32.v op <= 4 /\
        obs_wf obs (U64.v k) (U64.v lo_b) (U64.v hi_b) /\
        obs_consistent obs (U64.v k) x /\
        (let p = synthesize_bounded_u64 op k lo_b hi_b obs in
         U64.v p.undist_lo <= t /\ t <= U64.v p.undist_hi))
      (ensures
        eval_cmp_spec op x (U64.v k) == eval_cmp_spec op x t)
  = ()

// 4-bit order-class mask evaluation:
// Returns true iff orig_op and mut_op agree on every observed order class AND no NaN (unordered) was observed.
let op_on_below (op: U32.t) : bool = (op = T.op_lt || op = T.op_le || op = T.op_ne)
let op_on_eq    (op: U32.t) : bool = (op = T.op_le || op = T.op_ge || op = T.op_eq)
let op_on_above (op: U32.t) : bool = (op = T.op_gt || op = T.op_ge || op = T.op_ne)

let eval_order_mask_agrees (orig_op: U32.t) (mut_op: U32.t) (mask: U32.t) : bool =
  if U32.logand mask mask_unordered <> 0ul then false
  else
    let ok_below = if U32.logand mask mask_below <> 0ul then op_on_below orig_op = op_on_below mut_op else true in
    let ok_eq    = if U32.logand mask mask_eq    <> 0ul then op_on_eq    orig_op = op_on_eq    mut_op else true in
    let ok_above = if U32.logand mask mask_above <> 0ul then op_on_above orig_op = op_on_above mut_op else true in
    ok_below && ok_eq && ok_above

let unordered_never_prunes (orig_op mut_op mask: U32.t)
  : Lemma (requires U32.logand mask mask_unordered <> 0ul)
          (ensures eval_order_mask_agrees orig_op mut_op mask == false)
  = ()

// Theorem 5 (Soundness of order-mask pruning):
// If mask contains no unordered bit, includes the order class of (x, k),
// and eval_order_mask_agrees returns true, then orig_op and mut_op agree on (x, k).
let order_class_of (x k: int) : U32.t =
  if x < k then mask_below
  else if x = k then mask_eq
  else mask_above

let eval_order_mask_agrees_sound (orig_op mut_op mask: U32.t) (x k: int)
  : Lemma
      (requires
        U32.v orig_op >= 1 /\ U32.v orig_op <= 6 /\
        U32.v mut_op >= 1 /\ U32.v mut_op <= 6 /\
        U32.logand mask (order_class_of x k) <> 0ul /\
        eval_order_mask_agrees orig_op mut_op mask == true)
      (ensures eval_cmp_spec orig_op x k == eval_cmp_spec mut_op x k)
  = ()

// Theorem 6 (Exact equivalence between boundary flip and adjacent integer threshold):
// Over integer domains [lo_b, hi_b], flipping a relational boundary is mathematically
// identical on EVERY input x to shifting the constant threshold k by +/-1 in one direction:
//   x <= k  <==>  x < k + 1   (when k < hi_b)
//   x <  k  <==>  x <= k - 1  (when k > lo_b)
//   x >= k  <==>  x > k - 1   (when k > lo_b)
//   x >  k  <==>  x >= k + 1  (when k < hi_b)
let is_equiv_threshold_to_boundary_u64
  (orig_op: U32.t) (k_rank param_rank lo_b hi_b: U64.t) : bool =
  if U64.lt k_rank lo_b || U64.gt k_rank hi_b then false
  else if orig_op = T.op_lt || orig_op = T.op_ge then
    U64.lt k_rank hi_b && param_rank = U64.add k_rank 1UL
  else if orig_op = T.op_le || orig_op = T.op_gt then
    U64.gt k_rank lo_b && param_rank = U64.sub k_rank 1UL
  else false

let equiv_boundary_threshold_sound
  (orig_op: U32.t) (k_rank param_rank lo_b hi_b: U64.t) (x: int)
  : Lemma
      (requires is_equiv_threshold_to_boundary_u64 orig_op k_rank param_rank lo_b hi_b == true)
      (ensures eval_cmp_spec (T.flip_cmp_op orig_op) x (U64.v k_rank) ==
               eval_cmp_spec orig_op x (U64.v param_rank))
  = ()

// Theorem 7 (Semilattice laws for observation merging — justifies lock-free subsumption skipping):
let obs_equiv (a b: obs_u64) : prop =
  a.has_below == b.has_below /\
  (a.has_below ==> a.max_below == b.max_below) /\
  a.has_eq == b.has_eq /\
  a.has_above == b.has_above /\
  (a.has_above ==> a.min_above == b.min_above)

let merge_obs_idempotent (a: obs_u64)
  : Lemma (ensures obs_equiv (merge_obs_u64 a a) a)
  = ()

let merge_obs_commutative (a b: obs_u64)
  : Lemma (ensures obs_equiv (merge_obs_u64 a b) (merge_obs_u64 b a))
  = ()

let merge_obs_associative (a b c: obs_u64)
  : Lemma (ensures obs_equiv (merge_obs_u64 (merge_obs_u64 a b) c) (merge_obs_u64 a (merge_obs_u64 b c)))
  = ()
