/* Concurrency stress for the probe runtime (run under ThreadSanitizer by `make tsan`).
 *
 * Many threads hit the same instrumented sites at once, as a multi-threaded test suite
 * would. Baseline mode exercises the low-lock record/publish path; replay mode exercises
 * the inline fast gate next to one selected (mutated) site.
 *
 * Usage: TMT_C_TRACE_DIR=<dir> test_rt_threads baseline
 *        TMT_C_TRACE_DIR=<dir> TMT_C_MUTANT=$(test_rt_threads spec) test_rt_threads replay
 *        the same with spec-guard and replay-guard, for a guard that is switched
 */
#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <dirent.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tmt_c_rt.h"

#define THREADS 8
#define ITERATIONS 20000
#define SITES 8u
#define MUTATED_SITE 3u
#define GUARD_SITE 7u
#define BUILD_ID 0x00c0ffee12345678ULL

static int g_replay, g_replay_guard;
/* Times the mutated site returned the mutant's answer where it differs from the original */
static _Atomic unsigned g_flipped;

static void *hammer(void *arg) {
  uint32_t seed = (uint32_t)(uintptr_t)arg;
  for (int i = 0; i < ITERATIONS; i++) {
    int32_t v = (int32_t)((seed * 31u + (uint32_t)i) % 41u) - 20;
    uint32_t site = (uint32_t)i % SITES;
    int got;
    int want;
    switch (site) {
      case 0: got = tmt_rt_gate_i32(site, v, 0, TMT_OP_LT); want = v < 0; break;
      case 1: got = tmt_rt_gate_u32(site, (uint32_t)(v + 20), 20u, TMT_OP_GE); want = (uint32_t)(v + 20) >= 20u; break;
      case 2: got = tmt_rt_gate_i64(site, (int64_t)v, 5, TMT_OP_LE); want = v <= 5; break;
      case 3: got = tmt_rt_gate_i32(site, v, 3, TMT_OP_GT); want = v > 3; break;
      case 4: got = tmt_rt_gate_u64(site, (uint64_t)(v + 20), 7u, TMT_OP_EQ); want = (uint64_t)(v + 20) == 7u; break;
      /* sites that only record that they were reached */
      case 5: got = (int)tmt_rt_gate_logic_mode(site); want = 0; break;
      case GUARD_SITE: got = tmt_rt_gate_truth(site, v > 0); want = v > 0; break;
      default: got = tmt_rt_gate_f64(site, (double)v, 0.5, TMT_OP_NE); want = (double)v != 0.5; break;
    }
    if (g_replay && site == MUTATED_SITE) {
      /* The selected site computes the mutant (`>` replaced by `>=`) on every call */
      assert(got == (v >= 3));
      if (v == 3) atomic_fetch_add(&g_flipped, 1u);
    } else if (g_replay_guard && site == GUARD_SITE) {
      /* The guard never leaves */
      assert(got == 0);
      if (v > 0) atomic_fetch_add(&g_flipped, 1u);
    } else {
      /* Every other site, and every site in baseline mode, computes the original comparison */
      assert(got == want);
    }
  }
  return NULL;
}

static int count_suffix(const char *dir, const char *suffix) {
  DIR *d = opendir(dir);
  assert(d != NULL);
  int n = 0;
  size_t sl = strlen(suffix);
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    size_t nl = strlen(de->d_name);
    if (nl > sl && strcmp(de->d_name + nl - sl, suffix) == 0) n++;
  }
  closedir(d);
  return n;
}

int main(int argc, char **argv) {
  assert(argc == 2);
  if (strcmp(argv[1], "spec") == 0) {
    /* abi : build : site : rule(comparison-boundary) : op : signed : param */
    printf("%u:%016" PRIx64 ":%u:1:%u:1:0000000000000000\n",
           TMT_RT_ABI_VERSION, (uint64_t)BUILD_ID, MUTATED_SITE, TMT_OP_GE);
    return 0;
  }
  if (strcmp(argv[1], "spec-guard") == 0) {
    printf("%u:%016" PRIx64 ":%u:%u:%u:0:0000000000000000\n",
           TMT_RT_ABI_VERSION, (uint64_t)BUILD_ID, GUARD_SITE, TMT_RULE_GUARD_OUTCOME, TMT_TRUTH_SKIP);
    return 0;
  }
  /* The runtime reads its environment in a constructor, so the caller must have set it */
  const char *trace_dir = getenv("TMT_C_TRACE_DIR");
  assert(trace_dir && trace_dir[0]);
  g_replay = (strcmp(argv[1], "replay") == 0);
  g_replay_guard = (strcmp(argv[1], "replay-guard") == 0);
  assert((g_replay || g_replay_guard) == (getenv("TMT_C_MUTANT") != NULL));

  pthread_t threads[THREADS];
  /* Registration races with the first probes, as it does when constructors and threads start together */
  for (int t = 0; t < THREADS; t++) {
    assert(pthread_create(&threads[t], NULL, hammer, (void *)(uintptr_t)(t + 1)) == 0);
    if (t == 0) tmt_rt_register_build(BUILD_ID, SITES);
  }
  for (int t = 0; t < THREADS; t++) assert(pthread_join(threads[t], NULL) == 0);

  /* Replay must have hit the boundary input, baseline must never deviate */
  assert((atomic_load(&g_flipped) > 0) == (g_replay || g_replay_guard));
  assert(count_suffix(trace_dir, ".start") == 1);
  assert(count_suffix(trace_dir, ".fail") == 0);
  printf("test_rt_threads (%s): %d threads x %d probes verified.\n", argv[1], THREADS, ITERATIONS);
  return 0;
}
