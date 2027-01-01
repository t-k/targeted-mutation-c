#!/bin/sh
# Checks every TLA+ model in verification/tla, and that the broken variants (*_bug*.cfg) violate the
# invariant they are meant to violate. TLA_JOBS sets the number of models checked at a time (default 4).
set -eu
cd "$(dirname "$0")/.."
tla=${TLA2TOOLS_EXE:-$(command -v tla2tools 2>/dev/null || echo "$HOME/.local/bin/tla2tools")}
if [ ! -x "$tla" ]; then
  echo "tla2tools not found at $tla" >&2
  exit 1
fi

# Internal: check one configuration (started by xargs below)
if [ "${1:-}" = "--check" ]; then
  scratch=$2 cfg=$3 mode=$4
  model=${cfg%%_bug*}
  out="$scratch/$cfg.log"
  deadlock="-deadlock"   # TLC's flag for NOT reporting deadlocks: these models end in a final state
  [ "$mode" != deadlock-checked ] || deadlock=""
  rc=0
  # TLC unpacks its standard modules (Naturals.tla, ...) under fixed names in the temporary directory
  # of the JVM, and names its default metadir after the second it started in: each run gets its own
  mkdir -p "$scratch/$cfg.tmp"
  JAVA_TOOL_OPTIONS="${JAVA_TOOL_OPTIONS:-} -Djava.io.tmpdir=$scratch/$cfg.tmp"
  export JAVA_TOOL_OPTIONS
  # shellcheck disable=SC2086
  "$tla" $deadlock -workers 2 -cleanup -metadir "$scratch/$cfg.states" \
    -config "verification/tla/$cfg.cfg" "verification/tla/$model.tla" >"$out" 2>&1 || rc=$?
  case $mode in
    final-state-ok|deadlock-checked)
      if [ "$rc" -ne 0 ] || ! grep -Fq "Model checking completed. No error has been found." "$out"; then
        echo "ERROR: TLA+ check $cfg failed (exit $rc)" >&2
        cat "$out" >&2
        exit 1
      fi
      echo "TLA+ $cfg verified: $(grep 'distinct states found' "$out" | tail -n 1)"
      ;;
    violates:*)
      expected_inv=${mode#violates:}
      if [ "$rc" -ne 12 ]; then
        echo "ERROR: negative TLA+ check $cfg expected exit 12 (invariant violation), got $rc" >&2
        cat "$out" >&2
        exit 1
      fi
      if ! grep -Fq "Invariant $expected_inv is violated." "$out"; then
        echo "ERROR: negative TLA+ check $cfg did not report violation of $expected_inv" >&2
        cat "$out" >&2
        exit 1
      fi
      echo "Negative TLA+ check $cfg detected violation of $expected_inv (exit 12) as expected."
      ;;
    *)
      echo "ERROR: unknown mode $mode for $cfg" >&2
      exit 1
      ;;
  esac
  exit 0
fi

mkdir -p build
scratch=$(mktemp -d build/tla.XXXXXX)   # relative: xargs splits the job lines at spaces
trap 'rm -rf "$scratch"' EXIT

cat > "$scratch/jobs" <<'EOF'
CampaignState final-state-ok
BaselineTrap final-state-ok
BaselineTrap_bug violates:TrapObserved
RuntimePublish final-state-ok
SlotReserve final-state-ok
SlotReserve_bug violates:WithinLimits
RunnerLifecycle final-state-ok
ForkTraceSoundness final-state-ok
RunOutcome final-state-ok
ProjectLock final-state-ok
HeaderBuildContext final-state-ok
SharedTmpdir final-state-ok
ReplayEta final-state-ok
CheckpointMode deadlock-checked
CheckpointMode_bug_metadata violates:Sound
CheckpointMode_bug_settings violates:Sound
ProbeProgress deadlock-checked
EmptyGate deadlock-checked
SanConfirm deadlock-checked
LinkWarning deadlock-checked
ReplayAccounting final-state-ok
StaleBuildRetry final-state-ok
SetupProgress deadlock-checked
SourceMargin final-state-ok
Proof final-state-ok
ContextReuse final-state-ok
OutputRestore final-state-ok
ProcessStop final-state-ok
TimeoutGroup final-state-ok
TimeoutGroup_bug violates:NoOrphan
TimeoutGroup_bug_reader violates:CanWrite
TimeoutGroup_bug_stdout violates:CanWrite
TimeoutGroup_bug_group violates:Grouped
CopyBaseline final-state-ok
ReplayEnv final-state-ok
CheckpointAudit final-state-ok
CheckpointAudit_bug violates:RetryDisagreement
CheckpointAudit_bug_append violates:RetryDisagreement
CheckpointAudit_bug_concurrent violates:RetryDisagreement
CheckpointKillTrust final-state-ok
SignalGate final-state-ok
BaselineLogPublish final-state-ok
BaselineLogPublish_bug violates:Safe
RuntimePublish_bug_drop_late violates:PostFlushDetected
RuntimePublish_bug_fork_keeps_state violates:ForkChildClean
EmptyGate_bug violates:Safe
ForkTraceSoundness_bug violates:NoShortcutWhenActiveOrAliveFork
ForkTraceSoundness_bug_kill_on_pass violates:NoFalseKilled
CheckpointKillTrust_bug violates:NoFalseKillSaved
CheckpointKillTrust_bug_oom violates:NoFalseKillSaved
CheckpointKillTrust_bug_resume violates:RetryTransient
CheckpointKillTrust_bug_trust_pool violates:NoFalseKillSaved
SignalGate_bug_no_recheck violates:NoSignalWithoutLeave
SignalGate_bug_no_compile_check violates:NoSignalWithoutLeave
SignalGate_bug_no_built_check violates:NoSignalWithoutLeave
SignalGate_bug_no_record violates:NoSignalWithoutLeave
SignalGate_bug_lost_record violates:NoSignalWithoutLeave
SignalGate_bug_fail_open violates:NoSignalWithoutLeave
EOF

# A configuration nobody runs proves nothing
for file in verification/tla/*.cfg; do
  cfg=$(basename "$file" .cfg)
  if ! grep -q "^$cfg " "$scratch/jobs"; then
    echo "ERROR: $file is not registered in scripts/verify-tla.sh" >&2
    exit 1
  fi
done

sed "s|^|$scratch |" "$scratch/jobs" | xargs -n 3 -P "${TLA_JOBS:-4}" sh scripts/verify-tla.sh --check
echo "All $(grep -c . "$scratch/jobs") TLA+ checks passed, $(grep -c ' violates:' "$scratch/jobs") of them on broken variants."
