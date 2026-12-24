#!/usr/bin/env python3
"""Refuses new C functions that carry no proof.

Every function defined in a C file below src/ is one of:

  proved     named in PAL_KERNELS or PAL_POLICY_KERNELS of verification/toolchain.lock and defined in the
             file scripts/verify-pal.sh proves them in (src/generated is F* output and is not looked at)
  excepted   listed in verification/unproved-c.tsv with why PAL cannot hold it and what checks it instead
  legacy     listed in verification/unproved-c-legacy.txt: it was there before this check

A function is known by its file and its name: a function of the same name in another file is another one.

The legacy list only shrinks. UNPROVED_LEGACY_SHA256 in verification/toolchain.lock is the digest of its
names, so that no name can be added or exchanged, and LEGACY_MAX below is how many it may hold at most, so
that a new digest cannot let it grow. Names exchanged together with their digest are found against the commit
the branch left main at (--base, or found by itself): each name must be in its list, or, when it had none,
name a function it had. A function that is gone, proved or excepted must leave the list:
--prune takes it out and writes the new digest, but only when the list is the recorded one.

A macro whose body defines a function is refused, also when a parameter or another macro gives the signature:
the functions it makes would be in no list. Lines continued by a backslash are joined first, as the compiler does.

Usage: check-proved-c.py [--prune] [--root DIR] [--base REV]
UNPROVED_BASE=required in the environment makes a missing base commit an error (CI, where the history is there).
"""
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys

LEGACY_MAX = 831
# The files the kernels are proved in: source_file and policy_file of scripts/verify-pal.sh
PROVED_IN = {"PAL_KERNELS": "src/runtime/tmt_c_rt_core.c", "PAL_POLICY_KERNELS": "src/c/tmt_gate_policy.h"}
LEGACY_FILE = "verification/unproved-c-legacy.txt"
SKIP = ("src/generated/", "src/runtime/pal.h")
SUFFIXES = {".c", ".h", ".inc", ".cc", ".cpp", ".cxx", ".hpp", ".hh"}
# Comments, literals and preprocessor lines hold no definition (in a text whose lines SPLICE has joined)
NOISE = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|^[ \t]*#(?:/\*.*?\*/|[^\n])*',
                   re.S | re.M)
CALL = re.compile(r"([A-Za-z_]\w*)\s*\(")
# Words that take parentheses in a declaration without being its name: attributes and the contracts of PAL
NOT_A_NAME = {"__attribute__", "__attribute", "__declspec", "_Alignas", "alignas", "_Static_assert", "static_assert",
              "__asm__", "__asm", "asm", "__typeof__", "typeof", "defined", "_requires", "_ensures", "_preserves",
              "_decreases", "_refine", "_inline_pulse", "_include_pulse"}


LITERALS = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+)(?:\([^)]*\))?([^\n]*)", re.M)
STATEMENTS = {"if", "for", "while", "switch"}  # do { if (x) { } } while (0) defines nothing
SPLICE = re.compile(r"\\[ \t]*\r?\n")  # joins two lines, also inside a word; compilers allow the blanks
# What may stand before a { with no parameter list: a type, or a statement in a macro
TYPE_OR_STATEMENT = re.compile(r"\b(?:struct|union|enum)(?:\s+\w+)?(?:\s*:[\w\s]+)?$|\b(?:do|else)$")


class Unreadable(Exception):
    """The definitions of a file cannot be told."""


def group_end(text, start):
    """The index past the parenthesis that closes the one at start."""
    depth = 0
    for i in range(start, len(text)):
        depth += (text[i] == "(") - (text[i] == ")")
        if depth == 0:
            return i + 1
    raise Unreadable("a parenthesis is not closed: " + " ".join(text[start:].split())[:80])


