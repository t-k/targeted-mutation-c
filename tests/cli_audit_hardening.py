"""Regression tests for audit-hardening fixes (Must Fix #1-#9 and Should Fix items)."""
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import sys
import tempfile

TMTC = sys.argv[1]


def run_cmd(cmd, cwd, env=None, timeout=120):
    eff = dict(os.environ if env is None else env)
    for k in ("MAKEFLAGS", "MFLAGS", "GNUMAKEFLAGS", "MAKEOVERRIDES"):
        eff.pop(k, None)
    return subprocess.run(cmd, cwd=cwd, env=eff, capture_output=True, text=True, timeout=timeout)


def test_1_baseline_protection(tmp: Path):
    proj = tmp / "t1_baseline"
    proj.mkdir()
    lib_c = proj / "lib.c"
    orig_lib = "int f(int a) { return a < 3; }\n"
    lib_c.write_text(orig_lib)
    (proj / "main.c").write_text("int f(int a);\nint main(void) { return f(2) == 1 ? 0 : 1; }\n")
    hdr_only = proj / "only_inc.h"
    orig_hdr = "#include <stdio.h>\n"
    hdr_only.write_text(orig_hdr)

    base_cmd = [
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
        "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c",
    ]

    # Non-baseline C source rejected without modifying a single byte
    for extra in ([], ["--replace-baseline"]):
        r = run_cmd(base_cmd + extra + ["--write-baseline", str(lib_c)], cwd=proj)
        assert r.returncode == 1, (extra, r.returncode, r.stderr)
        assert lib_c.read_text() == orig_lib, "lib.c was modified!"

    # #include-only header file and existing empty file rejected
    r = run_cmd(base_cmd + ["--write-baseline", str(hdr_only)], cwd=proj)
    assert r.returncode == 1, (r.returncode, r.stderr)
    assert hdr_only.read_text() == orig_hdr

    empty_file = proj / "empty.txt"
    empty_file.write_text("")
    r = run_cmd(base_cmd + ["--write-baseline", str(empty_file)], cwd=proj)
    assert r.returncode == 1, (r.returncode, r.stderr)
    assert empty_file.read_text() == ""

    # --baseline lib.c (read side) rejected
    r = run_cmd(base_cmd + ["--baseline", str(lib_c)], cwd=proj)
    assert r.returncode == 1, (r.returncode, r.stderr)

    # Valid new baseline creation succeeds
    bl = proj / "tmt.baseline"
    r = run_cmd(base_cmd + ["--write-baseline", str(bl)], cwd=proj)
    assert r.returncode in (0, 2), (r.returncode, r.stderr)
    assert bl.exists() and "BLV2\t" in bl.read_text()
    saved_bl = bl.read_text()

    # Unreadable existing baseline must fail instead of being treated as absent
    if os.geteuid() != 0:
        bl.chmod(0)
        try:
            r = run_cmd(base_cmd + ["--write-baseline", str(bl)], cwd=proj)
            assert r.returncode == 1, (r.returncode, r.stderr)
        finally:
            bl.chmod(0o600)
        assert bl.read_text() == saved_bl
    print("[audit] #1 baseline protection verified.")


