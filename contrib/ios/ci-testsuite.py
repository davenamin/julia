#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license
"""Run Julia's test suite in the iOS simulator across sharded CI jobs.

.github/workflows/ios.yml builds the IOS_CODEGEN=0 simulator slice once, then
fans the suite out over several jobs that each restore that one build.  This
script is every step of that which is not plain shell:

  list       Ask the iOS driver (ios_runtests.jl, through the
             simulator-runtests.c harness) which tests the default selection
             expands to.  Done inside the simulator, so the answer is the one
             iOS computes: choosetests consults the network and the staged
             stdlib tree.
  partition  Split that list into shards, balanced on the durations of an
             earlier run when a durations file is given.
  run        Run one shard.  Every test set gets its own `simctl spawn`
             process: a crash, an `exit`, or a hang then costs that test set
             alone, and the process is discarded afterwards the way upstream's
             runner discards a worker.
  report     Merge every shard's results, account for each listed test, and
             write the job summary.

Nothing is skipped.  Every test the selection names ends with exactly one
status:

  pass      the test set ran and passed
  fail      the test set ran, and @test failures or errors were recorded
  error     the test file threw outside any @test (often: failed to load)
  missing   choosetests named a file that is not in the staged tree
  crash     the process ended without reporting a result (a signal, an
            `exit`, an abort), or reported a pass and then exited nonzero
  timeout   killed after the per-test time limit
  not-run   never started, because the shard's time budget ran out first
  lost      no result at all: the shard that owned it did not finish

Where a test did not pass, the places it failed are its failure sites: the
file and line of each @test that failed or errored, named as the repository
names the file (test/foo.jl, stdlib/<Pkg>/test/foo.jl, Compiler/test/foo.jl),
and `error`, `crash` or `timeout` for a test that ended that way.
testsuite-known-failures.tsv lists the sites known to fail in this port, and
why.  A job fails for a site that is not listed, and for any test that is
missing, not run or lost; a test failing only where listed is reported, with
its reason, without failing the job.  A listed site that a finished test got
past without failing is reported too, so that the list does not outlive its
failures.
"""

import argparse
import glob
import html
import json
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import threading
import time

# Written by ios_runtests.jl once per test set: name, status, seconds, then
# the pass/fail/error/broken counts.  Tab-separated, since test names hold `/`.
RESULT_RE = re.compile(
    r"^ios_runtests: result\t(?P<name>[^\t]+)\t(?P<status>[a-z]+)\t(?P<secs>[0-9.]+)"
    r"\t(?P<passes>\d+)\t(?P<fails>\d+)\t(?P<errors>\d+)\t(?P<broken>\d+)\s*$",
    re.M)

# Where to start an excerpt of a failing log: the first thing that says what
# went wrong, rather than the tail, which is mostly the summary table.
EXCERPT_START_RE = re.compile(
    r"Test Failed at|Error During Test at|Got exception outside of a @test|"
    r"^\S.*\s{2}ERROR\s{3}|^ERROR:|signal \(\d+\)|LoadError|InitError|"
    r"simulator-runtests: FAILED")

# A failed or errored @test, and where.
FAILURE_SITE_RE = re.compile(
    r"(Test Failed|Error During Test) at (\S+)|(Got exception outside of a @test)")

STATUSES = ("pass", "fail", "error", "missing", "crash", "timeout", "not-run", "lost")


def log(msg):
    print(msg, file=sys.stderr, flush=True)


def die(msg):
    print("::error::" + msg, flush=True)
    sys.exit(1)


def read_lines(path):
    with open(path) as f:
        return [l.strip() for l in f if l.strip() and not l.startswith("#")]


def span(seconds):
    return "%.0fs" % seconds if seconds < 120 else "%.0f min" % (seconds / 60)


def safe_name(test):
    return re.sub(r"[^A-Za-z0-9_.-]", "_", test)


def github_output(**kv):
    path = os.environ.get("GITHUB_OUTPUT")
    if not path:
        return
    with open(path, "a") as f:
        for k, v in kv.items():
            f.write("%s=%s\n" % (k, v))


def step_summary(markdown):
    path = os.environ.get("GITHUB_STEP_SUMMARY")
    if path:
        with open(path, "a") as f:
            f.write(markdown)
    else:
        print(markdown)


# ---------------------------------------------------------------------------
# The harness, as `simctl spawn` runs it.


def add_known_failures_arg(p):
    p.add_argument("--known-failures",
                   default=os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                        "testsuite-known-failures.tsv"),
                   help="TSV of test, failure site, kind, why (default: beside this script)")


def add_harness_args(p):
    p.add_argument("--udid", default=os.environ.get("SIM_UDID"),
                   help="booted simulator (default: $SIM_UDID)")
    p.add_argument("--harness", required=True,
                   help="simulator-runtests.c, built for the simulator")
    p.add_argument("--framework", required=True, help="path to Julia.framework")
    p.add_argument("--resources", required=True,
                   help="julia-runtime-resources, staged with IOS_STAGE_TESTS=1")
    p.add_argument("--depot-root", required=True,
                   help="directory under which each process gets its own writable depot")


def harness_cmd(a, depot, args):
    if not a.udid:
        die("no simulator: pass --udid or set SIM_UDID")
    return ["xcrun", "simctl", "spawn", a.udid, a.harness, a.framework,
            a.resources, depot, "ios", "interp"] + list(args)