def defined_name(head):
    """The function that a { after this text defines, or None (a type, an initializer)."""
    names, at, flat = [], 0, ""
    for match in iter(lambda: CALL.search(head, at), None):
        flat += head[at:match.start()]
        end = group_end(head, match.end() - 1)
        if match[1] not in NOT_A_NAME:
            names.append((match[1], head[match.end():end - 1]))
        at = end
    flat += head[at:]
    if "=" in re.sub(r"\([^()]*\)", "", flat):
        return None  # static const int a[] = { ... }
    # int (*f(int a))(int): the name stands in the first parentheses
    returns_pointer = re.search(r"\(\s*\*+\s*(?:const\s+)?([A-Za-z_]\w*)\s*\(", head)
    if returns_pointer and (not names or names[0][0] in ("int", "void", "char", "long", "short", "unsigned", "double")
                            or head[:returns_pointer.start()].split()[-1:] == [names[0][0]]):
        return returns_pointer[1]
    # Macros after the parameters write a part of the contract (TMT_MERGED of tmt_c_rt_core.c)
    while len(names) > 1 and names[-1][0].isupper() and not names[0][0].isupper():
        names.pop()
    if len(names) > 1:
        raise Unreadable("cannot tell the function among " + ", ".join(name for name, _ in names))
    if names:
        return names[0][0]
    words = re.sub(r"\s*##\s*", "", flat).rstrip()
    # static int SIGNATURE { ... }: a macro, or a parameter of one, holds the name and the parameters
    if re.search(r"\w$", words) and "(" not in re.sub(r"\([^()]*\)", "", words) and not TYPE_OR_STATEMENT.search(words):
        raise Unreadable("cannot tell what this defines: " + " ".join(words.split())[-80:] + " {")
    return None


def functions(text):
    """The names of the functions a file defines, in order: a parameter list before a { at the top level,
    where the braces of extern "C" and of a namespace count as the top level."""
    text = SPLICE.sub("", text)
    text = NOISE.sub(lambda m: "".join(c if c == "\n" else " " for c in m[0]), text)
    open_braces, head, names = [], 0, []  # open_braces: whether each one leaves the top level
    for i, c in enumerate(text):
        if c == "{":
            if not any(open_braces):
                before = text[head:i]
                if re.search(r"(?:^|\s)(?:extern|namespace(?:\s+[\w:]+)?)\s*$", before):
                    open_braces.append(False)
                    head = i + 1
                    continue
                name = defined_name(before)
                if name:
                    names.append(name)
            open_braces.append(True)
        elif c == "}":
            if not open_braces:
                raise Unreadable("unbalanced braces (an #if with a brace in each branch?)")
            open_braces.pop()
            head = i + 1
        elif c == ";" and not any(open_braces):
            head = i + 1
    if open_braces:
        raise Unreadable("unbalanced braces (an #if with a brace in each branch?)")
    return names


def function_macros(text):
    """The macros whose body defines a function, or a part of one that this cannot tell."""
    text = LITERALS.sub(" ", SPLICE.sub("", text))
    found = []
    for match in DEFINE.finditer(text):
        body = match[2]
        if "{" not in body:
            continue
        try:
            names = [name for name in functions(body) if name not in STATEMENTS]
        except Unreadable:
            names = [match[1]]
        if names:
            found.append(match[1])
    return found


def digest(names):
    return hashlib.sha256("".join(f"{name}\n" for name in sorted(names)).encode()).hexdigest()


def git(root, *args):
    """What git prints, None when it fails"""
    try:
        res = subprocess.run(["git", "-C", str(root), *args], capture_output=True, text=True, encoding="utf-8")
    except OSError:
        return None
    return res.stdout if res.returncode == 0 else None


def base_commit(root):
    """Where the branch left main; on main itself, the commit before"""
    head = git(root, "rev-parse", "HEAD")
    for main_branch in ("origin/main", "main"):
        base = git(root, "merge-base", "HEAD", main_branch)
        if base:
            return base.strip() if base != head else (git(root, "rev-parse", "--verify", "--quiet", "HEAD^") or "").strip() or None
    return None


def not_in_base(root, base, legacy):
    """The names of the legacy list that the base commit does not vouch for"""
    listed = git(root, "ls-tree", "--name-only", base, "--", LEGACY_FILE)
    if listed is None:
        raise Unreadable(f"git cannot read the base commit {base}")
    if listed:
        text = git(root, "show", f"{base}:{LEGACY_FILE}")
        if text is None:
            raise Unreadable(f"git cannot show {LEGACY_FILE} of {base}")
        return legacy - {line for line in text.splitlines() if line and not line.startswith("#")}
    known = set()
    for path in sorted({name.rpartition(":")[0] for name in legacy}):
        text = git(root, "show", f"{base}:{path}")
        known |= {f"{path}:{name}" for name in functions(text)} if text is not None else set()
    return legacy - known