def test_2_macos_network_none(tmp: Path):
    if platform.system() != "Darwin":
        print("[audit] #2 macOS --network none skipped on non-Darwin.")
        return
    proj = tmp / "t2_net"
    proj.mkdir()
    (proj / "lib.c").write_text("int f(int a) { return a < 5; }\n")
    (proj / "main.c").write_text(r'''
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
int f(int a);
int main(void) {
  if (f(4) != 1 || f(5) != 0) return 1;
  /* External UDP sendto must fail with EPERM */
  int u = socket(AF_INET, SOCK_DGRAM, 0);
  if (u < 0) return 2;
  struct sockaddr_in ext = {0};
  ext.sin_family = AF_INET;
  ext.sin_port = htons(53);
  inet_pton(AF_INET, "1.1.1.1", &ext.sin_addr);
  ssize_t n = sendto(u, "x", 1, 0, (struct sockaddr *)&ext, sizeof(ext));
  int uerr = errno;
  close(u);
  if (n >= 0 || uerr != EPERM) {
    fprintf(stderr, "UDP not blocked with EPERM: n=%zd errno=%d\n", n, uerr);
    return 3;
  }
  /* External TCP connect must fail with EPERM */
  int t = socket(AF_INET, SOCK_STREAM, 0);
  if (t < 0) return 4;
  ext.sin_port = htons(80);
  int rc = connect(t, (struct sockaddr *)&ext, sizeof(ext));
  int terr = errno;
  close(t);
  if (rc == 0 || terr != EPERM) {
    fprintf(stderr, "TCP not blocked with EPERM: rc=%d errno=%d\n", rc, terr);
    return 5;
  }
  /* Loopback TCP connect to a local listening socket must succeed */
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in lo = {0};
  lo.sin_family = AF_INET;
  lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  lo.sin_port = 0;
  if (bind(srv, (struct sockaddr *)&lo, sizeof(lo)) != 0 || listen(srv, 1) != 0) return 6;
  socklen_t slen = sizeof(lo);
  if (getsockname(srv, (struct sockaddr *)&lo, &slen) != 0) return 7;
  int cli = socket(AF_INET, SOCK_STREAM, 0);
  rc = connect(cli, (struct sockaddr *)&lo, sizeof(lo));
  close(cli);
  close(srv);
  if (rc != 0) {
    fprintf(stderr, "Loopback TCP failed: errno=%d\n", errno);
    return 8;
  }
  return 0;
}
''')
    r = run_cmd([
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
        "--network", "none",
        "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c",
    ], cwd=proj)
    assert r.returncode in (0, 2), (r.returncode, r.stderr, r.stdout)
    rep = json.loads(r.stdout)
    assert rep["evaluation"] == "complete" and rep["summary"]["killed"] > 0, rep
    print("[audit] #2 macOS --network none EPERM + loopback verified.")


def test_3_wp_mmd_depfile(tmp: Path):
    proj = tmp / "t3_wp_mmd"
    proj.mkdir()
    (proj / "val.h").write_text("#define VAL 3\n")
    (proj / "lib.c").write_text('#include "val.h"\nint f(int a) { return a < VAL; }\n')
    (proj / "main.c").write_text("int f(int a);\nint main(void) { return f(2) == 1 && f(3) == 0 ? 0 : 1; }\n")
    (proj / "Makefile").write_text(
        "app: main.o lib.o\n\t$(CC) main.o lib.o -o app\n"
        "lib.o: lib.c\n\t$(CC) -std=c11 -Wp,-MMD,lib.d -c lib.c -o lib.o\n"
        "main.o: main.c\n\t$(CC) -std=c11 -c main.c -o main.o\n"
        "-include lib.d\n"
    )
    for extra in ([], ["--source-only"]):
        r = run_cmd([
            TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
            "--build-cmd", "make", "--test-cmd", "./app", "lib.c",
        ] + extra, cwd=proj)
        assert r.returncode in (0, 2), (extra, r.returncode, r.stderr)
        dep = (proj / "lib.d").read_text()
        assert "tu_" not in dep, (extra, dep)
        assert "tmt_c_rt" not in dep, (extra, dep)
        # Subsequent normal make must succeed
        m = run_cmd(["make"], cwd=proj)
        assert m.returncode == 0, (extra, m.stderr)
    print("[audit] #3 -Wp,-MMD depfile preservation verified.")