# Where the simulated process finds system tools.  The simulator's own PATH
# names only directories inside the runtime root, which hold no `cat`, `tee`,
# `sh` or `curl`, and tests that run a system tool expect a Unix host's.  The
# process is an ordinary host process, so the host's tools run from it.  The
# simulator sets PATH over a SIMCTL_CHILD_PATH, so these go under another name
# and contrib/ios/ios_runtests.jl puts them in front of PATH.
HOST_PATH = "/usr/bin:/bin:/usr/sbin:/sbin"


def child_env(tmpdir=None):
    # With CI set, test/runtests.jl-style code writes result files next to the
    # test tree.  The workflow's other test steps drop it for the same reason.
    env = dict(os.environ)
    env.pop("CI", None)
    # `simctl spawn` passes SIMCTL_CHILD_<NAME> to the process as <NAME>.
    env["SIMCTL_CHILD_IOS_HOST_PATH"] = HOST_PATH
    if tmpdir:
        # The simulator's TMPDIR is under the device's data directory, which
        # is long enough that a Unix socket made by tempname() exceeds the
        # 104-byte sun_path and bind() fails with ENAMETOOLONG.  An app's tmp
        # on a device is shorter, so this is the simulator's quirk, not iOS's.
        env["SIMCTL_CHILD_TMPDIR"] = tmpdir
    return env


def simulator_pids(marker):
    """The simulator processes of one test: the test process itself and any
    julia it started, not the `simctl spawn` client.

    Simulator processes are ordinary host processes, so they show up in `ps`.
    The depot path is unique to one test process, so it singles that process
    out among the others a shard runs concurrently; the `simctl` client that
    launched it carries the same arguments and is stopped separately.  A julia
    the test started has the depot in its JULIA_DEPOT_PATH rather than its
    arguments, so the environment is searched too (`ps -E`, on macOS).
    """
    out = ""
    for flags in ("-axwwE", "-axww"):
        try:
            p = subprocess.run(["ps", flags, "-o", "pid=,command="], stdout=subprocess.PIPE,
                               stderr=subprocess.DEVNULL, text=True, check=False)
        except OSError:
            return
        if p.returncode == 0:
            out = p.stdout
            break
    me = os.getpid()
    pids = []
    for line in out.splitlines():
        pid, _, cmd = line.strip().partition(" ")
        if marker in cmd and "simctl" not in cmd and pid != str(me) and pid.isdigit():
            pids.append(int(pid))
    return pids


def signal_all(pids, sig):
    for pid in pids:
        try:
            os.kill(pid, sig)
        except OSError:
            pass


def kill_in_simulator(proc, marker, grace=30):
    """Stop a test that ran out of time, saying where it was.

    SIGQUIT first: julia answers it by printing the backtrace of the thread
    it stopped, which the test's log then holds, and exiting.  Whatever has
    not exited when the `simctl spawn` client does, or after `grace` seconds,
    is killed.
    """
    signal_all(simulator_pids(marker), signal.SIGQUIT)
    try:
        proc.wait(timeout=grace)
    except subprocess.TimeoutExpired:
        pass
    signal_all(simulator_pids(marker), signal.SIGKILL)


# ---------------------------------------------------------------------------
# list


def parse_help_list(text):
    """The names choosetests' `--help-list` prints under "Tests enabled to run:"."""
    tests, inside = [], False
    for line in text.splitlines():
        if line.startswith("Tests enabled to run:"):
            inside = True
            continue
        if inside:
            if line.startswith("  ") and line.strip():
                tests.append(line.strip())
            else:
                break
    return tests


def cmd_list(a):
    os.makedirs(a.depot_root, exist_ok=True)
    depot = os.path.join(a.depot_root, "list.depot")
    choices = ["--help-list"] + a.choices
    p = subprocess.run(harness_cmd(a, depot, choices), stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       env=child_env(), timeout=1800)
    text = p.stdout.decode("utf-8", "replace")
    sys.stdout.write(text)
    if p.returncode != 0:
        die("listing the test suite in the simulator exited %d" % p.returncode)
    tests = parse_help_list(text)
    if len(set(tests)) != len(tests):
        die("the selection names a test more than once")
    # A selection that silently shrank -- networking judged unavailable, a
    # stdlib tree that did not stage -- would otherwise pass as a smaller run.
    if len(tests) < a.min_tests:
        die("the selection has %d tests, fewer than the %d expected"
            % (len(tests), a.min_tests))
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, "w") as f:
        f.write("\n".join(tests) + "\n")
    log("listed %d tests into %s" % (len(tests), a.out))


# ---------------------------------------------------------------------------
# partition


def load_durations(path):
    durations = {}
    if path and os.path.isfile(path):
        for line in read_lines(path):
            fields = line.split("\t")
            try:
                durations[fields[0]] = float(fields[1])
            except (IndexError, ValueError):
                pass
    return durations


def cmd_partition(a):
    tests = read_lines(a.tests)
    durations = load_durations(a.durations)
    # A test with no recorded duration is assumed typical.  With no durations
    # at all every weight is equal, which deals the list out evenly by count.
    default = statistics.median(durations.values()) if durations else 1.0
    weight = {t: durations.get(t, default) for t in tests}

    # Longest processing time first: each test, heaviest first, goes to the
    # least loaded shard.  Ties resolve on list order, so this is stable.
    n = max(1, min(a.shards, len(tests)))
    loads = [0.0] * n
    shards = [[] for _ in range(n)]
    for t in sorted(tests, key=lambda t: (-weight[t], tests.index(t))):
        k = min(range(n), key=lambda k: (loads[k], k))
        shards[k].append(t)
        loads[k] += weight[t]

    os.makedirs(a.out_dir, exist_ok=True)
    for k, members in enumerate(shards, 1):
        with open(os.path.join(a.out_dir, "shard-%d.txt" % k), "w") as f:
            f.write("\n".join(members) + "\n")
        log("shard %d: %3d tests, expected %s" % (
            k, len(members),
            ("%.0f min" % (loads[k - 1] / 60)) if durations else "(no durations)"))
    ids = list(range(1, n + 1))
    github_output(shards=json.dumps(ids), shard_count=n)
    log("partitioned %d tests into %d shards%s" % (
        len(tests), n, " using %s" % a.durations if durations else ""))


