#!/usr/bin/env python3
"""Mutation fuzzing for the ffpic decoders.

Takes every sample in the seed directories, flips a few bytes (sometimes
truncating the file too), and runs picinfo on the result.  A decoder must
come back from any input: refusing it is fine, but a crash, a sanitizer
report or a hang fails the run.  The mutations are drawn from a fixed seed,
so a run is reproducible; failing inputs are kept in --out.

Build with -DFFPIC_ENABLE_SANITIZERS=ON first so memory errors are caught
rather than only the crashes they happen to cause:

    python3 tests/fuzz_decode.py --picinfo build/picinfo \\
        --seeds tests/data tests/data/fuzz_seeds --iterations 4 --seed 1

Inputs that found a bug belong in tests/data/fuzz, where test_fuzz_regress
replays them on every test run.
"""

import argparse
import collections
import os
import random
import re
import shutil
import subprocess
import sys
import time

# files under the seed dirs that are references, not images to mutate
SKIP_SUFFIXES = (".ref", ".alpha", ".bgra", ".icc", ".265", ".py", ".md", ".txt")
MAX_SEED_BYTES = 400_000


def mutate(rng, data):
    b = bytearray(data)
    # most interesting fields (headers, box sizes, parameter sets) are near
    # the front, so bias the flips there
    for _ in range(rng.choice((1, 2, 4, 16))):
        span = min(len(b), 4096) if rng.random() < 0.7 else len(b)
        b[rng.randrange(span)] = rng.randrange(256)
    if rng.random() < 0.2 and len(b) > 17:
        b = b[:rng.randrange(16, len(b))]
    return bytes(b)


def first_report_line(text):
    for line in text.splitlines():
        if "SUMMARY:" in line or "runtime error" in line:
            return line.strip()[:200]
    return ""


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--picinfo", required=True, help="picinfo binary to run")
    ap.add_argument("--seeds", nargs="+", required=True, help="seed directories")
    ap.add_argument("--out", default="fuzz-failures", help="where failing inputs go")
    ap.add_argument("--iterations", type=int, default=4, help="mutants per seed")
    ap.add_argument("--seed", type=int, default=1, help="random seed")
    ap.add_argument("--timeout", type=float, default=20.0,
                    help="seconds one decode may take before it counts as a hang")
    args = ap.parse_args()

    seeds = []
    for d in args.seeds:
        for name in sorted(os.listdir(d)):
            path = os.path.join(d, name)
            if (os.path.isfile(path) and not name.endswith(SKIP_SUFFIXES)
                    and 0 < os.path.getsize(path) <= MAX_SEED_BYTES):
                seeds.append(path)
    if not seeds:
        print("no seed files found", file=sys.stderr)
        return 2

    os.makedirs(args.out, exist_ok=True)
    work = os.path.join(args.out, "work")
    os.makedirs(work, exist_ok=True)
    env = dict(os.environ,
               ASAN_OPTIONS="detect_leaks=0:halt_on_error=1:abort_on_error=0",
               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
    rng = random.Random(args.seed)
    failures = collections.OrderedDict()
    runs = 0
    start = time.time()
    for seed_path in seeds:
        data = open(seed_path, "rb").read()
        ext = os.path.splitext(seed_path)[1]
        for i in range(args.iterations):
            # picinfo writes picinfo.log to its working directory
            mutant = os.path.join(work, f"mutant{ext}")
            with open(mutant, "wb") as f:
                f.write(mutate(rng, data))
            runs += 1
            try:
                r = subprocess.run([os.path.abspath(args.picinfo), mutant],
                                   cwd=work, env=env, capture_output=True,
                                   timeout=args.timeout)
            except subprocess.TimeoutExpired:
                kind = f"hang (> {args.timeout:g} s) on a {ext} file"
            else:
                report = first_report_line(r.stderr.decode(errors="replace"))
                if report:
                    kind = report
                elif r.returncode < 0 or r.returncode > 128:
                    kind = f"killed by signal on a {ext} file (status {r.returncode})"
                else:
                    continue
            name = f"{os.path.basename(seed_path)}.{i}{ext}"
            shutil.copy(mutant, os.path.join(args.out, name))
            # one bug reports different values each time: group by the
            # message with its numbers taken out
            failures.setdefault(re.sub(r"-?\d+(\.\d+)?(e[+-]?\d+)?", "N", kind),
                                []).append(name)

    shutil.rmtree(work, ignore_errors=True)
    print(f"{runs} mutants of {len(seeds)} seeds (--seed {args.seed}) in "
          f"{time.time() - start:.0f} s, {len(failures)} distinct failures")
    for kind, names in failures.items():
        print(f"  {kind}\n      {len(names)} input(s), e.g. {names[0]}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