def test_4_abs_path_makefile(tmp: Path):
    proj = tmp / "t4_abs"
    proj.mkdir()
    lib_c = proj / "lib.c"
    lib_c.write_text("int f(int a) { return a < 3; }\n")
    (proj / "main.c").write_text("int f(int a);\nint main(void) { return f(2) == 1 && f(3) == 0 ? 0 : 1; }\n")
    (proj / "Makefile").write_text(
        f"app: {proj}/main.c {proj}/lib.c\n"
        f"\t$(CC) -std=c11 {proj}/main.c {proj}/lib.c -o app\n"
    )
    cmd = [
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--source-only", "--format", "json",
        "--build-cmd", "make", "--test-cmd", "./app", "lib.c",
    ]
    # Both first and second consecutive runs must reject with exit 3 (no false survivors)
    for run_no in (1, 2):
        r = run_cmd(cmd, cwd=proj)
        assert r.returncode == 3, (run_no, r.returncode, r.stderr, r.stdout)
        rep = json.loads(r.stdout)
        assert rep["summary"]["survived"] == 0 and rep["summary"]["incomplete"] > 0, (run_no, rep)

    # M2: another TU recompiles in copy while target's stale object is reused -> error
    proj2 = tmp / "t4_partial_recompile"
    proj2.mkdir()
    (proj2 / "lib.c").write_text("int f(int a) { return a < 3; }\n")
    (proj2 / "main.c").write_text("int f(int a);\nint main(void) { return f(2) == 1 && f(3) == 0 ? 0 : 1; }\n")
    (proj2 / "Makefile").write_text(
        f"app: main.o lib.o\n\t$(CC) main.o lib.o -o app\n"
        f"lib.o: {proj2}/lib.c\n\t$(CC) -std=c11 -c {proj2}/lib.c -o lib.o\n"
        f".PHONY: main.o\nmain.o:\n\t$(CC) -std=c11 -c main.c -o main.o\n"
    )
    r = run_cmd([
        TMTC, "analyze", "--dir", str(proj2), "--no-config", "--source-only", "--format", "json",
        "--build-cmd", "make", "--test-cmd", "./app", "lib.c",
    ], cwd=proj2)
    assert r.returncode == 3, (r.returncode, r.stderr, r.stdout)
    rep = json.loads(r.stdout)
    assert rep["summary"]["survived"] == 0 and rep["summary"]["incomplete"] > 0, rep

    # M3: foreign -o output path into original tree -> error (not non-viable), original untouched
    proj3 = tmp / "t4_foreign_out"
    proj3.mkdir()
    (proj3 / "lib.c").write_text("int f(int a) { return a < 3; }\n")
    (proj3 / "main.c").write_text("int f(int a);\nint main(void) { return f(2) == 1 && f(3) == 0 ? 0 : 1; }\n")
    sentinel = proj3 / "out.o"
    sentinel.write_text("SENTINEL")
    r = run_cmd([
        TMTC, "analyze", "--dir", str(proj3), "--no-config", "--source-only", "--min-score", "80", "--format", "json",
        "--build-cmd", f"$CC -std=c11 -c lib.c -o {proj3}/out.o && $CC -std=c11 main.c {proj3}/out.o -o app",
        "--test-cmd", "./app", "lib.c",
    ], cwd=proj3)
    assert r.returncode == 3, (r.returncode, r.stderr, r.stdout)
    rep = json.loads(r.stdout)
    assert rep["summary"]["non_viable"] == 0 and rep["summary"]["incomplete"] > 0, rep
    print("[audit] #4 absolute-path Makefile, stale-object reuse, and foreign output guard verified.")