# ---------------------------------------------------------------------------
# select


# Tests choosetests runs only when they are named, as `make test` leaves
# them out: its default selection, which `list` gives, does not have them
# (test/choosetests.jl, explicit_pkg and explicit_libgit2_online).
NAMED_ONLY_TESTS = ("Pkg", "LibGit2/online")


def cmd_select(a):
    """Narrow a listed and partitioned suite to what a run asked for: some
    tests, as one shard, or some of its shards.  A name picks the test of
    that name and those under it (LinearAlgebra, LinearAlgebra/matmul and
    the rest), or one of NAMED_ONLY_TESTS.  The seed stays the suite's."""
    tests = read_lines(os.path.join(a.from_dir, "tests.txt"))
    shard_files = {}
    for path in glob.glob(os.path.join(a.from_dir, "shard-*.txt")):
        shard_files[int(re.search(r"shard-(\d+)\.txt$", path)[1])] = read_lines(path)
    seed_path = os.path.join(a.from_dir, "seed")
    seed = open(seed_path).read() if os.path.isfile(seed_path) else None

    names = a.names.replace(",", " ").split()
    wanted = [int(k) for k in a.shards.replace(",", " ").split()]
    if names:
        picked, unknown = set(), []
        for n in names:
            n = n.strip("/")
            hit = [t for t in tests if t == n or t.startswith(n + "/")]
            if not hit and n in NAMED_ONLY_TESTS:
                hit = [n]
            if not hit:
                unknown.append(n)
            picked.update(hit)
        if unknown:
            die("not in the suite's list: %s" % " ".join(unknown))
        tests = [t for t in tests if t in picked] + \
                [t for t in NAMED_ONLY_TESTS if t in picked and t not in tests]
        shards = {1: tests}
    else:
        missing = [k for k in wanted if k not in shard_files]
        if missing:
            die("the suite has no shard %s (it has %s)" % (
                " ".join(map(str, missing)), " ".join(map(str, sorted(shard_files)))))
        shards = {k: shard_files[k] for k in (wanted or sorted(shard_files))}
        members = set(t for s in shards.values() for t in s)
        tests = [t for t in tests if t in members]
    if not tests:
        die("nothing selected")

    os.makedirs(a.out_dir, exist_ok=True)
    for path in glob.glob(os.path.join(a.out_dir, "shard-*.txt")):
        os.remove(path)
    for k, members in shards.items():
        with open(os.path.join(a.out_dir, "shard-%d.txt" % k), "w") as f:
            f.write("\n".join(members) + "\n")
    with open(os.path.join(a.out_dir, "tests.txt"), "w") as f:
        f.write("\n".join(tests) + "\n")
    if seed is not None:
        with open(os.path.join(a.out_dir, "seed"), "w") as f:
            f.write(seed)
    github_output(shards=json.dumps(sorted(shards)), shard_count=len(shards))
    log("selected %d tests in shard(s) %s" % (len(tests), " ".join(map(str, sorted(shards)))))


# ---------------------------------------------------------------------------
# run


SUMMARY_ROW_RE = re.compile(r"^\s*\S.*\|\s")


CLIPPED_ERROR_RE = re.compile(r"ERROR: .{0,300}")


def clip(line, width):
    """A line cut to about `width` characters, saying how many it lost.  The
    head and tail are kept, and so is any `ERROR: ...` in between: a child
    process shares the harness's output pipe, and what it prints can land in
    the middle of a long line the harness was still writing."""
    if len(line) <= width:
        return line
    tail = width // 4
    head = width - tail
    middle = line[head:len(line) - tail]
    errors = [m.group(0) for m in CLIPPED_ERROR_RE.finditer(middle)][:3]
    found = "".join(" [... %s ...]" % e for e in errors)
    return "%s [... %d characters cut ...]%s %s" % (
        line[:head], len(middle), found, line[len(line) - tail:])


def failure_sites(lines, most=80):
    """Each place a test failed or errored, with how often, in the order they
    first did: for an excerpt that had to be cut, whose head can be one site
    repeated (loading's CacheFlags loop runs 144 child processes) and whose
    other sites are then only in the shard's artifact."""
    counts = {}
    for line in lines:
        m = FAILURE_SITE_RE.search(line)
        if m:
            site = "%s at %s" % (m[1], m[2]) if m[1] else m[3]
            counts[site] = counts.get(site, 0) + 1
    if not counts:
        return []
    out = ["Where tests failed or errored (%d places; the excerpt below is cut):"
           % len(counts)]
    out += ["  %5dx %s" % (n, site) for site, n in list(counts.items())[:most]]
    if len(counts) > most:
        out.append("  [... %d more places ...]" % (len(counts) - most))
    return out + [""]


