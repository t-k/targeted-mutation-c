module TmtCPatch
#lang-pulse

open Pulse.Lib.Pervasives
open Pulse.Lib.Array
module U8 = FStar.UInt8
module U32 = FStar.UInt32
module Size = FStar.SizeT
module Seq = FStar.Seq

let patch_invalid : U32.t = 4294967295ul // 0xFFFFFFFF

fn copy_slice
  (src: array U8.t) (#sbytes: FStar.Ghost.erased (Seq.seq U8.t)) (#ps: perm)
  (src_off: U32.t) (len: U32.t)
  (dst: array U8.t) (#dbytes: FStar.Ghost.erased (Seq.seq U8.t))
  (dst_off: U32.t)
  requires
    pts_to src #ps sbytes **
    pts_to dst dbytes **
    pure (
      U32.v src_off + U32.v len <= Seq.length sbytes /\
      U32.v dst_off + U32.v len <= Seq.length dbytes /\
      U32.v src_off + U32.v len < 4294967295 /\
      U32.v dst_off + U32.v len < 4294967295
    )
  returns _: unit
  ensures
    exists* dbytes'.
      pts_to src #ps sbytes **
      pts_to dst dbytes' **
      pure (Seq.length dbytes' == Seq.length dbytes)
{
  pts_to_len src #ps #sbytes;
  pts_to_len dst #1.0R #dbytes;
  let mut i : U32.t = 0ul;
  while (let vi = !i; U32.lt vi len)
  invariant exists* vi db.
    pts_to i vi **
    pts_to src #ps sbytes **
    pts_to dst db **
    pure (U32.v vi <= U32.v len /\ Seq.length db == Seq.length dbytes)
  decreases (U32.v len - U32.v !i)
  {
    let vi = !i;
    let si = U32.add src_off vi;
    let di = U32.add dst_off vi;
    let b = src.(Size.uint32_to_sizet si);
    dst.(Size.uint32_to_sizet di) <- b;
    i := U32.add vi 1ul;
  };
  ()
}

// Validate sorted, non-overlapping spans and compute exact patched output length.
// Returns patch_invalid (0xFFFFFFFF) if spans are invalid or output exceeds out_cap.
fn validate_and_measure_spans
  (src_len: U32.t)
  (repl_buf_len: U32.t)
  (n_spans: U32.t)
  (starts: array U32.t) (#s_starts: FStar.Ghost.erased (Seq.seq U32.t)) (#p1: perm)
  (ends: array U32.t) (#s_ends: FStar.Ghost.erased (Seq.seq U32.t)) (#p2: perm)
  (repl_offs: array U32.t) (#s_roffs: FStar.Ghost.erased (Seq.seq U32.t)) (#p3: perm)
  (repl_lens: array U32.t) (#s_rlens: FStar.Ghost.erased (Seq.seq U32.t)) (#p4: perm)
  (out_cap: U32.t)
  requires
    pts_to starts #p1 s_starts **
    pts_to ends #p2 s_ends **
    pts_to repl_offs #p3 s_roffs **
    pts_to repl_lens #p4 s_rlens **
    pure (
      U32.v n_spans <= Seq.length s_starts /\
      U32.v n_spans <= Seq.length s_ends /\
      U32.v n_spans <= Seq.length s_roffs /\
      U32.v n_spans <= Seq.length s_rlens /\
      U32.v out_cap < 4294967295
    )
  returns total_len: U32.t
  ensures
    pts_to starts #p1 s_starts **
    pts_to ends #p2 s_ends **
    pts_to repl_offs #p3 s_roffs **
    pts_to repl_lens #p4 s_rlens **
    pure (total_len == patch_invalid \/ U32.v total_len <= U32.v out_cap)
{
  pts_to_len starts #p1 #s_starts;
  pts_to_len ends #p2 #s_ends;
  pts_to_len repl_offs #p3 #s_roffs;
  pts_to_len repl_lens #p4 #s_rlens;
  let mut idx : U32.t = 0ul;
  let mut cursor : U32.t = 0ul;
  let mut acc : U32.t = 0ul;
  let mut ok : bool = true;

  while (let v_ok = !ok; let v_idx = !idx; v_ok && U32.lt v_idx n_spans)
  invariant exists* v_idx v_cur v_acc v_ok.
    pts_to idx v_idx **
    pts_to cursor v_cur **
    pts_to acc v_acc **
    pts_to ok v_ok **
    pts_to starts #p1 s_starts **
    pts_to ends #p2 s_ends **
    pts_to repl_offs #p3 s_roffs **
    pts_to repl_lens #p4 s_rlens **
    pure (
      U32.v v_idx <= U32.v n_spans /\
      U32.v v_cur <= U32.v src_len /\
      U32.v v_acc <= U32.v out_cap
    )
  decreases (if !ok then U32.v n_spans - U32.v !idx + 1 else 0)
  {
    let v_idx = !idx;
    let v_cur = !cursor;
    let v_acc = !acc;
    let st = starts.(Size.uint32_to_sizet v_idx);
    let en = ends.(Size.uint32_to_sizet v_idx);
    let ro = repl_offs.(Size.uint32_to_sizet v_idx);
    let rl = repl_lens.(Size.uint32_to_sizet v_idx);

    if (U32.lt st v_cur || U32.lt en st || U32.gt en src_len || U32.gt ro repl_buf_len || U32.gt rl (U32.sub repl_buf_len ro)) {
      ok := false;
    } else {
      let gap = U32.sub st v_cur;
      if (U32.gt gap (U32.sub out_cap v_acc)) {
        ok := false;
      } else {
        let acc1 = U32.add v_acc gap;
        if (U32.gt rl (U32.sub out_cap acc1)) {
          ok := false;
        } else {
          acc := U32.add acc1 rl;
          cursor := en;
          idx := U32.add v_idx 1ul;
        }
      }
    }
  };

  let v_ok = !ok;
  let v_cur = !cursor;
  let v_acc = !acc;
  if (not v_ok) {
    patch_invalid
  } else {
    let tail = U32.sub src_len v_cur;
    if (U32.gt tail (U32.sub out_cap v_acc)) {
      patch_invalid
    } else {
      U32.add v_acc tail
    }
  }
}

// Apply sorted, non-overlapping spans into dst. Re-checks bounds inline for full memory safety.
// Returns written byte count, or patch_invalid (0xFFFFFFFF) on error.
fn apply_spans
  (src: array U8.t) (#s_src: FStar.Ghost.erased (Seq.seq U8.t)) (#ps: perm)
  (src_len: U32.t)
  (repl_buf: array U8.t) (#s_repl: FStar.Ghost.erased (Seq.seq U8.t)) (#pr: perm)
  (repl_buf_len: U32.t)
  (n_spans: U32.t)
  (starts: array U32.t) (#s_starts: FStar.Ghost.erased (Seq.seq U32.t)) (#p1: perm)
  (ends: array U32.t) (#s_ends: FStar.Ghost.erased (Seq.seq U32.t)) (#p2: perm)
  (repl_offs: array U32.t) (#s_roffs: FStar.Ghost.erased (Seq.seq U32.t)) (#p3: perm)
  (repl_lens: array U32.t) (#s_rlens: FStar.Ghost.erased (Seq.seq U32.t)) (#p4: perm)
  (dst: array U8.t) (#s_dst: FStar.Ghost.erased (Seq.seq U8.t))
  (out_cap: U32.t)
  requires
    pts_to src #ps s_src **
    pts_to repl_buf #pr s_repl **
    pts_to starts #p1 s_starts **
    pts_to ends #p2 s_ends **
    pts_to repl_offs #p3 s_roffs **
    pts_to repl_lens #p4 s_rlens **
    pts_to dst s_dst **
    pure (
      U32.v src_len <= Seq.length s_src /\
      U32.v src_len < 4294967295 /\
      U32.v repl_buf_len <= Seq.length s_repl /\
      U32.v repl_buf_len < 4294967295 /\
      U32.v n_spans <= Seq.length s_starts /\
      U32.v n_spans <= Seq.length s_ends /\
      U32.v n_spans <= Seq.length s_roffs /\
      U32.v n_spans <= Seq.length s_rlens /\
      U32.v out_cap <= Seq.length s_dst /\
      U32.v out_cap < 4294967295
    )
  returns written: U32.t
  ensures
    exists* s_dst'.
      pts_to src #ps s_src **
      pts_to repl_buf #pr s_repl **
      pts_to starts #p1 s_starts **
      pts_to ends #p2 s_ends **
      pts_to repl_offs #p3 s_roffs **
      pts_to repl_lens #p4 s_rlens **
      pts_to dst s_dst' **
      pure (
        Seq.length s_dst' == Seq.length s_dst /\
        (written == patch_invalid \/ U32.v written <= U32.v out_cap)
      )
{
  pts_to_len src #ps #s_src;
  pts_to_len repl_buf #pr #s_repl;
  pts_to_len starts #p1 #s_starts;
  pts_to_len ends #p2 #s_ends;
  pts_to_len repl_offs #p3 #s_roffs;
  pts_to_len repl_lens #p4 #s_rlens;
  pts_to_len dst #1.0R #s_dst;
  let mut idx : U32.t = 0ul;
  let mut cursor : U32.t = 0ul;
  let mut out_pos : U32.t = 0ul;
  let mut ok : bool = true;

  while (let v_ok = !ok; let v_idx = !idx; v_ok && U32.lt v_idx n_spans)
  invariant exists* v_idx v_cur v_out v_ok db.
    pts_to idx v_idx **
    pts_to cursor v_cur **
    pts_to out_pos v_out **
    pts_to ok v_ok **
    pts_to src #ps s_src **
    pts_to repl_buf #pr s_repl **
    pts_to starts #p1 s_starts **
    pts_to ends #p2 s_ends **
    pts_to repl_offs #p3 s_roffs **
    pts_to repl_lens #p4 s_rlens **
    pts_to dst db **
    pure (
      U32.v v_idx <= U32.v n_spans /\
      U32.v v_cur <= U32.v src_len /\
      U32.v v_out <= U32.v out_cap /\
      Seq.length db == Seq.length s_dst
    )
  decreases (if !ok then U32.v n_spans - U32.v !idx + 1 else 0)
  {
    let v_idx = !idx;
    let v_cur = !cursor;
    let v_out = !out_pos;
    let st = starts.(Size.uint32_to_sizet v_idx);
    let en = ends.(Size.uint32_to_sizet v_idx);
    let ro = repl_offs.(Size.uint32_to_sizet v_idx);
    let rl = repl_lens.(Size.uint32_to_sizet v_idx);

    if (U32.lt st v_cur || U32.lt en st || U32.gt en src_len || U32.gt ro repl_buf_len || U32.gt rl (U32.sub repl_buf_len ro)) {
      ok := false;
    } else {
      let gap = U32.sub st v_cur;
      if (U32.gt gap (U32.sub out_cap v_out)) {
        ok := false;
      } else {
        copy_slice src v_cur gap dst v_out;
        let out1 = U32.add v_out gap;
        if (U32.gt rl (U32.sub out_cap out1)) {
          ok := false;
        } else {
          copy_slice repl_buf ro rl dst out1;
          out_pos := U32.add out1 rl;
          cursor := en;
          idx := U32.add v_idx 1ul;
        }
      }
    }
  };

  let v_ok = !ok;
  let v_cur = !cursor;
  let v_out = !out_pos;
  if (not v_ok) {
    patch_invalid
  } else {
    let tail = U32.sub src_len v_cur;
    if (U32.gt tail (U32.sub out_cap v_out)) {
      patch_invalid
    } else {
      copy_slice src v_cur tail dst v_out;
      U32.add v_out tail
    }
  }
}
