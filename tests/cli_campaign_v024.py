"""v0.24 regressions of the compiler wrapper, the replays in build copies and the campaign.

Usage: cli_campaign_v024.py <tmtc> [case...]. Every case is a small project of its own; they run side by side.
"""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import traceback

TMTC = str(Path(sys.argv[1]).resolve())
MAC = sys.platform == "darwin"
REAL_CC = os.environ.get("TMT_REAL_CC") or ("/usr/bin/clang" if MAC else "cc")
ENV = {k: v for k, v in os.environ.items() if k not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL")}
SMALL = "int small(int a);\nint small(int a) { return a < 3; }\n"
NOTE = "int note(int a);\nint note(int a) { return a > 5; }\n"
TEST = "int small(int a);\nint main(void) { return small(2) == 1 && small(3) == 0 && small(1) == 1 ? 0 : 1; }\n"
BUILD = "$CC a.c t.c -o t"
PICT = Path(__file__).resolve().parents[1] / "verification/pict"
CASES = []


def case(fn):
    CASES.append(fn)
    return fn


class Project:
    def __init__(self, root, **files):
        self.root = Path(root).resolve() / "p"
        self.root.mkdir(parents=True)
        self.put(**files)

    def put(self, **files):
        for name, text in files.items():
            self.write(name.replace("__", "/").replace("_c", ".c").replace("_h", ".h"), text)

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def analyze(self, *options, build=BUILD, test="./t", target="a.c", env=None, stop_when=None):
        """stop_when: send SIGINT to the run as soon as this returns true"""
        args = [TMTC, "analyze", "--no-config", "--dir", str(self.root), "--format", "json", "--build-cmd", build,
                "--test-cmd", test, *options, *([target] if target else [])]
        p = subprocess.Popen(args, cwd=self.root, env=dict(ENV, **(env or {})), stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True)
        try:
            while stop_when and p.poll() is None:
                if stop_when():
                    p.send_signal(signal.SIGINT)
                    break
                time.sleep(.01)
            out, err = p.communicate(timeout=300)
        finally:
            if p.poll() is None:
                p.kill()
                p.communicate()
        return Run(p.returncode, json.loads(out) if out.strip() else {"summary": {}, "findings": []}, err)


class Run:
    def __init__(self, rc, report, err):
        self.rc, self.report, self.err = rc, report, err
        self.findings = report.get("findings", [])

    def n(self, *names):
        return tuple(self.report["summary"].get(name) for name in names)

    def verdicts(self):
        return {f["id"]: f["verdict"] for f in self.findings}

    def count(self, verdict):
        return sum(f["verdict"] == verdict for f in self.findings)

    def killed(self):
        return {f["id"] for f in self.findings if f["verdict"] == "killed"}

    def __str__(self):
        shown = [(f["file"], f["line"], f["replacement"], f["verdict"], f.get("detail")) for f in self.findings]
        return f"rc={self.rc} {self.report.get('error')} {self.report['summary']}\n{shown}\n{self.err[-2500:]}"

    def expect(self, rc, **counts):
        assert self.rc == rc, f"want rc={rc}: {self}"
        for name, want in counts.items():
            assert self.report["summary"].get(name) == want, f"want {name}={want}: {self}"
        return self


# ---- M1, S3: what the instrumented build leaves in the project ----
MAKE = """O ?= build
all: $(O)/t
$(O)/%.o: src/%.c
\t@mkdir -p $(O)
\t$(CC) -MMD -MP -Isrc -c $< -o $@
$(O)/t: $(O)/a.o $(O)/b.o $(O)/t.o
\t$(CC) $^ -o $@
-include $(O)/a.d $(O)/b.d $(O)/t.d
"""


def make_project(root, makefile=MAKE):
    p = Project(root)
    p.write("src/h.h", "static inline int small(int a) { return a < 3; }\n")
    p.write("src/a.c", '#include "h.h"\nint fa(int a);\nint fa(int a) { return small(a); }\n')
    p.write("src/b.c", "int fb(int a);\nint fb(int a) { return a > 5; }\n")
    p.write("src/t.c", "int fa(int a); int fb(int a);\nint main(void) { return fa(2) == 1 && fa(3) == 0 && fa(1) == 1 && "
                       "fb(5) == 0 && fb(6) == 1 && fb(4) == 0 ? 0 : 1; }\n")
    p.write("Makefile", makefile)
    return p


@case
def m1_header_mutants_of_an_incremental_build(root):
    p = make_project(root)
    run = p.analyze("--include", "src/b.c", build="make -s", test="build/t", target="src/h.h")
    run.expect(0, non_viable=0, incomplete=0, survived=0)
    assert {f["file"] for f in run.findings} == {"src/h.h", "src/b.c"}, run


@case
def m1_audit_agrees_with_the_probes(root):
    p = Project(root, a_c=SMALL, b_c=NOTE, t_c="int small(int a); int note(int a);\nint main(void) { return small(2) == 1 && "
                "small(3) == 0 && small(1) == 1 && note(5) == 0 && note(6) == 1 && note(4) == 0 ? 0 : 1; }\n")
    p.write("Makefile", "t: a.o b.o t.c\n\t$(CC) t.c a.o b.o -o t\na.o: a.c\n\t$(CC) -c a.c -o a.o\nb.o: b.c\n\t$(CC) -c b.c -o b.o\n")
    p.analyze("--audit", "8", "--include", "b.c", build="make -s").expect(0, non_viable=0, incomplete=0, survived=0)


# ---- M2: outputs outside the copy ----
@case
def m2_absolute_output_in_the_project(root):
    p = make_project(root)
    build = f"make -s O={p.root}/build"
    subprocess.run(["make", "-s", f"CC={REAL_CC}", f"O={p.root}/build"], cwd=p.root, env=ENV, check=True)
    before = (p.root / "build/t").read_bytes()
    run = p.analyze("--source-only", build=build, test="build/t", target="src/h.h").expect(3, killed=0, survived=0, non_viable=0)
    assert "outside its copy" in run.err, run
    assert (p.root / "build/t").read_bytes() == before, "the user's program was replaced"


@case
def m2_absolute_output_outside_the_project(root):
    p = make_project(root)
    out = Path(root).resolve() / "out"
    for options in ((), ("--source-only",)):
        out.mkdir()
        run = p.analyze(*options, build=f"make -s O={out}", test=f"{out}/t", target="src/h.h")
        run.expect(3, killed=0, survived=0, non_viable=0)
        assert "outside its copy" in run.err, run
        assert subprocess.run([str(out / "t")]).returncode == 0, "a mutated program was left"
        shutil.rmtree(out)


@case
def m2_absolute_output_in_a_project_below_the_shared_tmpdir(root):
    p = make_project(root)
    subprocess.run(["make", "-s", f"CC={REAL_CC}", f"O={p.root}/build"], cwd=p.root, env=ENV, check=True)
    before = {f.name: (f.read_bytes(), f.stat().st_mtime_ns) for f in (p.root / "build").iterdir()}
    for tmpdir in (p.root.parent, p.root):
        run = p.analyze("--source-only", "--shared-tmpdir", build=f"make -s O={p.root}/build", test="build/t",
                        target="src/h.h", env={"TMPDIR": str(tmpdir)}).expect(3, killed=0, survived=0, non_viable=0)
        assert "outside its copy" in run.err, run
        after = {f.name: (f.read_bytes(), f.stat().st_mtime_ns) for f in (p.root / "build").iterdir()}
        assert after == before, f"written before it was refused: {[n for n in after if after[n] != before.get(n)]}"
    # TMPDIR itself still takes outputs, beside the project and in it
    q = Project(p.root.parent / "q", a_c=SMALL, t_c=TEST)
    (q.root / "tmp").mkdir()
    for tmpdir in (q.root.parent, q.root / "tmp"):
        q.analyze("--source-only", "--shared-tmpdir", env={"TMPDIR": str(tmpdir)},
                  build='$CC -c a.c -o "$TMPDIR/a.o" && $CC t.c "$TMPDIR/a.o" -o t').expect(0, incomplete=0)


@case
def m2_output_beside_the_project_is_each_copys_own(root):
    p = Project(root, a_c=SMALL + NOTE, t_c=TEST)  # note is never called: its mutants survive
    build = "mkdir -p ../out && $CC -c a.c -o ../out/a.o && $CC t.c ../out/a.o -o ../out/t"
    run = p.analyze("--source-only", build=build, test="../out/t").expect(2, non_viable=0, incomplete=0)
    assert all((f["verdict"] == "killed") == (f["fn"] == "small") for f in run.findings), run
    # without the mkdir, the directory the project has is made beside the copy too
    run = p.analyze("--source-only", build=build.split("&& ", 1)[1], test="../out/t").expect(2, non_viable=0, incomplete=0)


@case
def m2_archiver_that_writes_to_the_project(root):
    p = Project(root, a_c=SMALL, t_c=TEST, h_h="#define LIMIT(a) ((a) < 9)\n")
    p.write("h.h", "static inline int cap(int a) { return a < 9; }\n")
    p.write("a.c", '#include "h.h"\n' + SMALL + "int c(int a);\nint c(int a) { return cap(a); }\n")
    build = f"$CC -c a.c -o a.o && ar rcs {p.root}/liba.a a.o && $CC t.c {p.root}/liba.a -o t"
    run = p.analyze("--include", "a.c", build=build, target="h.h").expect(3)
    assert "writes to the project itself" in run.err and "liba.a" in run.err, run


# ---- M4: a copy that does not behave as the project ----
@case
def m4_file_beside_the_project(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    (p.root.parent / "shared").write_text("x")
    run = p.analyze("--source-only", test="test -f ../shared && ./t").expect(3, killed=0, survived=0)
    assert "in the build copy (the tests failed)" in run.err, run
    # probes need no copy
    p.analyze(test="test -f ../shared && ./t").expect(0, incomplete=0)


@case
def m4_probes_are_judged_all_the_same(root):
    p = Project(root, a_c='#include "h.h"\n' + SMALL + "int c(int a);\nint c(int a) { return cap(a); }\n", t_c=TEST,
                h_h="static inline int cap(int a) { return a < 9; }\n")
    (p.root.parent / "shared").write_text("x")
    run = p.analyze("--include", "a.c", test="test -f ../shared && ./t", target="h.h").expect(3)
    verdicts = {(f["file"], f["verdict"]) for f in run.findings}
    assert verdicts == {("a.c", "killed"), ("h.h", "error")}, run


@case
def m4_cmake_build_directory_is_named(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    p.write("out/CMakeCache.txt", f"CMAKE_HOME_DIRECTORY:INTERNAL={p.root}\n")
    p.write("out/Makefile", f"t: {p.root}/a.c {p.root}/t.c\n\t$(CC) {p.root}/a.c {p.root}/t.c -o t\n")
    run = p.analyze("--source-only", build="make -s -C out", test="out/t").expect(3, killed=0, survived=0)
    assert "--clone-exclude out" in run.err, run
    run = p.analyze("--source-only", build="make -s -C out", test="case $PWD in */iso-*) false;; esac")
    assert run.rc == 3 and "--clone-exclude out" in run.err, run


@case
def m4_original_source_read_without_the_wrapper(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    build = f"{REAL_CC} {p.root}/a.c t.c -o t"
    run = p.analyze("--source-only", build=build).expect(3, killed=0, survived=0)
    assert "names the project by its full path" in run.err, run


@case
def m4_absolute_include_directory(root):
    p = Project(root, a_c='#include "h.h"\nint small(int a);\nint small(int a) { return less(a); }\n', t_c=TEST)
    p.write("inc/h.h", "static inline int less(int a) { return a < 3; }\n")
    build = "$CC -I%s/inc a.c t.c -o t"
    p.analyze("--source-only", build=build % p.root, target="inc/h.h").expect(3, killed=0, survived=0)
    p.analyze("--source-only", build=build % ".", target="inc/h.h").expect(0, incomplete=0)


# ---- M3: what a trial leaves behind ----
LEFTOVER = """#include <stdio.h>
int small(int a); int note(int a);
int main(void) {
  FILE *f = fopen("db", "a"); fputs("x\\n", f); fclose(f);
  if (small(2) != 1 || small(3) != 0) return 1; /* before the cleanup */
  note(5); note(6);
  int rows = 0, ch; f = fopen("db", "r"); while ((ch = fgetc(f)) != EOF) rows += ch == 10; fclose(f);
  return rows != 1 ? 2 : remove("db"); }
"""


@case
def m3_leftover_of_a_trial(root):
    p = Project(root, a_c=SMALL + NOTE, t_c=LEFTOVER)
    run = p.analyze("--min-score", "100").expect(3, killed=0)
    assert "a trial left something behind" in run.err, run
    assert all(f["verdict"] == "unstable" for f in run.findings), run
    (p.root / "db").unlink()
    run = p.analyze(test="rm -f db; ./t").expect(2, incomplete=0)
    assert run.n("killed", "survived") == (4, 4), run


@case
def m3_leftover_is_not_kept_in_the_checkpoint(root):
    p = Project(root, a_c=SMALL + NOTE, t_c=LEFTOVER)
    ck = str(p.root.parent / "ck")
    run = p.analyze("--checkpoint", ck).expect(3, killed=0)
    assert run.count("unstable") == 8 == len(run.findings), run
    (p.root / "db").unlink()
    run = p.analyze("--checkpoint", ck).expect(3, killed=0)
    assert run.count("unstable") == 8 == len(run.findings), run


@case
def m3_parallel_trials_that_share_a_file(root):
    # Every trial takes the same lock directory: side by side, one fails whatever its mutant does
    p = Project(root, a_c=SMALL + NOTE, t_c="int small(int a); int note(int a);\nint main(void) { note(5); note(6); "
                "return small(2) == 1 && small(3) == 0 && small(1) == 1 ? 0 : 1; }\n")
    test = "mkdir lock || exit 9; sleep .1; ./t; rc=$?; rmdir lock; exit $rc"
    alone = p.analyze(test=test).expect(2, incomplete=0)
    run = p.analyze("-j", "4", test=test)
    assert run.killed() <= alone.killed(), f"false kills: {run}"
    assert "one at a time" in run.err, run


NOTED = "int small(int a); int note(int a);\nint main(void) { note(5); note(6); " \
        "return small(2) == 1 && small(3) == 0 && small(1) == 1 ? 0 : 1; }\n"


@case
def m3_parallel_rebuilds_that_share_a_lock(root):
    # As above for mutants rebuilt in copies: a copy has a directory of its own, but shares all outside it
    p = Project(root, a_c=NOTE + SMALL, t_c=NOTED)
    lock = p.root.parent / "lock"
    test = f"mkdir '{lock}' || exit 9; sleep .1; ./t; rc=$?; rmdir '{lock}'; exit $rc"
    for profile in ("targeted", "full"):  # every kill is judged again, or a sample first
        options = ("--source-only", "--mutators", profile)
        alone = p.analyze(*options, test=test).expect(2, incomplete=0)
        run = p.analyze(*options, "-j", "4", test=test).expect(2, incomplete=0)
        assert run.verdicts() == alone.verdicts(), f"{profile}: false kills: {run}\n---- alone: {alone}"
        assert "one at a time" in run.err, run


# A test that disturbs itself in a way that can be repeated: the first trial of each mutant fails whatever
# the mutant does (another trial had the port), later ones do not. Every trial and control is logged
def disturbed(out, body="./t"):
    return (f"if [ -n \"$TMT_MUTANT_ID\" ]; then echo M >> '{out}/log'; sleep .15; mkdir '{out}/'$TMT_MUTANT_ID 2>/dev/null && "
            f"{{ ./t; exit 1; }}; else echo C >> '{out}/log'; sleep .15; fi; {body}")


@case
def m3_control_during_the_recheck_does_not_trust_the_pool(root):
    # The kills of both() are timeouts that a control confirms. That control, passing while a sample of the
    # pool's kills is judged again, says nothing of the rest of them
    notes = "".join(f"int note{k}(int a);\nint note{k}(int a) {{ return a > 5; }}\n" for k in range(5))
    calls = "".join(f"note{k}(5); note{k}(6); " for k in range(5))
    p = Project(root, a_c="int both(int a, int b);\nint both(int a, int b) { return a && b; }\n" + notes + SMALL,
                t_c="int both(int a, int b); int small(int a); " + "".join(f"int note{k}(int a); " for k in range(5)) +
                    f"\nint main(void) {{ {calls}return both(1, 1) && small(2) == 1 && small(3) == 0 && small(1) == 1 ? 0 : 1; }}\n")
    out = p.root.parent / "out"
    out.mkdir()
    test = f'if [ "$TMT_MUTANT_FN" = both ]; then ./t; exec sleep 60; fi; ' + disturbed(out)
    rules = [w for r in ("comparison-boundary", "comparison-negation", "integer-threshold", "logical-op") for w in ("--rule", r)]
    run = p.analyze("-j", "4", "--full", *rules, "--timeout", "5", "--timeout-as-killed", test=test).expect(2, incomplete=0)
    wrong = [f for f in run.findings if (f["verdict"] == "killed") == f["fn"].startswith("note")]
    assert not wrong, f"{wrong}\n{run}"
    assert any(f["fn"] == "both" and f["evidence"] == "timeout-killed" for f in run.findings), run


@case
def m3_interrupted_and_resumed(root):
    # A kill counts for a resumed run only once the checks after the trials confirmed it: a run stopped
    # at any stage and resumed ends as one that nothing stopped
    header, *rows = [line.split("\t") for line in (PICT / "checkpoint_trust.tsv").read_text().splitlines()]
    def attempt(row):
        try:
            resume(root / "-".join(row), dict(zip(header, row)))
        except Exception as e:
            raise AssertionError(f"{dict(zip(header, row))}: {e}") from e
    with ThreadPoolExecutor(6) as pool:
        list(pool.map(attempt, rows))


def resume(root, row):
    leftover = row["Fault"] == "leftover"
    p = Project(root, a_c=SMALL + NOTE if leftover else NOTE + SMALL, t_c=NOTED)
    out = p.root.parent / "out"
    out.mkdir()
    (out / "log").touch()
    log = f"if [ -n \"$TMT_MUTANT_ID\" ]; then echo M >> '{out}/log'; else echo C >> '{out}/log'; fi; sleep .15; "
    test = {"none": log + "./t",
            "interference": disturbed(out),
            # as LEFTOVER, in a place the build copies share too
            "leftover": log + f"./t; rc=$?; test ! -e '{out}/db' || exit 2; test $rc = 0 || touch '{out}/db'; exit $rc"}[row["Fault"]]
    mode = ("--source-only", "--mutators", "targeted") if row["Mode"] == "source" else ()
    ck = ("--checkpoint", str(p.root.parent / "ck"))
    clean = p.analyze(*mode).expect(2, killed=4, survived=4, incomplete=0)

    def reached():
        seen = (out / "log").read_text().split()
        trials = seen.count("M")
        return {"workers": trials >= int(row["Jobs"]) + 2,
                "recheck": trials >= 8 + 2,  # every mutant had its trial of the pool
                "control": trials >= 8 and seen[-1] == "C"}[row["Stage"]]

    if row["Stage"] != "none":
        first = p.analyze(*mode, *ck, "-j", row["Jobs"], test=test, stop_when=reached)
        assert first.rc == 130, f"not interrupted: {first}"
    if leftover and (out / "db").exists():
        (out / "db").unlink()  # what the failing baseline of the resumed run would ask the user for
    run = p.analyze(*mode, *ck, "-j", row["ResumeJobs"], test=test)
    if leftover:
        run.expect(3, killed=0)
        assert "a trial left something behind" in run.err, run
        survived, unstable = run.n("survived")[0], run.count("unstable")
        assert survived + unstable == 8 and unstable >= 4, run
        if row["Jobs"] == row["ResumeJobs"] == "1":
            assert unstable == 8, run
    else:
        run.expect(2, incomplete=0)
        assert run.verdicts() == clean.verdicts(), f"{run}\n---- clean: {clean}"
        # what the finished run saved is all it takes to report again
        again = p.analyze(*mode, *ck, test=test).expect(2, probe_replays=0, source_replays=0)
        assert again.verdicts() == clean.verdicts(), again


# ---- M5: no mutant compiles ----
@case
def m5_every_mutant_non_viable(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    build = "grep -q 'a < 3' a.c || { echo 'a.c:2: error: no such mutation' >&2; exit 1; }; $CC a.c t.c -o t"
    for quiet in ((), ("--quiet",)):
        run = p.analyze("--source-only", "--rule", "comparison-boundary", *quiet, build=build).expect(3, killed=0, survived=0)
        assert run.n("non_viable") == run.n("mutants_total") and "no such mutation" in run.err, run


# ---- M6: objects that change their name ----
@case
def m6_renamed_and_copied_objects(root):
    p = Project(root, a_c=SMALL, b_c=NOTE, t_c=TEST)
    link = " && $CC t.c a.o b.o -o t"
    plain = p.analyze("--include", "b.c", build="$CC -c a.c -o a.o && $CC -c b.c -o b.o" + link)
    assert plain.n("mutants_total") == (8,), plain
    for how in ("mv", "cp"):
        build = f"$CC -c a.c -o a.tmp.o && {how} a.tmp.o a.o && $CC -c b.c -o b.tmp.o && {how} b.tmp.o b.o" + link
        run = p.analyze("--include", "b.c", build=build)
        assert run.rc == plain.rc and run.n("killed", "survived", "unreached") == plain.n("killed", "survived", "unreached"), run


@case
def m6_object_changed_after_its_compile(root):
    p = Project(root, a_c=SMALL, b_c=NOTE, t_c=TEST)
    strip = "strip -x" if MAC else "strip -g"
    build = f"$CC -c a.c -o a.o && $CC -c b.c -o b.tmp.o && {strip} b.tmp.o -o b.o && $CC t.c a.o b.o -o t"
    run = p.analyze("--include", "b.c", build=build)
    total = run.report["summary"]["mutants_total"]
    assert run.rc == 3 or total == 8, f"mutants dropped in silence: {run}"
    # none of the instrumented objects is linked
    run = p.analyze(build="$CC -c a.c -o a.o; " + REAL_CC + " -c a.c -o plain.o && $CC t.c plain.o -o t").expect(3, killed=0)
    assert "holds any of them" in run.err, run


@case
def m6_marker_text_in_a_program(root):
    p = Project(root, a_c=SMALL, t_c='const volatile char m[] = "tmt-c-instrumented-tu:00000001";\n' + TEST)
    p.analyze(build="$CC -c t.c -o t.o && $CC -c a.c -o a.o && $CC t.o a.o -o t").expect(0, incomplete=0)


# ---- M8.3: --restore-outputs ----
@case
def m8_program_changed_after_the_link(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    subprocess.run([REAL_CC, "a.c", "t.c", "-o", "t"], cwd=p.root, check=True)
    before = (p.root / "t").read_bytes()
    for after in ("strip t", "cp t t2 && mv t2 t", *(["codesign -f -s - t"] if MAC else [])):
        run = p.analyze("--restore-outputs", build=BUILD + " && " + after).expect(0, incomplete=0)
        assert (p.root / "t").read_bytes() == before, f"{after}: not restored: {run}"
        assert "kept in" not in run.err, run


# ---- M11 ----
@case
def m11_long_operands_do_not_merge(root):
    lhs = " + ".join(["a_very_long_parameter_name_number_one"] * 8)
    p = Project(root, a_c=f"int lng(int a_very_long_parameter_name_number_one);\n"
                f"int lng(int a_very_long_parameter_name_number_one) {{ return {lhs} > 100; }}\n",
                t_c="int lng(int a);\nint main(void) { return lng(50) == 1 && lng(1) == 0 ? 0 : 1; }\n")
    probes, source = p.analyze(), p.analyze("--source-only", "--mutators", "targeted")
    for run in (probes, source):
        thresholds = [f for f in run.findings if f["rule"] == "integer-threshold"]
        assert len(thresholds) == 2 == len({f["id"] for f in thresholds}), run


@case
def cmake_include_warning(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    # Removing the compiler input leaves an incomplete graph in every directory.
    for directory, source, warn in [
        ("out/CMakeFiles/CMakeScratch/TryCompile-abc", "CMakeCCompilerABI.c", False),
        ("out/CMakeFiles/CMakeTmp", "CMakeCXXCompilerABI.cpp", False),
        ("out/CMakeFiles/ordinary.dir", "CMakeCCompilerABI.c", True),
    ]:
        build = (f"mkdir -p {directory} && cp t.c {directory}/{source} && "
                 f"(cd {directory} && $CC -c {source} -o abi.o && rm {source} abi.o) && " + BUILD)
        run = p.analyze("--rule", "comparison-boundary", build=build).expect(0, killed=1)
        assert ("incomplete include graph for" in run.err) == warn, run
        if warn:
            assert f"/{source}. Probes may miss" in run.err, run


@case
def cmake_checkpoint(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    p.write("id.c", "int main(void) { return 0; }\n")
    settings = p.write("CMakeLists.txt", "project(test C)\n")
    # The first configure and each subsequent build/test write different bookkeeping.
    build = ("if ! test -e out/CMakeCache.txt; then probe=out/CMakeFiles/CMakeScratch/TryCompile-abc; "
             "mkdir -p $probe && (cd $probe && $CC -c ../../../../t.c -o abi.o && rm abi.o) && rmdir $probe || exit 1; fi; "
             "id=out/CMakeFiles/4.1/CompilerIdC; if ! test -d $id; then mkdir -p $id && "
             "cp id.c $id/CMakeCCompilerId.c && (cd $id && $CC CMakeCCompilerId.c) || exit 1; fi; "
             "mkdir -p out/CMakeFiles/t.dir out/sub/CMakeFiles; "
             "for f in CMakeCache.txt CTestTestfile.cmake cmake_install.cmake CMakeFiles/t.dir/compiler_depend.make "
             "sub/CTestTestfile.cmake sub/CMakeFiles/progress.marks; do echo $$ >> out/$f; done; " + BUILD)
    test = "mkdir -p out/Testing/Temporary; echo $$ >> out/Testing/Temporary/LastTest.log; ./t"
    def trial():
        return p.analyze("--checkpoint", "ck", "--rule", "comparison-boundary", build=build, test=test)
    trial().expect(0, killed=1)
    trial().expect(0, killed=1, probe_replays=0)
    for path in [settings, p.root / "out/config.h", p.root / "Testing/input", p.root / "CMakeFiles/input",
                 p.root / "lib/CTestTestfile.cmake"]:
        old = path.read_bytes() if path.exists() else None
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(b"changed\n")
        assert "fingerprint mismatch" in trial().expect(1).err, path
        if old is None:
            path.unlink()
            if path.parent.name != "out":
                path.parent.rmdir()
        else:
            path.write_bytes(old)
    trial().expect(0, killed=1, probe_replays=0)


@case
def m11_candidates_that_are_not_judged(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    ids = [f["id"] for f in p.analyze().findings]
    chosen = p.root.parent / "ids"
    chosen.write_text("\n".join(ids) + "\n")
    p.analyze("--candidates-from", str(chosen)).expect(0, incomplete=0)
    chosen.write_text("\n".join(ids + ["0000000000000000"]) + "\n")
    for quiet in ((), ("--quiet",)):
        run = p.analyze("--candidates-from", str(chosen), *quiet).expect(3, killed=len(ids))
        assert "were not judged" in run.err, run


@case
def m11_list_gives_the_ids_of_analyze(root):
    body = "struct %s { int f(int a) { return a < 3; } };\n"
    p = Project(root)
    p.write("a.h", "struct A { int f(int a) { return a < 3; } };\nstruct B { int f(int a) { return a < 3; } };\n")
    p.write("t.cc", '#include "a.h"\nint main() { A a; B b; return a.f(2) && !a.f(3) && a.f(1) && b.f(2) ? 0 : 1; }\n')
    listed = subprocess.run([TMTC, "list", "--no-config", "--dir", str(p.root), "--source-only", "--format", "json",
                             "--parse-arg", "-xc++", "a.h"], cwd=p.root, env=ENV, capture_output=True, text=True)
    ids = [f["id"] for f in json.loads(listed.stdout)["findings"]]
    assert ids and len(ids) == len(set(ids)), (body, listed.stdout[:800], listed.stderr)
    run = p.analyze("--source-only", "--parse-arg", "-xc++", build="$CXX t.cc -o t", target="a.h")
    assert {f["id"] for f in run.findings} == set(ids), (ids, str(run))


# ---- S1: --source-only builds that v0.23.0 refused ----
@case
def s1_tmpdir_in_the_project_and_sources_in_it(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    (p.root / "tmp").mkdir()
    env = {"TMPDIR": str(p.root / "tmp")}
    p.analyze("--source-only", build='$CC -c a.c -o "$TMPDIR/a.o" && $CC t.c "$TMPDIR/a.o" -o t', env=env).expect(0, incomplete=0)
    build = 'cat a.c t.c > "$TMPDIR/all.c" && $CC "$TMPDIR/all.c" -o t'
    p.analyze("--source-only", build=build, env=env).expect(0, incomplete=0)
    p.analyze("--source-only", build=build).expect(0, incomplete=0)


@case
def s1_header_only_the_test_compiles(root):
    p = Project(root, a_c="int other(void);\nint other(void) { return 0; }\n",
                h_h="static inline int small(int a) { return a < 3; }\n",
                t_c='#include "h.h"\nint main(void) { return small(2) == 1 && small(3) == 0 && small(1) == 1 ? 0 : 1; }\n')
    p.write("Makefile", "all: a.o\na.o: a.c\n\t$(CC) -c a.c -o a.o\nt: t.c h.h a.o\n\t$(CC) t.c a.o -o t\ncheck: t\n\t./t\n")
    p.analyze("--source-only", build="make -s all", test="make -s check", target="h.h").expect(0, incomplete=0)


@case
def s1_unrelated_source_through_an_absolute_link(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    p.write("vendor/v.c", "int vendored;\n")
    (p.root / "v.c").symlink_to(p.root / "vendor/v.c")
    p.analyze("--source-only", build="$CC a.c t.c v.c -o t").expect(0, incomplete=0)


@case
def s1_sanitizer_build_with_its_own_compiler(root):
    at = "int at(const int *v, int n, int i);\n"
    p = Project(root, a_c=at + "int at(const int *v, int n, int i) { return i < n ? v[i] : -1; }\n",
                t_c="#include <stdlib.h>\n" + at + "int main(void) { int *v = malloc(12); v[0] = v[1] = v[2] = 2; "
                "int ok = at(v, 3, 1) == 2; volatile int x = at(v, 3, 3); (void)x; free(v); return !ok; }\n")
    run = p.analyze("--source-only", "--rule", "comparison-boundary", "--timeout", "30",
                    "--sanitizer-build-cmd", f"{REAL_CC} -g -fsanitize=address a.c t.c -o t")
    run.expect(0, sanitizer_kills=1, incomplete=0)


@case
def s1_checkpoint_with_a_temporary_source(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    build = ('echo "int probe;" > conftest.c && $CC -c conftest.c -o conftest.o && rm -f conftest.c conftest.o && ' + BUILD)
    for options in (("--source-only",), ()):
        ck = str(p.root.parent / ("ck" + "".join(options)))
        for _ in range(2):
            run = p.analyze("--checkpoint", ck, *options, build=build).expect(0, incomplete=0)
        assert run.n("source_replays", "probe_replays") == (0, 0), run


# ---- S2: what a saved verdict depends on ----
@case
def s2_header_only_the_test_reads(root):
    p = Project(root, a_c=SMALL, t_c='#include "../ext/cases.h"\nint small(int a);\nint main(void) { return CASES ? 0 : 1; }\n')
    header = p.root.parent / "ext/cases.h"
    header.parent.mkdir()
    ck = str(p.root.parent / "ck")
    header.write_text("#define CASES small(2) == 1 && small(3) == 0 && small(1) == 1\n")
    p.analyze("--checkpoint", ck).expect(0)
    p.analyze("--checkpoint", ck).expect(0, probe_replays=0)
    header.write_text("#define CASES small(1) == 1\n")
    p.analyze("--checkpoint", ck).expect(1)
    p.analyze("--checkpoint", ck, "--checkpoint-reset-on-mismatch").expect(2)


@case
def s2_environment(root):
    p = Project(root, a_c=SMALL, t_c="#include <stdlib.h>\nint small(int a);\nint main(void) {\n"
                "  if (getenv(\"TEST_FULL\") && small(3) != 0) return 1;\n  return small(2) == 1 ? 0 : 1; }\n")
    ck = str(p.root.parent / "ck")
    p.analyze("--checkpoint", ck, env={"TEST_FULL": "1"}).expect(0)
    # the session's own variables do not count
    p.analyze("--checkpoint", ck, env={"TEST_FULL": "1", "SHLVL": "77", "TERM_SESSION_ID": "x", "OLDPWD": "/"}).expect(0, probe_replays=0)
    for name in ("WEZTERM_PANE", "KITTY_WINDOW_ID", "VSCODE_PID", "TERM_PROGRAM", "ITERM_PROFILE", "TMUX_PANE", "GITHUB_SHA",
                 "GITHUB_TOKEN", "RUNNER_TEMP", "CI", "SSH_TTY", "DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR",
                 "__CFBundleIdentifier", "MallocNanoZone"):
        run = p.analyze("--checkpoint", ck, env={"TEST_FULL": "1", name: "changed-by-the-test"})
        assert run.rc == 0 and run.n("probe_replays") == (0,), f"{name}: {run}"
    p.analyze("--checkpoint", ck).expect(1)


# ---- S4, S6 ----
@case
def s4_no_network_in_builds(root):
    if not MAC and subprocess.run(["unshare", "--user", "--map-root-user", "--net", "true"], capture_output=True).returncode:
        return print("[cli] SKIP --network none: unshare cannot create a user and network namespace here")
    p = Project(root, a_c=SMALL, t_c=TEST)
    # Connecting a datagram socket sends nothing: it only asks for a route (to a documentation address)
    p.write("probe.py", "import socket\nsocket.socket(socket.AF_INET, socket.SOCK_DGRAM).connect(('192.0.2.1', 9))\n")
    log = p.root.parent / "reached"
    build = f"python3 probe.py 2>/dev/null && echo $PWD >> '{log}'; " + BUILD
    p.analyze("--source-only", "--network", "none", build=build).expect(0)
    assert not log.exists(), f"a build reached the network: {log.read_text()}"


@case
def s6_report_only_require_reached(root):
    p = Project(root, a_c=SMALL + NOTE, t_c=TEST)
    p.analyze("--report-only", "--require-reached", "--lines", "a.c:2").expect(0)
    p.analyze("--report-only", "--require-reached", "--lines", "a.c:4").expect(1)


# ---- S9: compiles tmt-cc broke ----
@case
def s9_strict_warnings(root):
    p = Project(root, a_c="int small(int a);\nint small(int a) { return a < 3; }\nint same(double x);\n"
                "int same(double x) { return x < 2.0; }\n", t_c=TEST)
    run = p.analyze(build="$CC -Wall -Wextra -Wpedantic -Wfloat-equal -Wcast-qual -Wconversion -Wshadow "
              "-Werror a.c t.c -o t").expect(0, incomplete=0)
    assert run.n("unreached")[0] > 0, run


@case
def s9_file_macro(root):
    p = Project(root, a_c=SMALL + "const char *where(void);\nconst char *where(void) { return __FILE__; }\n",
                t_c="#include <string.h>\nint small(int a); const char *where(void);\nint main(void) { "
                "return !strcmp(where(), WHERE) && small(2) == 1 && small(3) == 0 && small(1) == 1 ? 0 : 1; }\n")
    for name in ("a.c", f"{p.root}/a.c"):
        build = f"$CC -c {name} -o a.o && $CC -DWHERE='\"{name}\"' t.c a.o -o t"
        p.analyze(build=build).expect(0, incomplete=0)


@case
def s9_nested_quoted_include(root):
    p = Project(root, a_c='#include "outer.h"\n#include "own.h"\nint small(int a);\nint small(int a) { return a < LIMIT + OWN; }\n',
                t_c=TEST)
    p.write("src/limit.h", "#error the header beside the source is not what inc/outer.h includes\n")
    p.write("src/own.h", "#define OWN 0\n")
    p.write("inc/outer.h", "#include <sub.h>\n")
    p.write("inc/sub.h", '#include "deep/x.h"\n')
    p.write("other/deep/x.h", "#include <limit_real.h>\n")
    p.write("other/limit_real.h", "#define LIMIT 3\n")
    p.write("src/deep/x.h", "#error found through the directory of the source\n")
    shutil.move(p.root / "a.c", p.root / "src/a.c")
    build = "$CC -Iinc -Iother -MD -c src/a.c -o a.o && $CC t.c a.o -o t"
    subprocess.run(["sh", "-c", build], cwd=p.root, env=dict(ENV, CC=REAL_CC), check=True)
    p.analyze("--keep-instrumented-outputs", build=build, target="src/a.c").expect(0, incomplete=0)
    dep = (p.root / "a.d").read_text()
    assert "src/a.c" in dep and "src/own.h" in dep and "tu_" not in dep and str(p.root) not in dep, dep


@case
def s9_save_temps(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    p.analyze(build="$CC -save-temps -c a.c -o a.o && test -s a.s && test -s a.i && $CC t.c a.o -o t").expect(0, incomplete=0)
    assert not list(p.root.glob("tu_*")), list(p.root.iterdir())


@case
def s9_sectcreate(root):
    if not MAC:
        return
    p = Project(root, a_c=SMALL, t_c=TEST)
    p.write("info.c", "not a source\n")
    p.analyze(build="$CC a.c t.c -sectcreate __TEXT __info info.c -o t").expect(0, incomplete=0)


@case
def s9_configure_probes_that_fail(root):
    p = Project(root, a_c=SMALL, t_c=TEST)
    probe = ("printf '#include <no_such_header.h>\\nint f(int a) { return a < 3; }\\n' > conftest.c; "
             "if $CC -c conftest.c -o conftest.o 2>/dev/null; then exit 1; fi; rm -f conftest.c conftest.o; ")
    p.analyze("--exclude-rule", "logical-op", "--exclude-rule", "logical-operand", build=probe + BUILD,
              target=None).expect(0, incomplete=0)
    # a target that only its instrumented form fails to compile is still told
    bad = "$CC -c b.c -o b.o 2>/dev/null; "
    p.write("b.c", "int broken(int a) { return a < ; }\n")
    p.analyze(build=bad + BUILD).expect(0, incomplete=0)


def main():
    failed = []
    chosen = [c for c in CASES if not sys.argv[2:] or c.__name__ in sys.argv[2:]]
    with tempfile.TemporaryDirectory() as scratch:
        def attempt(fn):
            root = Path(scratch) / fn.__name__
            root.mkdir()
            try:
                fn(root)
            except Exception:  # every case is reported, not only the first that fails
                return fn.__name__, traceback.format_exc()
            return fn.__name__, None
        with ThreadPoolExecutor(6) as pool:
            for name, error in pool.map(attempt, chosen):
                if error:
                    failed.append(name)
                    print(f"---- {name}\n{error}")
    if failed:
        sys.exit(f"cli_campaign_v024: FAILED {len(failed)} of {len(chosen)}: {' '.join(failed)}")
    print(f"[cli] v0.24 wrapper, build copies and campaign: {len(chosen)} cases verified.")


main()