def site_of(path):
    """A failed @test's `file:line`, with the file named as the repository
    names it, whichever tree or temporary directory it ran from."""
    p = re.sub(r"^.*?/julia-runtime-resources/", "", path)
    p = re.sub(r"^share/julia/stdlib/v\d+\.\d+/", "stdlib/", p)
    p = re.sub(r"^share/julia/", "", p)
    p = re.sub(r"^.*?/ios-tests/[^/]+/", "<tmp>/", p)
    return re.sub(r"\bjl_[A-Za-z0-9]{6}\b", "jl_XXXXXX", p)


# Where an exception outside any @test came from: a frame of its stack, and the
# expression of a file whose include it stopped, which a LoadError names.
FRAME_RE = re.compile(r"^\s+@ \S+ (\S+:\d+)", re.M)
DRIVER_SITE_RE = re.compile(r"^test/ios_runtests\.jl:\d+$")
TEST_TREE_RE = re.compile(r"^(test/|Compiler/test/|Compiler/extras/|stdlib/[^/]+/test/|<tmp>/)")
LOAD_ERROR_AT_RE = re.compile(r"in expression starting at (\S+:\d+)")

# Statuses that are a site of their own, and those no list can excuse.
STATUS_SITES = ("error", "crash", "timeout")
NEVER_KNOWN = ("missing", "not-run", "lost")


def sites_of(text, status):
    """The failure sites of one test's log, in order: each @test that failed
    or errored, and the status itself for one that errored outside any
    @test, crashed or timed out.  A failure with no site in its log is
    `unlocated`, which a list can name like any other."""
    if status == "pass" or status in NEVER_KNOWN:
        return []
    found = [m for m in FAILURE_SITE_RE.finditer(text) if m[2]]
    sites = set()
    for i, m in enumerate(found):
        site = site_of(m[2])
        rest = text[m.end():found[i + 1].start() if i + 1 < len(found) else len(text)]
        if rest.lstrip().startswith("Got exception outside of a @test"):
            # The site is a whole testset, so say where in it: the expression
            # of the test file that stopped, for the driver's testset around
            # the whole file, and the innermost frame of the stack that is in
            # the tests.
            if DRIVER_SITE_RE.match(site):
                where = LOAD_ERROR_AT_RE.search(rest)
                site = site_of(where[1]) if where else site
            frame = next((f for f in (site_of(f[1]) for f in FRAME_RE.finditer(rest))
                          if TEST_TREE_RE.match(f) and not DRIVER_SITE_RE.match(f)), None)
            site += " (outside @test%s)" % (", from " + frame if frame and frame != site else "")
        sites.add(site)
    sites = sorted(sites)
    if status in STATUS_SITES:
        sites.append(status)
    elif not sites:
        sites.append("unlocated")
    return sites


# Why a site is known to fail.  Each says what would have to change for the
# test to pass, so that the list can be read for what the port lacks.
KNOWN_KINDS = {
    "codegen": "needs native code generation (LLVM IR, native code, codegen-only intrinsics)",
    "interpreter": "a difference that interpreting rather than compiling makes",
    "pkgimages": "needs package images (native code in caches), which need codegen",
    "not-shipped": "a library or executable iOS has no build of",
    "ios": "iOS itself: its packaging, file system or process rules",
    "simulator": "the simulator's process environment, which a device does not have",
    "slow": "outlives the time limit interpreted, though it does not hang",
    "upstream": "fails the same way in stock Julia",
}


def load_known(path):
    """{test: {site: (kind, why)}} from testsuite-known-failures.tsv."""
    known = {}
    if not path or not os.path.exists(path):
        return known
    with open(path) as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if not line.strip() or line.startswith("#"):
                continue
            parts = line.split("\t")
            where = "%s:%d" % (path, n)
            if len(parts) != 4 or not all(p.strip() for p in parts):
                die("%s: want test, site, kind and why, tab-separated" % where)
            test, site, kind, why = parts
            if kind not in KNOWN_KINDS:
                die("%s: kind %r is not one of %s" % (where, kind, ", ".join(KNOWN_KINDS)))
            if site in NEVER_KNOWN:
                die("%s: a test that is %s is never a known failure" % (where, site))
            if site in known.get(test, {}):
                die("%s: %s at %s is listed twice" % (where, test, site))
            known.setdefault(test, {})[site] = (kind, why)
    return known


def judge(r, known):
    """(new, cleared) for one result: the sites where it failed that the list
    does not name, and the listed sites it ran past without failing.  Only a
    test that ran to its end (passed or failed) clears a site: one that
    stopped early may not have reached it."""
    listed = known.get(r["test"], {})
    if r["status"] in NEVER_KNOWN:
        return [r["status"]], []
    sites = r.get("sites")
    if sites is None:  # a result from before sites were recorded
        sites = [] if r["status"] == "pass" else ["unlocated"]
    new = [s for s in sites if s not in listed]
    cleared = []
    if r["status"] in ("pass", "fail"):
        cleared = [s for s in listed if s not in sites]
    return new, cleared


FAILURE_HEAD_RE = re.compile(r"(Test Failed|Error During Test) at \S+")
# How julia begins the backtrace it prints for a fatal signal (signal (11):
# Segmentation fault) and for SIGQUIT, which also names its pid ([4620] signal
# 3: Quit).
SIGNAL_RE = re.compile(r"^(\[\d+\] signal \d+|signal \(\d+\)): ")


