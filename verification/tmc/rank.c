#include "../../src/runtime/tmt_c_rt_core.c"

void check_rank(int64_t x, int64_t y)
{
  uint64_t rx = tmt_rt_rank_i64(x);
  uint64_t ry = tmt_rt_rank_i64(y);
  __CPROVER_assert(tmt_rt_unrank_i64(rx) == x, "rank round trip");
  __CPROVER_assert((x < y) == (rx < ry), "signed order preserved");
}
