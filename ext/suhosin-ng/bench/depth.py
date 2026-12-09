#!/usr/bin/env python3
"""Measure opt-in all-call depth instrumentation separately from selective mediation."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import random
import sys
import tempfile

sys.dont_write_bytecode = True
from measure import FIXTURE, ROOT, comparable, file_hash, master, policy


def run(args):
    with tempfile.TemporaryDirectory(prefix="suhosin-depth-") as directory:
        root = Path(directory)
        script = root / "request.php"
        script.write_bytes(FIXTURE)
        probe = root / "status.php"
        probe.write_bytes((ROOT / "probe.inc").read_bytes())
        baseline = policy()
        limited = baseline | {"functions": baseline["functions"] | {"max_depth": 32}}
        results = {}
        rng = random.Random(20261209)
        for label, jit in (("interpreter", None), ("function", "function"), ("tracing", "tracing")):
            with ExitStack() as stack:
                peers = {name: stack.enter_context(master(args, root, f"{label}-{name}", rules, jit=jit))
                         for name, rules in (("selective", baseline), ("all_calls", limited))}
                for worker in peers.values():
                    for _ in range(args.warmup):
                        worker.send(script, "case=hot&work=5000&channel=catalog-read")
                        worker.send(script, "q=pear")
                    status = worker.json(probe, "")
                    if not status["cached"] or (jit and not (status["jit"] or {}).get("on")):
                        raise RuntimeError(f"unverified {label} configuration: {status}")
                    if args.worker_cpu is not None and os.sched_getaffinity(status["pid"]) != {args.worker_cpu}:
                        raise RuntimeError("unexpected worker CPU affinity")
                results[label] = {
                    "warm_catalog": comparable(peers, script, "q=pear", args.samples, rng),
                    "hot_5000": comparable(peers, script, "case=hot&work=5000&channel=catalog-read", args.samples, rng),
                }
        return {"schema_version": 1, "max_depth": 32, "fpm_sha256": file_hash(args.fpm),
                "module_sha256": file_hash(args.module), "worker_cpu": args.worker_cpu,
                "client_cpu": args.client_cpu, "results": results}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fpm", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--module", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--worker-cpu", type=int)
    parser.add_argument("--client-cpu", type=int)
    parser.add_argument("--samples", type=int, default=800)
    parser.add_argument("--warmup", type=int, default=150)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if min(args.samples, args.warmup) < 1 or args.output.exists():
        parser.error("use positive sample counts and a fresh output path")
    if args.client_cpu is not None:
        os.sched_setaffinity(0, {args.client_cpu})
    result = run(args)
    with args.output.open("x") as stream:
        json.dump(result, stream, indent=2, sort_keys=True)
        stream.write("\n")


if __name__ == "__main__":
    main()