def failure_heads(lines, each=8, most=40, width=300):
    """The first lines of each different failure, for an excerpt that has to
    be cut: what failed and how, for those past the cut too.  Failures whose
    first lines are the same (a loop's) are shown once; one site can fail in
    different ways (three errors outside @test at precompile_utils.jl:6), so
    the site alone does not make two the same."""
    blocks, seen = [], set()
    for i, line in enumerate(lines):
        if not FAILURE_HEAD_RE.search(line):
            continue
        block = [line]
        for b in lines[i + 1:i + each]:
            if not b.strip() or FAILURE_HEAD_RE.search(b):
                break
            block.append(b)
        key = "\n".join(block[:3])
        if key not in seen:
            seen.add(key)
            blocks.append([clip(b, width) for b in block])
    if not blocks:
        return []
    out = ["The first lines of each failure (%d different):" % len(blocks)]
    for block in blocks[:most]:
        out += block
    if len(blocks) > most:
        out.append("  [... %d more ...]" % (len(blocks) - most))
    return out + [""]


def excerpt(text, limit=400, tail=12, width=3000, budget=60000):
    """The failing log from its first error on, without the Test Summary
    table's per-testset rows, which are most of its length and say nothing
    the result counts do not.  Long, because the job log is the one copy that
    can be read without downloading the shard's artifact.  Lines are cut to
    `width` characters: an `Evaluated:` line can hold a whole printed value
    (Profile's prints a profile of 25,000), and a few such lines would
    otherwise fill the excerpt's `budget` before the failures after them.

    One that has to be cut keeps, besides its head, where each failure was
    and how each began, and its end: from the backtrace julia printed when it
    was stopped, if it was, so a test that ran out of time says where."""
    lines = [clip(l, width) for l in text.splitlines()]
    start = next((i for i, l in enumerate(lines) if EXCERPT_START_RE.search(l)),
                 max(0, len(lines) - limit))
    kept, in_summary = [], False
    for line in lines[start:]:
        if line.startswith("Test Summary:"):
            in_summary = True
            kept.append(line)
            continue
        if in_summary and SUMMARY_ROW_RE.match(line):
            continue
        in_summary = False
        kept.append(line)
    if len(kept) <= limit:
        return "\n".join(kept)[:budget]
    sig = next((i for i in range(len(kept) - 1, -1, -1) if SIGNAL_RE.match(kept[i])), None)
    if sig is not None and len(kept) - sig <= 150:
        tail = max(tail, len(kept) - sig)
    front = failure_sites(kept) + failure_heads(kept)
    end = kept[-tail:]
    # The head of the log gets what the rest leaves of the budget.
    room = budget - sum(len(l) + 1 for l in front + end) - 200
    head = []
    for line in kept[:max(0, len(kept) - tail)]:
        if len(head) >= limit or room < len(line) + 1:
            break
        head.append(line)
        room -= len(line) + 1
    cut = len(kept) - tail - len(head)
    return "\n".join(front + head
                     + ["  [... %d more lines; full log in the shard's artifact ...]" % cut]
                     + end)[:budget]


def classify(test, text, rc, timed_out, timeout):
    """Status, detail and counts for one finished process."""
    counts = dict(passes=0, fails=0, errors=0, broken=0)
    m = None
    for found in RESULT_RE.finditer(text):
        if found["name"] == test:
            m = found
    if m:
        counts = {k: int(m[k]) for k in counts}
    if timed_out:
        return "timeout", "killed after " + span(timeout), counts
    if m is None:
        if re.search(r"^ios_runtests: 0 test set\(s\)", text, re.M):
            return "crash", "the driver selected nothing for this name", counts
        sig = re.search(r"signal \((\d+)\): ([^\n]*)", text)
        why = ("%s (signal %s)" % (sig[2].strip(), sig[1])) if sig else "exit status %d" % rc
        return "crash", "no result reported: " + why, counts
    status = m["status"]
    if status == "pass":
        if rc != 0:
            return "crash", "passed, then exited with status %d" % rc, counts
        return "pass", "", counts
    if status == "fail":
        return "fail", "%(fails)d failed, %(errors)d errored, %(broken)d broken, %(passes)d passed" % counts, counts
    if status == "error":
        # The driver prints the exception on the line after its ERROR line.
        lines = text.splitlines()
        first = ""
        for i, line in enumerate(lines):
            if re.match(r"^\S.*\s{2}ERROR\s", line):
                first = next((l.strip() for l in lines[i + 1:] if l.strip()), "")
                break
        return "error", (first or "the test file threw outside any @test")[:200], counts
    if status == "missing":
        return "missing", "test file not found in the staged tree", counts
    return "crash", "unrecognised result status %r" % status, counts


