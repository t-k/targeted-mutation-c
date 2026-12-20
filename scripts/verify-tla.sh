#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tla=${TLA2TOOLS_EXE:-$(command -v tla2tools 2>/dev/null || echo "$HOME/.local/bin/tla2tools")}
if [ ! -x "$tla" ]; then
  echo "tla2tools not found at $tla" >&2
  exit 1
fi
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/CampaignState.cfg \
  verification/tla/CampaignState.tla
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/RuntimePublish.cfg \
  verification/tla/RuntimePublish.tla
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/RunnerLifecycle.cfg \
  verification/tla/RunnerLifecycle.tla
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/ForkTraceSoundness.cfg \
  verification/tla/ForkTraceSoundness.tla
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/RunOutcome.cfg \
  verification/tla/RunOutcome.tla
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/ProjectLock.cfg \
  verification/tla/ProjectLock.tla
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/HeaderBuildContext.cfg \
  verification/tla/HeaderBuildContext.tla
"$tla" -deadlock -workers auto -cleanup -config verification/tla/SharedTmpdir.cfg verification/tla/SharedTmpdir.tla
"$tla" -deadlock -workers auto -cleanup -config verification/tla/ReplayEta.cfg verification/tla/ReplayEta.tla
"$tla" -workers auto -cleanup -config verification/tla/CheckpointMode.cfg verification/tla/CheckpointMode.tla
for model in ProbeProgress EmptyGate SanConfirm LinkWarning; do
  "$tla" -workers auto -cleanup -config "verification/tla/$model.cfg" "verification/tla/$model.tla"
done
echo "TLA+ EmptyGate, SanConfirm, LinkWarning, CampaignState, RuntimePublish, RunnerLifecycle, ForkTraceSoundness, RunOutcome, ProjectLock, HeaderBuildContext, SharedTmpdir, ReplayEta, and CheckpointMode verified successfully."
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/ReplayAccounting.cfg \
  verification/tla/ReplayAccounting.tla
"$tla" -deadlock -workers auto -cleanup \
  -config verification/tla/StaleBuildRetry.cfg verification/tla/StaleBuildRetry.tla
"$tla" -workers auto -cleanup -config verification/tla/SetupProgress.cfg verification/tla/SetupProgress.tla
"$tla" -deadlock -workers auto -cleanup -config verification/tla/SourceMargin.cfg verification/tla/SourceMargin.tla
"$tla" -deadlock -workers auto -cleanup -config verification/tla/Proof.cfg verification/tla/Proof.tla
for model in ContextReuse OutputRestore ProcessStop CopyBaseline ReplayEnv; do
  "$tla" -deadlock -workers auto -cleanup -config "verification/tla/$model.cfg" "verification/tla/$model.tla"
done
