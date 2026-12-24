#!/usr/bin/env python3
"""scripts/check-proved-c.py against small source trees: what it must accept and what it must refuse."""
import importlib.util
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
SPEC = importlib.util.spec_from_file_location("check_proved_c", Path(__file__).resolve().parents[1] / "scripts/check-proved-c.py")
lint = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(lint)


class Functions(unittest.TestCase):
    def test_names(self):
        for text, names in [
            ("int f(void) { return 0; }", ["f"]),
            ("static inline bool\ng(const char *a, int (*cb)(int))\n{ if (a) { } return cb(1); }", ["g"]),
            ('extern "C" {\nint f(void) { return 0; }\nint h(int);\n}\nint g(void) { return 1; }', ["f", "g"]),
            ('extern "C" int f(void) { return 0; }', ["f"]),
            ('#ifdef __cplusplus\nextern "C" {\n#endif\nint f(void) { return 0; }\n#ifdef __cplusplus\n}\n#endif\n', ["f"]),
            ("namespace a::b {\nint f() { return 0; }\n}", ["f"]),
            ("__attribute__((noinline)) int f(void) { return 0; }", ["f"]),
            ("int f(void) __attribute__((noinline)) { return 0; }", ["f"]),
            ('__attribute__((format(printf, 1, 2))) static void warn(const char *f, ...) { }', ["warn"]),
            ('__attribute__((visibility("default"), used)) void f(void) { }', ["f"]),
            ("static __attribute__((constructor(101))) void f(void) { }", ["f"]),
            ("int f(int a)\n  _requires(a > 0)\n  _ensures(return == (a + 1))\n{ return a + 1; }", ["f"]),
            ("void f(int *a)\n  FIELD(a, max(1, 2))\n  FLAG(b)\n{ }", ["f"]),
            ("int (*pick(int a))(int) { return 0; }", ["pick"]),
            ("struct a { int (*cb)(int); };\nenum b { X = (1) };\nstatic const int t[] = { 1, 2 };\nint f(void) { return 0; }", ["f"]),
            ("static const size_t t[] = { sizeof(int) };\nunion u { int a; };", []),
            ("/* int f(void) { */ int g(void) { return '{' + \"}{\"[0]; } // int h(void) {", ["g"]),
            ("#define M(a) \\\n  int a(void) { return 0; }\nint f(void) { return 0; }", ["f"]),
            ("int sp\\\nlit(void) { return 0; }\nint cr\\\r\nlf(void) { return 0; }", ["split", "crlf"]),
            ("#def\\\nine M {\nint f(void) { return 0; }", ["f"]),
            ("// a comment \\\nint no(void) {\nint f(void) { return 0; }", ["f"]),
            ("typedef struct { int a; } t;\ntypedef enum e { A } e;\nenum b : int { B };\n"
             "struct __attribute__((packed)) p { int a; };\nstatic const struct { int a; } x[] = { { 1 } };", []),
        ]:
            with self.subTest(text=text):
                self.assertEqual(lint.functions(text), names)

    def test_refuses_what_it_cannot_tell(self):
        for text in ["#if A\nint f(void) {\n#else\nint f(int a) {\n#endif\nreturn 0; }", "int f(int a { return 0; }", "DEFINE(a) name(int b) { }  int f(void) {",
                     "first(a) second(b) { }", "SIGNATURE { return 0; }", "static int SIGNATURE __attribute__((noinline)) { return 0; }"]:
            with self.subTest(text=text), self.assertRaises(lint.Unreadable):
                lint.functions(text)

    def test_macros_that_define_functions(self):
        for text, names in [
            ("#define MAKE(n) int n(void) { return 0; }", ["MAKE"]),
            ("#define MAKE(n, t) \\\n  static t n##_get(const t *p) \\\n  { \\\n    return *p; \\\n  }\nMAKE(a, int)\n", ["MAKE"]),
            ("  # define MAKE static int f(void) { /* } */ return '{'; }", ["MAKE"]),
            ("#define BEGIN(n) int n(void) {\n#define END }", ["BEGIN"]),
            ("#def\\\nine MAKE(n) int n(void) { return 0; }", ["MAKE"]),
            ("#\\\n  define MA\\\nKE(n) int n(vo\\\nid) \\\n{ return 0; }", ["MAKE"]),
            ("#define MAKE(n) \\\r\n  int n(void) \\\r\n  { return 0; }", ["MAKE"]),
            ("#define DEFINE(sig) static int sig { return 0; }", ["DEFINE"]),
            ("#define DEFINE(sig) sig { return 0; }", ["DEFINE"]),
            ("#define DEFINE(sig) \\\n  static int sig \\\n  { return 0; }", ["DEFINE"]),
            ("#define DEFINE(sig, ...) int helper; static int sig { __VA_ARGS__ }", ["DEFINE"]),
            ("#define DEFINE(...) static int __VA_ARGS__ { return 0; }", ["DEFINE"]),
            ("#define DEFINE(sig) static int sig __attribute__((noinline)) { return 0; }", ["DEFINE"]),
            ("#define DEFINE(sig) struct ret sig { return x; }", ["DEFINE"]),
            ("#define DEFINE(sig) static int pre_##sig { return 0; }", ["DEFINE"]),
            ("#define DEFINE(sig) static int (sig) { return 0; }", ["DEFINE"]),
            ("#define DEFINE SIGNATURE { return 0; }", ["DEFINE"]),
            ("#define TYPE(n) struct n { int a; }\n#define NAMED(n) typedef enum pre_ ## n { A } n", []),
            ("#define TABLE(n) static const int n[] = { 1 }", []),
            ("#define ELSE(a) else { a; }", []),
            ("#define LIT(t, x) (t){ x }", []),
            ("#define DO(a) do { if (a) { f(a); } } while (0)", []),
            ("#define IF(a) if (a) { f(a); }", []),
            ("#define VAL(a) ({ int x_ = (a); x_; })", []),
            ("#define INIT { 0, 1 }\n#define T (struct t){ 1 }\n#define NONE\nint f(void) { return 0; }", []),
            ("// #define MAKE(n) int n(void) { }\n/* \n#define MAKE(n) int n(void) { } */", []),
            ('#define S "int f(void) { }"', []),
        ]:
            with self.subTest(text=text):
                self.assertEqual(lint.function_macros(text), names)