def run_one(a, test, timeout, logdir):
    safe = safe_name(test)
    depot = os.path.join(a.depot_root, safe + ".depot")
    shutil.rmtree(depot, ignore_errors=True)
    tmpdir = os.path.join(a.tmp_root, safe)
    shutil.rmtree(tmpdir, ignore_errors=True)
    os.makedirs(tmpdir)
    log_path = os.path.join(logdir, safe + ".log")
    args = (["--seed=%s" % a.seed] if a.seed else []) + [test]
    cmd = harness_cmd(a, depot, args)
    env = child_env(tmpdir)
    if test in NAMED_ONLY_TESTS:
        # These are the suites that use the network, and they expect Pkg to
        # use it too, as stock julia's does.  julia_ios_init sets Pkg offline
        # unless told otherwise (an app's default, see APPSTORE.md), and
        # offline, Pkg installs no registry, so nearly all of Pkg's tests
        # failed to find a package.  A development build opts out the same way.
        env["SIMCTL_CHILD_JULIA_PKG_OFFLINE"] = "false"
        # Pkg's tests send Pkg's own output to devnull unless given a folder
        # for it, where they write Pkg.log.
        verbose = os.path.join(logdir, safe + ".output")
        os.makedirs(verbose, exist_ok=True)
        env["SIMCTL_CHILD_JULIA_TEST_VERBOSE_LOGS_DIR"] = verbose
    t0 = time.monotonic()
    timed_out = False
    with open(log_path, "wb") as out:
        out.write(("$ " + " ".join(cmd) + "\n").encode())
        out.flush()
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=out,
                                stderr=subprocess.STDOUT, env=env)
        try:
            rc = proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            kill_in_simulator(proc, depot)
            proc.terminate()
            try:
                rc = proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                proc.kill()
                rc = proc.wait()
    elapsed = time.monotonic() - t0
    shutil.rmtree(depot, ignore_errors=True)
    shutil.rmtree(tmpdir, ignore_errors=True)
    with open(log_path, "rb") as f:
        text = f.read().decode("utf-8", "replace")
    status, detail, counts = classify(test, text, rc, timed_out, timeout)
    r = dict(test=test, status=status, detail=detail, seconds=round(elapsed, 1),
             rc=rc, shard=a.shard, log=os.path.basename(log_path),
             sites=sites_of(text, status), **counts)
    if status != "pass":
        r["excerpt"] = excerpt(text)
    return r


def cmd_run(a):
    tests = read_lines(a.shard_file)
    os.makedirs(a.out_dir, exist_ok=True)
    logdir = os.path.join(a.out_dir, "logs")
    os.makedirs(logdir, exist_ok=True)
    os.makedirs(a.depot_root, exist_ok=True)
    results_path = os.path.join(a.out_dir, "results.jsonl")
    open(results_path, "w").close()
    known = load_known(a.known_failures)

    start = time.monotonic()
    deadline = start + a.budget_minutes * 60
    per_test = a.timeout_minutes * 60
    limits = {}
    for spec in a.timeout_for:
        test, sep, minutes = spec.rpartition("=")
        try:
            limits[test] = float(minutes) * 60
        except ValueError:
            sep = ""
        if not sep or not test:
            die("--timeout-for %r: want TEST=MINUTES" % spec)
    min_start = 5 * 60
    queue = list(tests)
    results = []
    lock = threading.Lock()

    log("shard %s: %d tests, %d at a time, %s per test, %s budget, seed %s"
        % (a.shard, len(tests), a.jobs, span(per_test), span(a.budget_minutes * 60),
           a.seed or "random"))
    for test in sorted(set(limits) & set(tests)):
        log("shard %s: %s gets %s" % (a.shard, test, span(limits[test])))

    def record(r):
        with lock:
            results.append(r)
            with open(results_path, "a") as f:
                f.write(json.dumps(r) + "\n")
            n = len(results)
            new, cleared = judge(r, known)
            # KNOWN: did not pass, but failed only where the list says it does.
            shown = "KNOWN" if r["status"] != "pass" and not new else r["status"].upper()
            line = "[%3d/%d] %-7s %8.1fs  %s" % (n, len(tests), shown, r["seconds"], r["test"])
            if r["status"] == "pass":
                print(line + "  (%d passed)" % r["passes"], flush=True)
            elif not r.get("excerpt"):
                print(line + "  -- " + r["detail"], flush=True)
            else:
                print("::group::" + line + "  -- " + r["detail"], flush=True)
                print(r["excerpt"], flush=True)
                print("::endgroup::", flush=True)
            sites = r.get("sites") or []
            if sites:
                print("    failure sites (%d, %d not listed as known): %s"
                      % (len(sites), len(new), ", ".join(
                          s + ("" if s in known.get(r["test"], {}) else " [new]") for s in sites)),
                      flush=True)
            if cleared:
                print("    listed as known but did not fail: " + ", ".join(cleared), flush=True)

    def worker():
        while True:
            with lock:
                if not queue:
                    return
                test = queue.pop(0)
            remaining = deadline - time.monotonic()
            if remaining < min_start:
                record(dict(test=test, status="not-run", shard=a.shard, seconds=0.0, rc=None,
                            passes=0, fails=0, errors=0, broken=0,
                            detail="the shard's %s time budget ran out first"
                                   % span(a.budget_minutes * 60)))
                continue
            try:
                r = run_one(a, test, min(limits.get(test, per_test), remaining), logdir)
            except Exception as e:  # a harness bug must still leave a result
                r = dict(test=test, status="crash", shard=a.shard, seconds=0.0, rc=None,
                         passes=0, fails=0, errors=0, broken=0,
                         detail="ci-testsuite.py could not run it: %r" % e)
            record(r)

    threads = [threading.Thread(target=worker, daemon=True) for _ in range(max(1, a.jobs))]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    wall = time.monotonic() - start
    with open(os.path.join(a.out_dir, "meta.json"), "w") as f:
        json.dump(dict(shard=a.shard, tests=len(tests), jobs=a.jobs, seed=a.seed,
                       wall_seconds=round(wall, 1)), f)

    bad = [r for r in results if r["status"] != "pass"]
    judged = {r["test"]: judge(r, known) for r in results}
    unexpected = [r for r in bad if judged[r["test"]][0]]
    by = {s: sum(r["status"] == s for r in results) for s in STATUSES}
    log("shard %s: %s in %s; %d not passing where not known to fail" % (
        a.shard, ", ".join("%d %s" % (v, k) for k, v in by.items() if v), span(wall),
        len(unexpected)))
    for r in bad:
        new = judged[r["test"]][0]
        if new:
            print("::error title=iOS test %s (%s)::%s; failed where not known to: %s"
                  % (r["test"], r["status"], r["detail"], ", ".join(new)), flush=True)
    for r in results:
        cleared = judged[r["test"]][1]
        if cleared:
            print("::warning title=iOS test %s::listed as failing at %s, but did not"
                  % (r["test"], ", ".join(cleared)), flush=True)
    md = ["### Shard %s: %d/%d passed in %s; %d failed where not known to\n\n"
          % (a.shard, by["pass"], len(tests), span(wall), len(unexpected))]
    if bad:
        md.append("| test | status | known | time | detail |\n|---|---|---|---:|---|\n")
        for r in sorted(bad, key=lambda r: r["test"]):
            md.append("| `%s` | %s | %s | %s | %s |\n" % (
                r["test"], r["status"], "no" if judged[r["test"]][0] else "yes",
                span(r["seconds"]), md_cell(r["detail"])))
    step_summary("".join(md) + "\n")
    sys.exit(1 if unexpected else 0)