def check(root, prune=False, legacy_max=LEGACY_MAX, base=None):
    """(the errors, a summary)"""
    legacy_file, lock_file = root / "verification/unproved-c-legacy.txt", root / "verification/toolchain.lock"
    exceptions = root / "verification/unproved-c.tsv"
    lock, errors = lock_file.read_text(encoding="utf-8"), []
    kernels = set()
    for variable, path in PROVED_IN.items():
        listed = re.search(rf'^{variable}="([^"]*)"', lock, re.M)
        kernels |= {f"{path}:{name}" for name in (listed[1].split() if listed else [])}
    found = {}
    for path in sorted((root / "src").rglob("*")):
        rel = path.relative_to(root).as_posix()
        if path.suffix not in SUFFIXES or rel.startswith(SKIP):
            continue
        try:
            text = path.read_text(encoding="utf-8")
            errors += [f"{rel}: the macro {name} defines a function, which no list can name: write the function out"
                       for name in function_macros(text)]
            for name in functions(text):
                found[f"{rel}:{name}"] = found.get(f"{rel}:{name}", 0) + 1
        except Unreadable as e:
            errors.append(f"{rel}: {e}")
    errors += [f"{name} is listed as proved in {lock_file.name}, but not defined there" for name in sorted(kernels - set(found))]
    # The proof sees one branch of an #if
    errors += [f"{name} is proved, but defined {found[name]} times" for name in sorted(kernels) if found.get(name, 0) > 1]
    unproved = set(found) - kernels

    lines = legacy_file.read_text(encoding="utf-8").splitlines()
    legacy = {line for line in lines if line and not line.startswith("#")}
    recorded = re.search(r'^UNPROVED_LEGACY_SHA256="([0-9a-f]{64})"$', lock, re.M)
    if not recorded or recorded[1] != digest(legacy):
        errors.append(f"{legacy_file.name} is not the list recorded in {lock_file.name} (UNPROVED_LEGACY_SHA256): no name "
                      f"may be added to it; a new function needs a proof, or an entry in {exceptions.name}")
        prune = False
    if base:
        try:
            errors += [f"{name} is in {legacy_file.name}, but not in that of {base[:12]}, nor was it there before the list"
                       for name in sorted(not_in_base(root, base, legacy))]
        except Unreadable as e:
            errors.append(f"the base commit: {e}")
    if len(legacy) > legacy_max:
        errors.append(f"{legacy_file.name} holds {len(legacy)} functions; it had {legacy_max} and only shrinks")
        prune = False

    excepted = set()
    for number, line in enumerate(exceptions.read_text(encoding="utf-8").splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) != 3 or not all(f.strip() for f in fields):
            errors.append(f"{exceptions.name}:{number}: expected <file>:<function>, the reason and the check instead")
            continue
        if fields[0] in excepted:
            errors.append(f"{exceptions.name}:{number}: {fields[0]} is listed twice")
        excepted.add(fields[0])
    if prune:
        legacy = (legacy & unproved) - excepted
        head = [line for line in lines if line.startswith("#")]
        legacy_file.write_text("\n".join(head + sorted(legacy)) + "\n", encoding="utf-8")
        lock_file.write_text(lock.replace(recorded[0], f'UNPROVED_LEGACY_SHA256="{digest(legacy)}"'), encoding="utf-8")
    errors += [f"{name} has no proof: give it a PAL contract, or list it in {exceptions.name} with the reason"
               for name in sorted(unproved - legacy - excepted)]
    errors += [f"{name} is in a list but needs none: remove it (--prune for the legacy list)"
               for name in sorted((legacy | excepted) - unproved)]
    errors += [f"{name} is in both lists" for name in sorted(legacy & excepted)]
    return errors, f"{len(kernels)} proved, {len(excepted)} excepted, {len(legacy)} from before this check"


def main():
    args = sys.argv[1:]
    root = Path(args[args.index("--root") + 1]) if "--root" in args else Path(__file__).resolve().parents[1]
    base = args[args.index("--base") + 1] if "--base" in args else base_commit(root)
    if not base and os.environ.get("UNPROVED_BASE") == "required":
        sys.exit("check-proved-c: no base commit to compare the legacy list with (fetch main and the history)")
    errors, summary = check(root, "--prune" in args, base=base)
    summary += f", legacy list compared with {base[:12]}" if base else "; no base commit: the legacy list is not compared"
    if errors:
        sys.exit("\n".join(f"check-proved-c: {e}" for e in errors))
    print(f"check-proved-c: {summary}")


if __name__ == "__main__":
    main()