def test_5_checkpoint_ext_header_and_env(tmp: Path):
    ext_dir = tmp / "t5_ext"
    ext_dir.mkdir()
    ext_h = ext_dir / "ext.h"
    ext_h.write_text("#define CHECK_BOUND 1\n")

    proj = tmp / "t5_proj"
    proj.mkdir()
    (proj / "lib.c").write_text('#include "ext.h"\nint f(int a) { return a < 3; }\n')
    (proj / "main.c").write_text(
        '#include "ext.h"\n'
        "int f(int a);\n"
        "int main(void) { if (f(2) != 1) return 1; if (CHECK_BOUND && f(3) != 0) return 1; return 0; }\n"
    )
    ckpt = tmp / "t5.ckpt"
    env = os.environ.copy()
    env["CFLAGS"] = f"-I{ext_dir}"
    cmd = [
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
        "--checkpoint", str(ckpt), "--checkpoint-reset-on-mismatch",
        "--build-cmd", "$CC -std=c11 $CFLAGS main.c lib.c -o app", "--test-cmd", "./app", "lib.c",
    ]
    r1 = run_cmd(cmd, cwd=proj, env=env)
    assert r1.returncode == 0, (r1.returncode, r1.stderr)
    rep1 = json.loads(r1.stdout)
    assert rep1["summary"]["killed"] > 0 and rep1["summary"]["survived"] == 0, rep1

    # Change ONLY the external header (no project file changes): checkpoint must invalidate!
    ext_h.write_text("#define CHECK_BOUND 0\n")
    r2 = run_cmd(cmd, cwd=proj, env=env)
    assert r2.returncode == 2, (r2.returncode, r2.stderr)
    rep2 = json.loads(r2.stdout)
    assert rep2["summary"]["survived"] > 0, rep2

    # Change ONLY CFLAGS (-DCHECK_BOUND=1 vs -DCHECK_BOUND=0) with header allowing override
    ext_h.write_text("#ifndef CHECK_BOUND\n#define CHECK_BOUND 1\n#endif\n")
    env["CFLAGS"] = f"-I{ext_dir} -DCHECK_BOUND=1"
    r3 = run_cmd(cmd, cwd=proj, env=env)
    assert r3.returncode == 0, (r3.returncode, r3.stderr)
    env["CFLAGS"] = f"-I{ext_dir} -DCHECK_BOUND=0"
    r4 = run_cmd(cmd, cwd=proj, env=env)
    assert r4.returncode == 2, (r4.returncode, r4.stderr)
    print("[audit] #5 checkpoint external header and CFLAGS invalidation verified.")


def test_6_os_object_extension(tmp: Path):
    proj = tmp / "t6_os"
    proj.mkdir()
    (proj / "lib.c").write_text("int f(int a) { return a < 3; }\n")
    (proj / "main.c").write_text("int f(int a);\nint main(void) { return f(2) == 1 && f(3) == 0 ? 0 : 1; }\n")
    r = run_cmd([
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
        "--build-cmd", "$CC -std=c11 -c lib.c -o lib.os && $CC -std=c11 main.c lib.os -o app",
        "--test-cmd", "./app", "lib.c",
    ], cwd=proj)
    assert r.returncode in (0, 2), (r.returncode, r.stderr)
    rep = json.loads(r.stdout)
    assert rep["evaluation"] == "complete" and rep["summary"]["mutants_total"] > 0 and rep["summary"]["killed"] > 0, rep
    print("[audit] #6 .os object content detection verified.")


def test_7_nested_decl_const_expr_stacked_case(tmp: Path):
    proj = tmp / "t7_ast"
    proj.mkdir()
    (proj / "lib.c").write_text(
        "int helper(int x) { return x; }\n"
        "int f(int a, int b) {\n"
        "  int r = 0;\n"
        "  if (a < 3) r += 1;\n"
        "  int helper(int x);\n"
        "  static int s = (1 < 2);\n"
        "  int arr[1 + (1 < 2)] = {0};\n"
        "  struct { unsigned bf : (1 < 2 ? 1 : 2); } st = {0};\n"
        "  switch (b) {\n"
        "    case 1:\n"
        "    case 2:\n"
        "      if (a > 10) r += 2;\n"
        "      break;\n"
        "    default: break;\n"
        "  }\n"
        "  return r + s + arr[0] + (int)st.bf + helper(0);\n"
        "}\n"
    )
    (proj / "main.c").write_text(
        "int f(int a, int b);\n"
        "int main(void) { return (f(2, 1) == 2 && f(11, 2) == 3 && f(3, 0) == 1) ? 0 : 1; }\n"
    )
    r = run_cmd([
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
        "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c",
    ], cwd=proj)
    assert r.returncode in (0, 2), (r.returncode, r.stderr)
    rep = json.loads(r.stdout)
    assert rep["evaluation"] == "complete", rep
    lines = {f["line"] for f in rep["findings"]}
    assert 4 in lines and 12 in lines, (lines, rep["findings"])
    print("[audit] #7 nested function decl, const-expr probes, and stacked case verified.")