# ---------------------------------------------------------------------------
# report


def md_cell(s):
    return html.escape(s or "").replace("|", "\\|").replace("\n", " ")


def cmd_report(a):
    expected = read_lines(a.tests)
    owner = {}
    for path in glob.glob(os.path.join(a.list_dir, "shard-*.txt")):
        k = re.search(r"shard-(\d+)\.txt$", path)[1]
        for t in read_lines(path):
            owner[t] = k

    results, metas = {}, []
    for path in glob.glob(os.path.join(a.results_dir, "**", "results.jsonl"), recursive=True):
        with open(path) as f:
            for line in f:
                if line.strip():
                    r = json.loads(line)
                    results[r["test"]] = r
    for path in glob.glob(os.path.join(a.results_dir, "**", "meta.json"), recursive=True):
        with open(path) as f:
            metas.append(json.load(f))

    for t in expected:
        if t not in results:
            results[t] = dict(test=t, status="lost", shard=owner.get(t, "?"), seconds=0.0,
                              passes=0, fails=0, errors=0, broken=0,
                              detail="no result: shard %s did not finish" % owner.get(t, "?"))
    unexpected = sorted(set(results) - set(expected))

    rows = [results[t] for t in expected]
    by = {s: sum(r["status"] == s for r in rows) for s in STATUSES}
    bad = [r for r in rows if r["status"] != "pass"]
    seeds = sorted({str(m.get("seed")) for m in metas if m.get("seed")})
    total_tests = sum(r.get("passes", 0) for r in rows)
    known = load_known(a.known_failures)
    judged = {r["test"]: judge(r, known) for r in rows}
    unexpected = [r for r in bad if judged[r["test"]][0]]
    as_known = [r for r in bad if not judged[r["test"]][0]]
    cleared = [(r["test"], s) for r in rows for s in judged[r["test"]][1]]
    unselected = sorted(set(known) - set(expected))

    md = ["## %s\n\n" % a.title,
          "%d of %d test sets passed (%d individual `@test`s passed in those that reported)."
          % (by["pass"], len(expected), total_tests),
          "  Seed: `%s`.\n\n" % (", ".join(seeds) or "random"),
          "**%d failed where not known to**; %d failed only where "
          "`contrib/ios/testsuite-known-failures.tsv` says they do.\n\n"
          % (len(unexpected), len(as_known)),
          "| status | test sets |\n|---|---:|\n"]
    md += ["| %s | %d |\n" % (s, n) for s, n in by.items() if n]
    md.append("\n")
    if metas:
        md.append("<details><summary>Shards</summary>\n\n| shard | tests | wall |\n|---|---:|---:|\n")
        for m in sorted(metas, key=lambda m: int(m["shard"])):
            md.append("| %s | %d | %s |\n" % (m["shard"], m["tests"], span(m["wall_seconds"])))
        md.append("\n</details>\n\n")
    if unexpected:
        md.append("### Failed where not known to (%d)\n\n| test | status | shard | time | "
                  "new failure sites | detail |\n|---|---|---:|---:|---|---|\n" % len(unexpected))
        for r in sorted(unexpected, key=lambda r: (STATUSES.index(r["status"]), r["test"])):
            new = judged[r["test"]][0]
            md.append("| `%s` | %s | %s | %s | %s | %s |\n" % (
                r["test"], r["status"], r.get("shard", "?"), span(r.get("seconds", 0)),
                md_cell(", ".join(new[:6]) + (" and %d more" % (len(new) - 6) if len(new) > 6 else "")),
                md_cell(r.get("detail", ""))))
        md.append("\n")
    if cleared:
        md.append("### Listed as known failures, but did not fail (%d)\n\n"
                  "Take these out of the list if they keep passing.\n\n"
                  "| test | site | kind |\n|---|---|---|\n" % len(cleared))
        md += ["| `%s` | `%s` | %s |\n" % (t, s, known[t][s][0]) for t, s in cleared]
        md.append("\n")
    if as_known:
        md.append("<details><summary>Failed only where known to (%d)</summary>\n\n"
                  "| test | status | sites | kinds | detail |\n|---|---|---:|---|---|\n" % len(as_known))
        for r in sorted(as_known, key=lambda r: r["test"]):
            kinds = sorted({known[r["test"]][s][0] for s in r.get("sites", [])})
            md.append("| `%s` | %s | %d | %s | %s |\n" % (
                r["test"], r["status"], len(r.get("sites", [])), ", ".join(kinds),
                md_cell(r.get("detail", ""))))
        md.append("\n</details>\n\n")
    if unselected:
        md.append("Listed as known failures but not in this selection: %s\n\n"
                  % ", ".join("`%s`" % t for t in unselected))
    if bad:
        md.append("### Excerpts\n\n")
        # A step summary is capped at 1 MiB; the shard logs hold the long form.
        room = 800000 - sum(map(len, md))
        for r in sorted(bad, key=lambda r: (not judged[r["test"]][0], r["test"])):
            if r.get("excerpt"):
                text = r["excerpt"]
                if len(text) > 4000:
                    text = text[:4000] + "\n[... the rest is in shard %s's log ...]" % r.get("shard", "?")
                entry = ("<details><summary><code>%s</code> — %s%s</summary>\n\n<pre>%s</pre>\n</details>\n\n"
                         % (html.escape(r["test"]), r["status"],
                            "" if judged[r["test"]][0] else " (known)", html.escape(text)))
                if len(entry) > room:
                    md.append("Further excerpts omitted for space; see the shard logs.\n\n")
                    break
                room -= len(entry)
                md.append(entry)
    if unexpected:
        md.append("Results for tests not in the selection: %s\n\n"
                  % ", ".join("`%s`" % t for t in unexpected))
    slow = sorted((r for r in rows if r.get("seconds")), key=lambda r: -r["seconds"])[:15]
    if slow:
        md.append("<details><summary>Slowest</summary>\n\n| test | status | time |\n|---|---|---:|\n")
        md += ["| `%s` | %s | %s |\n" % (r["test"], r["status"], span(r["seconds"])) for r in slow]
        md.append("\n</details>\n")
    step_summary("".join(md))

    if a.durations_out:
        # Feeds `partition --durations` on a later run.  A timeout's duration
        # is a lower bound, which is still the right weight to balance on.
        with open(a.durations_out, "w") as f:
            f.write("# test\tseconds\tstatus (from a CI run of ios.yml)\n")
            for r in rows:
                if r["status"] not in ("not-run", "lost"):
                    f.write("%s\t%.1f\t%s\n" % (r["test"], r["seconds"], r["status"]))

    for r in unexpected:
        print("::error title=iOS test %s (%s)::%s; failed where not known to: %s"
              % (r["test"], r["status"], r.get("detail", ""), ", ".join(judged[r["test"]][0])))
    for t, site in cleared:
        print("::warning title=iOS test %s::listed as failing at %s, but did not" % (t, site))
    # In the list's own form, for review before any of it goes into the list.
    rows_new = [(r["test"], s) for r in unexpected for s in judged[r["test"]][0]
                if s not in NEVER_KNOWN]
    if rows_new:
        print("::group::Failure sites not in testsuite-known-failures.tsv (%d)" % len(rows_new))
        for t, site in rows_new:
            print("%s\t%s\t?\t?" % (t, site))
        print("::endgroup::")
    print("%d/%d test sets passed; %s; %d failed where not known to" % (
        by["pass"], len(expected), ", ".join("%d %s" % (n, s) for s, n in by.items() if n),
        len(unexpected)))
    sys.exit(1 if unexpected or not expected else 0)


