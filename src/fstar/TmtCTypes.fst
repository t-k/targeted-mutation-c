module TmtCTypes

module U32 = FStar.UInt32

// Comparison operator codes (must match ABI v1 in tmt_c_rt.h)
let op_lt : U32.t = 1ul
let op_le : U32.t = 2ul
let op_gt : U32.t = 3ul
let op_ge : U32.t = 4ul
let op_eq : U32.t = 5ul
let op_ne : U32.t = 6ul

// Type domain codes
let dom_i32 : U32.t = 1ul
let dom_u32 : U32.t = 2ul
let dom_i64 : U32.t = 3ul
let dom_u64 : U32.t = 4ul
let dom_f64 : U32.t = 5ul
let dom_ptr : U32.t = 6ul

// Rule kind codes (ABI v1: 1..17)
let rule_cmp_boundary   : U32.t = 1ul
let rule_cmp_negation   : U32.t = 2ul
let rule_int_threshold  : U32.t = 3ul
let rule_cmp_margin     : U32.t = 4ul
let rule_logical_op     : U32.t = 5ul
let rule_logical_operand: U32.t = 6ul
let rule_cond_const     : U32.t = 7ul
let rule_cond_negate    : U32.t = 8ul
let rule_arith_op       : U32.t = 9ul
let rule_bitwise_op     : U32.t = 10ul
let rule_unary_op       : U32.t = 11ul
let rule_return_value   : U32.t = 12ul
let rule_loop_control   : U32.t = 13ul
let rule_stmt_remove    : U32.t = 14ul
let rule_compound_assign: U32.t = 15ul
let rule_inc_dec        : U32.t = 16ul
let rule_pr_revert      : U32.t = 17ul

// Verdict codes
let verdict_killed             : U32.t = 1ul
let verdict_input_gap          : U32.t = 2ul
let verdict_assertion_gap      : U32.t = 3ul
let verdict_source_survivor    : U32.t = 4ul
let verdict_untested_change    : U32.t = 5ul
let verdict_weakened_test      : U32.t = 6ul
let verdict_unreached          : U32.t = 7ul
let verdict_non_viable         : U32.t = 8ul
let verdict_timeout            : U32.t = 9ul
let verdict_unstable           : U32.t = 10ul
let verdict_build_error        : U32.t = 11ul
let verdict_error              : U32.t = 12ul
let verdict_audit_disagreement : U32.t = 13ul
let verdict_ignored            : U32.t = 14ul

// Boundary flip: < <-> <=, > <-> >=
let flip_cmp_op (op: U32.t) : U32.t =
  if op = op_lt then op_le
  else if op = op_le then op_lt
  else if op = op_gt then op_ge
  else if op = op_ge then op_gt
  else op

// Logical negation: < <-> >=, <= <-> >, == <-> !=
let negate_cmp_op (op: U32.t) : U32.t =
  if op = op_lt then op_ge
  else if op = op_ge then op_lt
  else if op = op_le then op_gt
  else if op = op_gt then op_le
  else if op = op_eq then op_ne
  else if op = op_ne then op_eq
  else op

let flip_cmp_op_involutive (op: U32.t)
  : Lemma (ensures flip_cmp_op (flip_cmp_op op) == op)
  = ()

let negate_cmp_op_involutive (op: U32.t)
  : Lemma (ensures negate_cmp_op (negate_cmp_op op) == op)
  = ()

// Exit code precedence:
// 130/143 (signal interrupt) > 1 (error/baseline/gate) > 3 (incomplete) > 2 (gaps/min_score) > 0 (clean)
let compute_exit_code
  (interrupted_code: U32.t)
  (has_error: bool)
  (incomplete_count: U32.t)
  (unsuppressed_gaps: U32.t)
  (below_min_score: bool)
  (empty_or_gate_fail: bool)
  : U32.t =
  if interrupted_code = 130ul || interrupted_code = 143ul then interrupted_code
  else if has_error || empty_or_gate_fail then 1ul
  else if U32.gt incomplete_count 0ul then 3ul
  else if U32.gt unsuppressed_gaps 0ul || below_min_score then 2ul
  else 0ul

let exit_code_precedence_interrupt (sig: U32.t) (err: bool) (inc: U32.t) (gaps: U32.t) (low: bool) (gate: bool)
  : Lemma (requires sig == 130ul \/ sig == 143ul)
          (ensures compute_exit_code sig err inc gaps low gate == sig)
  = ()

let exit_code_precedence_incomplete (inc: U32.t) (gaps: U32.t) (low: bool)
  : Lemma (requires U32.v inc > 0)
          (ensures compute_exit_code 0ul false inc gaps low false == 3ul)
  = ()

// The gaps that count toward the exit code: none with --no-fail-on-gaps
let gate_gaps (fail_on_gaps: bool) (unsuppressed_gaps: U32.t) : U32.t =
  if fail_on_gaps then unsuppressed_gaps else 0ul

// --fail-on-gaps (the default) changes nothing: a complete run with a gap exits 2
let gate_gaps_on (gaps: U32.t) (low: bool)
  : Lemma (requires U32.v gaps > 0)
          (ensures compute_exit_code 0ul false 0ul (gate_gaps true gaps) low false == 2ul)
  = ()

// --no-fail-on-gaps: whatever the gaps, the run exits as one without any
let gate_gaps_off (sig: U32.t) (err: bool) (inc: U32.t) (gaps: U32.t) (low: bool) (gate: bool)
  : Lemma (ensures compute_exit_code sig err inc (gate_gaps false gaps) low gate ==
                   compute_exit_code sig err inc 0ul low gate)
  = ()

// ... which is 0 when nothing else is wrong, and still 1, 3 or 2 (--min-score) when something is
let gate_gaps_off_clean (gaps: U32.t)
  : Lemma (ensures compute_exit_code 0ul false 0ul (gate_gaps false gaps) false false == 0ul)
  = ()

let gate_gaps_keeps_error (on: bool) (inc: U32.t) (gaps: U32.t) (low: bool) (gate: bool)
  : Lemma (ensures compute_exit_code 0ul true inc (gate_gaps on gaps) low gate == 1ul)
  = ()

let gate_gaps_keeps_incomplete (on: bool) (inc: U32.t) (gaps: U32.t) (low: bool)
  : Lemma (requires U32.v inc > 0)
          (ensures compute_exit_code 0ul false inc (gate_gaps on gaps) low false == 3ul)
  = ()

let gate_gaps_keeps_min_score (on: bool) (gaps: U32.t)
  : Lemma (ensures compute_exit_code 0ul false 0ul (gate_gaps on gaps) true false == 2ul)
  = ()