def test_8_multiline_id_consistency(tmp: Path):
    proj = tmp / "t8_multiline"
    proj.mkdir()
    (proj / "lib.c").write_text(
        "int f(int a, int b) {\n"
        "  if (a\n"
        "      <\n"
        "      b) return 1;\n"
        "  return 0;\n"
        "}\n"
    )
    (proj / "main.c").write_text("int f(int a, int b);\nint main(void) { return f(1, 2) == 1 && f(2, 2) == 0 ? 0 : 1; }\n")
    rl = run_cmd([TMTC, "list", "--dir", str(proj), "--no-config", "--format", "json", "lib.c"], cwd=proj)
    assert rl.returncode == 0, rl.stderr
    list_json = json.loads(rl.stdout)
    list_ids = {f["id"] for f in list_json["findings"]}
    assert len(list_ids) > 0, list_json

    list_file = tmp / "t8_list.json"
    list_file.write_text(rl.stdout)

    ra = run_cmd([
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
        "--candidates-from", str(list_file),
        "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c",
    ], cwd=proj)
    assert ra.returncode in (0, 2), (ra.returncode, ra.stderr)
    ana_json = json.loads(ra.stdout)
    ana_ids = {f["id"] for f in ana_json["findings"]}
    assert list_ids == ana_ids, (list_ids, ana_ids)
    print("[audit] #8 multiline expression list/analyze/--candidates-from ID match verified.")


def test_9_symlink_source_header(tmp: Path):
    proj = tmp / "t9_symlink"
    (proj / "real").mkdir(parents=True)
    (proj / "linkdir").mkdir(parents=True)
    (proj / "real/hdr.h").write_text("#define MAGIC 99\n")
    (proj / "linkdir/hdr.h").write_text("#define MAGIC 3\n")
    (proj / "real/lib.c").write_text('#include "hdr.h"\nint f(int a) { return a < MAGIC; }\n')
    (proj / "linkdir/lib.c").symlink_to("../real/lib.c")
    (proj / "main.c").write_text("int f(int a);\nint main(void) { return f(2) == 1 && f(3) == 0 ? 0 : 1; }\n")
    r = run_cmd([
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
        "--build-cmd", "$CC -std=c11 -c linkdir/lib.c -o lib.o && $CC -std=c11 main.c lib.o -o app",
        "--test-cmd", "./app", "real/lib.c",
    ], cwd=proj)
    assert r.returncode in (0, 2), (r.returncode, r.stderr)
    rep = json.loads(r.stdout)
    assert rep["evaluation"] == "complete" and rep["summary"]["killed"] > 0, rep
    print("[audit] #9 symlink source header resolution verified.")