# ---------------------------------------------------------------------------


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("list", help="list the selection inside the simulator")
    add_harness_args(p)
    p.add_argument("--out", required=True)
    p.add_argument("--min-tests", type=int, default=100)
    p.add_argument("choices", nargs="*", help="passed to choosetests (default: its default set)")
    p.set_defaults(func=cmd_list)

    p = sub.add_parser("partition", help="split a test list into shards")
    p.add_argument("--tests", required=True)
    p.add_argument("--shards", type=int, required=True)
    p.add_argument("--durations", help="TSV of test<TAB>seconds from an earlier run")
    p.add_argument("--out-dir", required=True)
    p.set_defaults(func=cmd_partition)

    p = sub.add_parser("select", help="narrow a partitioned suite to some tests or shards")
    p.add_argument("--from", dest="from_dir", required=True,
                   help="directory holding tests.txt, seed and shard-N.txt")
    p.add_argument("--out-dir", required=True)
    p.add_argument("--names", default="", help="tests to run, as one shard")
    p.add_argument("--shards", default="", help="shards to keep (all if neither is given)")
    p.set_defaults(func=cmd_select)

    p = sub.add_parser("run", help="run one shard")
    add_harness_args(p)
    p.add_argument("--shard", required=True)
    p.add_argument("--shard-file", required=True)
    p.add_argument("--out-dir", required=True)
    p.add_argument("--seed", default="")
    p.add_argument("--jobs", type=int, default=2)
    p.add_argument("--timeout-minutes", type=float, default=60)
    p.add_argument("--timeout-for", action="append", default=[], metavar="TEST=MINUTES",
                   help="the time limit for one test set, in place of --timeout-minutes")
    p.add_argument("--budget-minutes", type=float, default=330)
    p.add_argument("--tmp-root", default="/tmp/ios-tests",
                   help="short directory under which each process gets its own TMPDIR")
    add_known_failures_arg(p)
    p.set_defaults(func=cmd_run)

    p = sub.add_parser("report", help="merge the shards' results")
    p.add_argument("--tests", required=True)
    p.add_argument("--list-dir", required=True, help="directory holding shard-N.txt")
    p.add_argument("--results-dir", required=True)
    p.add_argument("--durations-out")
    p.add_argument("--title", default="Julia test suite in the iOS simulator")
    add_known_failures_arg(p)
    p.set_defaults(func=cmd_report)

    a = ap.parse_args()
    a.func(a)


if __name__ == "__main__":
    main()
