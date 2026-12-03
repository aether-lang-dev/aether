#!/usr/bin/env python3
"""The sweep prune list is consistent with the tree (#2132).

`tests/ae_sweep_prune.txt` names the directories the bulk `.ae` sweep
skips; its contract is that each one is driven by its own `test_*.sh`.
The list is hand-maintained with no check in either direction, and both
directions went wrong: a self-contained test was pruned under that
premise and did not run for three weeks, while five server halves of
shell-driven tests were not pruned and cost the sweep 300 worker-seconds
each run, sleeping.

Three checks, from the repository root:

  * FAIL: a pruned directory under tests/ that exists and holds `.ae`
    files but has no `test_*.sh` — nothing runs those tests.
  * FAIL: a directory the sweep runs whose `test_*.sh` shows that one of
    its `.ae` files cannot be built alone: the script builds it with a C
    file it passes by `--extra`, an aether.toml beside it links
    `extra_sources`, or the script hands it to a function of its own that
    builds its first argument and fails when that build succeeds (an
    expected refusal). The bulk sweep compiles each `.ae` alone, so each
    such file is a compile error there (four directories of one batch were
    nine sweep failures, which this did not see).
  * WARN: a directory the sweep runs whose `.ae` has a `server.ae` or
    `client.ae` sibling, or sleeps for more than 10 s (unless the file
    carries a `sweep-ok:` comment saying why that sleep is not the sweep's
    wait) — a fixture the
    sweep runs standalone to completion.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SLEEP = re.compile(r'\bsleep\(\s*(\d+)\s*\)')
AE_NAME = re.compile(r'([A-Za-z0-9_][A-Za-z0-9_.-]*\.ae)\b')
FUNC_DEF = re.compile(r'^\s*([A-Za-z_][A-Za-z0-9_]*)\s*\(\)\s*\{')
BUILDS_ARG = re.compile(r'\b(build|check)\b[^\n]*"\$1"')
SUCCESS_FAILS = re.compile(r'"?\$\{?rc\}?"?\s*(-eq|=)\s*0\b')


def shell_commands(text):
    """The script's lines, comments dropped and `\\` continuations joined."""
    out, cur = [], ''
    for line in text.split('\n'):
        stripped = line.lstrip()
        if stripped.startswith('#'):
            continue
        if line.rstrip().endswith('\\'):
            cur += line.rstrip()[:-1] + ' '
            continue
        out.append(cur + line)
        cur = ''
    if cur:
        out.append(cur)
    return out


def standalone_blockers(script, local_ae, toml=''):
    """The `.ae` files of a directory (`local_ae`) that its driver `script`
    shows the bulk sweep cannot build alone, with why (#3931 batch): one it
    builds with a C file it passes by `--extra`, one an aether.toml beside it
    links with `extra_sources`, and one it hands to a function of its own
    that builds its first argument and fails the test when that build
    succeeds (a refusal the script expects). [(name, reason)], in order."""
    found = []

    def add(name, why):
        if name in local_ae and name not in [n for n, _ in found]:
            found.append((name, why))

    cmds = shell_commands(script)
    # Built only with a C file: every build of it passes one by --extra (a
    # file the script also builds without one builds alone too).
    with_extra, without = set(), set()
    for c in cmds:
        if not re.search(r'\bbuild\b', c):
            continue
        for m in AE_NAME.finditer(c):
            (with_extra if '--extra' in c else without).add(os.path.basename(m.group(1)))
    for name in sorted(with_extra - without):
        add(name, 'is built only with a C file passed by --extra')
    if re.search(r'^\s*extra_sources\s*=', toml, re.M):
        for m in re.finditer(r'^\s*path\s*=\s*"([^"]+\.ae)"', toml, re.M):
            add(os.path.basename(m.group(1)), "links aether.toml's extra_sources")
    # Functions that expect their argument's build to fail.
    refusers = set()
    i = 0
    while i < len(cmds):
        m = FUNC_DEF.match(cmds[i])
        if not m:
            i += 1
            continue
        body, depth, j = [], 0, i
        while j < len(cmds):
            depth += cmds[j].count('{') - cmds[j].count('}')
            body.append(cmds[j])
            j += 1
            if depth <= 0:
                break
        text = '\n'.join(body)
        if BUILDS_ARG.search(text) and SUCCESS_FAILS.search(text):
            refusers.add(m.group(1))
        i = j
    for c in cmds:
        words = c.split()
        if len(words) >= 2 and words[0] in refusers:
            add(os.path.basename(words[1].strip('"\'')), 'is expected to fail to build')
    return found