def test_should_fix_config_glob_minscore_html_atexit(tmp: Path):
    proj = tmp / "t10_misc"
    (proj / "src").mkdir(parents=True)
    (proj / "src/barfoo.c").write_text("int g(int x) { return x < 2; }\n")
    (proj / "src/foo.c").write_text("int h(int x) { return x < 2; }\n")
    (proj / "main.c").write_text("int main(void) { return 0; }\n")

    # Config typos rejected (exit 1)
    bad_tomls = [
        'network = "nonee"\n',
        'baseline_timeout = "abc"\n',
        'profile = "bogus"\n',
        'deterministic = "yes"\n',
        'jobs = "abc"\n',
    ]
    for idx, content in enumerate(bad_tomls):
        cfg = tmp / f"bad_{idx}.toml"
        cfg.write_text(content)
        r = run_cmd([TMTC, "list", "--dir", str(proj), "--config", str(cfg), "src/barfoo.c"], cwd=proj)
        assert r.returncode == 1, (content, r.returncode, r.stderr)

    # CLI invalid values rejected (exit 1)
    for bad_args in (
        ["--lines", "src/barfoo.c:abc"],
        ["--lines", "src/barfoo.c:0"],
        ["--lines", "src/barfoo.c:10-5"],
        ["--timeout", "-1"],
        ["--jobs", "0"],
    ):
        r = run_cmd([TMTC, "list", "--dir", str(proj), "--no-config"] + bad_args + ["src/barfoo.c"], cwd=proj)
        assert r.returncode == 1, (bad_args, r.returncode, r.stderr)

    # glob src/**/foo.c must NOT exclude src/barfoo.c
    r = run_cmd([
        TMTC, "list", "--dir", str(proj), "--no-config", "--format", "json",
        "--exclude", "src/**/foo.c", "src",
    ], cwd=proj)
    assert r.returncode == 0, r.stderr
    files = {f["file"] for f in json.loads(r.stdout)["findings"]}
    assert "src/barfoo.c" in files and "src/foo.c" not in files, files

    # --min-score 80 must fail (exit 2) when all mutants are unreached
    r = run_cmd([
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "json",
        "--min-score", "80",
        "--build-cmd", "$CC -std=c11 main.c src/barfoo.c -o app", "--test-cmd", "./app", "src/barfoo.c",
    ], cwd=proj)
    assert r.returncode == 2, (r.returncode, r.stderr, r.stdout)

    # Baseline-failed HTML report shows error message instead of empty normal report
    r = run_cmd([
        TMTC, "analyze", "--dir", str(proj), "--no-config", "--format", "html",
        "--build-cmd", "false", "--test-cmd", "./app", "src/barfoo.c",
    ], cwd=proj)
    assert r.returncode == 1, r.returncode
    assert "Baseline Failed" in r.stdout, r.stdout

    # Probe executed inside atexit handler must NOT turn all mutants into error
    atexit_proj = tmp / "t10_atexit"
    atexit_proj.mkdir()
    (atexit_proj / "lib.c").write_text("int f(int a) { return a < 3; }\n")
    (atexit_proj / "main.c").write_text(
        "#include <stdlib.h>\n"
        "int f(int a);\n"
        "static void on_exit_cb(void) { if (f(2) != 1) _Exit(1); }\n"
        "int main(void) { atexit(on_exit_cb); return f(3) == 0 ? 0 : 1; }\n"
    )
    r = run_cmd([
        TMTC, "analyze", "--dir", str(atexit_proj), "--no-config", "--format", "json",
        "--build-cmd", "$CC -std=c11 main.c lib.c -o app", "--test-cmd", "./app", "lib.c",
    ], cwd=atexit_proj)
    assert r.returncode in (0, 2), (r.returncode, r.stderr, r.stdout)
    rep = json.loads(r.stdout)
    assert rep["evaluation"] == "complete" and rep["summary"]["incomplete"] == 0, rep
    print("[audit] Should-Fix (config, glob, min-score, HTML, atexit probe) verified.")


def main():
    tmp = Path(tempfile.mkdtemp(prefix="tmtc-audit-"))
    try:
        test_1_baseline_protection(tmp)
        test_2_macos_network_none(tmp)
        test_3_wp_mmd_depfile(tmp)
        test_4_abs_path_makefile(tmp)
        test_5_checkpoint_ext_header_and_env(tmp)
        test_6_os_object_extension(tmp)
        test_7_nested_decl_const_expr_stacked_case(tmp)
        test_8_multiline_id_consistency(tmp)
        test_9_symlink_source_header(tmp)
        test_should_fix_config_glob_minscore_html_atexit(tmp)
        print("cli_audit_hardening: ALL PASSED")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
