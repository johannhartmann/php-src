#!/usr/bin/env python3
"""Sample memory in one FPM worker across many identical mixed-workload rounds."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import tempfile

import sys
sys.dont_write_bytecode = True
from measure import FIXTURE, ROOT, file_hash, make_bodies, master, memory, policy


def profile(args):
    with tempfile.TemporaryDirectory(prefix="suhosin-retention-") as directory, ExitStack() as stack:
        root = Path(directory)
        script = root / "request.php"
        script.write_bytes(FIXTURE)
        probe = root / "status.php"
        probe.write_bytes((ROOT / "probe.inc").read_bytes())
        form, multipart, content = make_bodies()
        peers = {name: stack.enter_context(master(args, root, name, rules))
                 for name, rules in (("baseline", None), ("web", policy()))}
        setup = {name: worker.json(probe, "") for name, worker in peers.items()}
        prior = {name: [] for name in peers}
        counts = (0, 100, 1000, 3000, 6000)
        start = 0

        for count in counts:
            for i in range(start, count):
                for name in (("baseline", "web") if i % 2 == 0 else ("web", "baseline")):
                    worker = peers[name]
                    payload = worker.send(script, "case=form", form, "application/x-www-form-urlencoded")[1]
                    uploads = worker.send(script, "case=form", multipart, content)[1]
                    if payload != b'[96,"hello + warm page",0]' or uploads != b'[96,"hello + warm page",40960]':
                        raise RuntimeError(f"unexpected form or upload output at round {i} for {name}")
            for name, worker in peers.items():
                status = worker.json(probe, "")
                if status["pid"] != setup[name]["pid"] or status["protected"] != (name == "web"):
                    raise RuntimeError(f"worker changed during retention run: {status}")
                if args.worker_cpu is not None and os.sched_getaffinity(status["pid"]) != {args.worker_cpu}:
                    raise RuntimeError("unexpected worker CPU affinity")
                _, peak, arena = worker.json(script, "case=memory")
                prior[name].append({"rounds": count, "worker": memory(status["pid"]),
                                    "request_peak_B": peak, "request_arena_peak_B": arena})
            start = count
        return {"schema_version": 1, "fpm_sha256": file_hash(args.fpm), "module_sha256": file_hash(args.module),
                "worker_cpu": args.worker_cpu, "client_cpu": args.client_cpu,
                "fixture_sha256": file_hash(ROOT / "request.inc"),
                "requests_per_round": ["urlencoded", "multipart"], "snapshots": prior}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fpm", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--module", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--worker-cpu", type=int)
    parser.add_argument("--client-cpu", type=int)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    if args.output.exists():
        parser.error("output already exists")
    if args.client_cpu is not None:
        os.sched_setaffinity(0, {args.client_cpu})
    result = profile(args)
    with args.output.open("x") as f:
        json.dump(result, f, indent=2, sort_keys=True)
        f.write("\n")


if __name__ == "__main__":
    main()