def unpruned_blockers(prunes):
    """Directories the sweep runs whose driver shows a file it cannot build
    alone: [(dir, name, reason)]."""
    out = []
    for sub in ('syntax', 'compiler', 'integration', 'regression'):
        for dirpath, _, names in os.walk(os.path.join(ROOT, 'tests', sub)):
            rel = os.path.relpath(dirpath, ROOT).replace(os.sep, '/') + '/'
            if any(pat in rel for pat in prunes):
                continue
            local_ae = [n for n in names if n.endswith('.ae')]
            scripts = [n for n in names if n.startswith('test_') and n.endswith('.sh')]
            if not local_ae or not scripts:
                continue
            toml = ''
            if 'aether.toml' in names:
                with open(os.path.join(dirpath, 'aether.toml'), encoding='utf-8', errors='replace') as f:
                    toml = f.read()
            for s in sorted(scripts):
                with open(os.path.join(dirpath, s), encoding='utf-8', errors='replace') as f:
                    for name, why in standalone_blockers(f.read(), local_ae, toml):
                        out.append((rel, name, why))
    return out


def prune_patterns():
    out = []
    with open(os.path.join(ROOT, 'tests', 'ae_sweep_prune.txt'), encoding='utf-8') as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith('#'):
                out.append(line)
    return out


def main():
    prunes = prune_patterns()
    failures = []
    warnings = []

    # Pruned directories must have a driver.
    for pat in prunes:
        if not pat.startswith('tests/'):
            continue  # fixture-path substrings such as /lib/ and /custom_lib_dir/
        d = os.path.join(ROOT, pat.strip('/'))
        if not os.path.isdir(d):
            continue
        names = os.listdir(d)
        if not any(n.endswith('.ae') for n in names):
            continue
        if not any(n.startswith('test_') and n.endswith('.sh') for n in names):
            failures.append("%s is pruned but has no test_*.sh: its tests never run" % pat)

    # Files the sweep would build alone that their driver shows cannot be.
    for rel, name, why in unpruned_blockers(prunes):
        failures.append("%s%s %s, and the bulk sweep builds it alone: add the line "
                        "`%s` to tests/ae_sweep_prune.txt, with a comment naming the "
                        "script that runs it" % (rel, name, why, rel))

    # Sweep-run fixtures that should be pruned.
    for sub in ('syntax', 'compiler', 'integration', 'regression'):
        for dirpath, _, names in os.walk(os.path.join(ROOT, 'tests', sub)):
            rel = os.path.relpath(dirpath, ROOT).replace(os.sep, '/') + '/'
            if any(pat in rel for pat in prunes):
                continue
            ae = [n for n in names if n.endswith('.ae')]
            if not ae:
                continue
            if 'server.ae' in names or 'client.ae' in names:
                warnings.append("%s runs in the sweep but holds a server.ae/client.ae half" % rel)
                continue
            for n in ae:
                with open(os.path.join(dirpath, n), encoding='utf-8', errors='replace') as f:
                    raw = f.read()
                # A long sleep the sweep does not actually wait for — a child
                # mode the parent times out, say — says so in a `sweep-ok:`
                # comment giving the measured runtime. The heuristic stays for
                # every file that does not make that claim.
                if 'sweep-ok:' in raw:
                    continue
                src = re.sub(r'//[^\n]*', '', raw)
                for m in SLEEP.finditer(src):
                    if int(m.group(1)) > 10000:
                        warnings.append("%s%s sleeps %s ms in the sweep" % (rel, n, m.group(1)))
                        break

    for w in warnings:
        print("  [WARN] " + w)
    if failures:
        print("sweep prune list: %d problem(s)" % len(failures))
        for f in failures:
            print("  " + f)
        return 1
    print("sweep prune list: every pruned directory has a driver, and every file the sweep "
          "builds can be built alone (%d warning(s))" % len(warnings))
    return 0


if __name__ == '__main__':
    sys.exit(main())