class Lists(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.root = Path(self.dir.name)
        self.write("src/runtime/tmt_c_rt_core.c", "int core(void) { return 0; }\n")
        self.write("src/c/tmt_gate_policy.h", "static inline int policy(void) { return 0; }\n")
        self.write("src/c/a.c", "int old(void) { return 0; }\nint older(void) { return 0; }\nint except(void) { return 0; }\n")
        self.write("verification/unproved-c.tsv", "# comment\nsrc/c/a.c:except\ta reason\ta check\n")
        self.legacy(["src/c/a.c:old", "src/c/a.c:older"])

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def append(self, name, text):
        self.write(name, (self.root / name).read_text(encoding="utf-8") + text)

    def legacy(self, names, recorded=None):
        self.write("verification/unproved-c-legacy.txt", "# head\n" + "".join(f"{n}\n" for n in names))
        self.write("verification/toolchain.lock", 'PAL_KERNELS="core"\nPAL_POLICY_KERNELS="policy"\n'
                   f'UNPROVED_LEGACY_SHA256="{lint.digest(recorded or names)}"\n')

    def errors(self, prune=False, legacy_max=2, base=None):
        return "\n".join(lint.check(self.root, prune, legacy_max, base)[0])

    def commit(self):
        run = ["git", "-C", str(self.root), "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "commit.gpgsign=false"]
        if not (self.root / ".git").exists():
            subprocess.run([*run, "init", "-q", "-b", "main"], check=True)
        subprocess.run([*run, "add", "-A"], check=True)
        subprocess.run([*run, "commit", "-q", "-m", "x"], check=True)
        return subprocess.run([*run, "rev-parse", "HEAD"], check=True, capture_output=True, text=True).stdout.strip()

    def test_exchanged_names_and_their_digest_are_found_against_the_base(self):
        base = self.commit()
        self.assertEqual(self.errors(base=base), "")
        self.assertIsNone(lint.base_commit(self.root))  # the first commit of main has nothing before it
        self.write("src/c/a.c", "int old(void) { return 0; }\nint except(void) { return 0; }\n")
        self.write("src/c/b.c", "int fresh(void) { return 0; }")
        self.legacy(["src/c/a.c:old", "src/c/b.c:fresh"])
        self.assertEqual(self.errors(), "")  # alone, the list looks right
        self.assertIn("src/c/b.c:fresh is in unproved-c-legacy.txt, but not in that of", self.errors(base=base))
        self.commit()
        self.assertEqual(lint.base_commit(self.root), base)
        self.legacy(["src/c/a.c:old"])  # it may shrink
        self.assertNotIn("but not in that of", self.errors(base=base))
        self.assertIn("the base commit: git cannot read", self.errors(base="0" * 40))

    def test_a_base_without_a_list_vouches_for_its_functions(self):
        listed = self.root / "verification/unproved-c-legacy.txt"
        text = listed.read_text()
        listed.unlink()
        base = self.commit()
        listed.write_text(text)
        self.assertEqual(self.errors(base=base), "")
        self.write("src/c/b.c", "int fresh(void) { return 0; }")
        self.legacy(["src/c/a.c:old", "src/c/a.c:older", "src/c/b.c:fresh"])
        self.assertIn("src/c/b.c:fresh is in unproved-c-legacy.txt", self.errors(legacy_max=3, base=base))

    def test_a_macro_that_defines_a_function(self):
        self.append("src/c/a.c", "#define MAKE(n) int n(void) { return 0; }\nMAKE(hidden)\n")
        self.assertIn("src/c/a.c: the macro MAKE defines a function", self.errors())

    def test_a_macro_that_takes_the_signature(self):
        self.append("src/c/a.c", "#define DEF\\\nINE(sig) static int sig { return 0; }\nDEFINE(hidden(void))\n")
        self.assertIn("src/c/a.c: the macro DEFINE defines a function", self.errors())

    def test_accepts_a_complete_list(self):
        self.assertEqual(self.errors(), "")

    def test_refuses_a_new_function_wherever_it_is(self):
        for name, text in [("src/c/b.c", "int fresh(void) { return 0; }"), ("src/c/deep/er/b.c", "int fresh(void) { return 0; }"),
                           ("src/c/b.h", "static inline int fresh(void) { return 0; }"), ("src/c/b.inc", "int fresh(void) { return 0; }"),
                           ("src/c/b.cpp", 'extern "C" {\nint fresh(void) { return 0; }\n}'),
                           ("src/c/b.c", '__attribute__((visibility("default"))) int fresh(void) { return 0; }')]:
            with self.subTest(name=name, text=text):
                self.write(name, text)
                self.assertIn(f"{name}:fresh has no proof", self.errors())
                (self.root / name).unlink()

    def test_a_function_is_known_by_its_file(self):
        self.write("src/c/b.c", "int core(void) { return 0; }\nint policy(void) { return 0; }\nint old(void) { return 0; }\nint except(void) { return 0; }\n")
        errors = self.errors()
        for name in ("core", "policy", "old", "except"):
            self.assertIn(f"src/c/b.c:{name} has no proof", errors)

    def test_refuses_a_kernel_that_is_not_defined_or_defined_twice(self):
        self.write("src/c/tmt_gate_policy.h", "")
        self.assertIn("src/c/tmt_gate_policy.h:policy is listed as proved", self.errors())
        self.write("src/c/tmt_gate_policy.h", "#if A\nint policy(void) { return 0; }\n#else\nint policy(void) { return 1; }\n#endif\n")
        self.assertIn("src/c/tmt_gate_policy.h:policy is proved, but defined 2 times", self.errors())

    def test_the_legacy_list_takes_no_new_name(self):
        self.write("src/c/b.c", "int fresh(void) { return 0; }")
        kept = ["src/c/a.c:old", "src/c/a.c:older"]
        with self.subTest("added"):
            self.legacy(kept + ["src/c/b.c:fresh"], recorded=kept)
            self.assertIn("is not the list recorded", self.errors())
        with self.subTest("added with its digest"):
            self.legacy(kept + ["src/c/b.c:fresh"])
            self.assertIn("holds 3 functions; it had 2", self.errors())
        with self.subTest("exchanged"):
            self.write("src/c/a.c", "int old(void) { return 0; }\nint except(void) { return 0; }\n")
            self.legacy(["src/c/a.c:old", "src/c/b.c:fresh"], recorded=kept)
            self.assertIn("is not the list recorded", self.errors())
            before = (self.root / "verification/unproved-c-legacy.txt").read_text()
            self.assertIn("is not the list recorded", self.errors(prune=True))
            self.assertEqual((self.root / "verification/unproved-c-legacy.txt").read_text(), before)

    def test_prune_takes_out_what_is_gone(self):
        self.write("src/c/a.c", "int old(void) { return 0; }\nint except(void) { return 0; }\n")
        self.assertIn("src/c/a.c:older is in a list but needs none", self.errors())
        self.assertEqual(self.errors(prune=True), "")
        self.assertEqual((self.root / "verification/unproved-c-legacy.txt").read_text(), "# head\nsrc/c/a.c:old\n")
        self.assertEqual(self.errors(), "")

    def test_an_exception_needs_a_reason_and_a_check(self):
        for line in ("src/c/a.c:old\n", "src/c/a.c:old\ta reason\n", "src/c/a.c:old\t \ta check\n", "src/c/a.c:old a reason a check\n"):
            with self.subTest(line=line):
                self.write("verification/unproved-c.tsv", "src/c/a.c:except\ta reason\ta check\n" + line)
                self.assertIn("unproved-c.tsv:2: expected", self.errors())
        self.write("verification/unproved-c.tsv", "src/c/a.c:except\ta reason\ta check\n" * 2 + "src/c/a.c:gone\ta reason\ta check\n")
        self.assertRegex(self.errors(), re.compile("listed twice.*src/c/a.c:gone is in a list but needs none", re.S))


if __name__ == "__main__":
    unittest.main()
