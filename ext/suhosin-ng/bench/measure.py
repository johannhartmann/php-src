#!/usr/bin/env python3
"""Measure an engine PHP build against the same executable without suhosin-ng."""

import argparse
from contextlib import contextmanager, ExitStack
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import socket
import statistics
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlencode

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tests/integration"))
from fpm import request


ROOT = Path(__file__).resolve().parent
FIXTURE = (ROOT / "request.inc").read_bytes()
FIELDS = {"fields": 256, "name_bytes": 64, "value_bytes": 4096, "decoded_bytes": 262144, "depth": 12}
INPUT_RULES = {
    "query_raw_bytes": 8192, "cookie_raw_bytes": 8192, "body_raw_bytes": 262144,
    "get": FIELDS, "post": FIELDS,
    "multipart": {"parts": 128, "files": 4, "file_bytes": 65536, "files_total_bytes": 131072,
                  "header_bytes_per_part": 4096, "field_name_bytes": 64, "filename_bytes": 128, "incomplete": "reject"},
}
DATA_RULES = {"public_call": "allow", "input_bytes": 4096,
              "native_parser": {"object_values": "deny", "input_bytes": 4096, "depth": 8, "elements": 512}}
SELECTOR = {"target": "bench_calc", "argument": 2, "prefix": "decline:"}
READY = b"ready"
EVENT_COUNT = 24


def policy(*, full=True, marked=True, event_limit=0, selectors=0):
    v = {"schema_version": 1, "profile": "engine", "code": {"dynamic_strings": "deny"},
         "events": {"max_per_request": event_limit}}
    if full:
        v.update(http_input=INPUT_RULES, unserialize=DATA_RULES,
                 ini={"fixed": {"allow_url_include": "0", "session.use_only_cookies": "1"}},
                 session={"save_handlers": ["files"], "serializers": ["php_serialize"], "strict_ids": True})
    if marked or selectors:
        v["functions"] = {"default": "allow",
                          "deny": ([SELECTOR] if marked else []) + [f"BenchUnused_{i}" for i in range(selectors)]}
    return v


def file_hash(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def child_env():
    env = os.environ.copy()
    env.pop("PHPRC", None)
    env.update(PHP_INI_SCAN_DIR="", LC_ALL="C")
    return env


def cpu_command(args, command):
    return ["taskset", "-c", str(args.worker_cpu), *command] if args.worker_cpu is not None else command


def distribution(ns):
    sorted_ns = sorted(ns)
    p95_index = (95 * len(ns) + 99) // 100 - 1
    return {"samples": len(ns), "median_us": round(statistics.median(ns) / 1000, 3),
            "p95_us": round(sorted_ns[p95_index] / 1000, 3)}


def collect(variants, count, rng, execute):
    """Shuffle each paired round to reduce bias from warming and host drift."""
    timings = {name: [] for name in variants}
    order = list(variants)
    for i in range(count):
        rng.shuffle(order)
        for name in order:
            timings[name].append(execute(name, i))
    reference = next(iter(variants))
    return {name: distribution(values) | {
        "paired_delta_pct": round(100 * statistics.median(v / ref - 1 for v, ref in zip(values, timings[reference])), 2),
        "median_delta_pct": round(100 * (statistics.median(values) / statistics.median(timings[reference]) - 1), 2),
    } for name, values in timings.items()}


def startup(args, root, rng):
    script = root / "startup.php"
    script.write_text("<?php echo 'ready';\n")
    base = [args.php, "-n", "-d", "session.serialize_handler=php_serialize"]
    commands = {"baseline": [*base, script]}
    for name, values in (("minimal", policy(full=False, marked=False)),
                         ("web", policy()), ("large_policy", policy(selectors=512))):
        rules = root / f"{name}.json"
        rules.write_text(json.dumps(values))
        commands[name] = [*base, "-d", f"zend_extension={args.module}",
                          "-d", f"suhosin-ng.policy_file={rules}", script]
    env = child_env()

    def run(name, _):
        before = time.perf_counter_ns()
        process = subprocess.run(commands[name], env=env, capture_output=True, timeout=15)
        elapsed = time.perf_counter_ns() - before
        if process.returncode or process.stdout != READY or process.stderr:
            raise RuntimeError(f"startup {name}: {process.stdout!r} {process.stderr!r}")
        return elapsed

    original_affinity = os.sched_getaffinity(0)
    try:
        if args.worker_cpu is not None:
            os.sched_setaffinity(0, {args.worker_cpu})
        for name in commands:
            run(name, 0)
        return collect(commands, args.startup_samples, rng, run)
    finally:
        os.sched_setaffinity(0, original_affinity)


def memory(pid):
    fields = {}
    rollup = Path(f"/proc/{pid}/smaps_rollup")
    status = Path(f"/proc/{pid}/status")
    for line in rollup.read_text().splitlines():
        key, sep, value = line.partition(":")
        if sep and key in ("Rss", "Pss", "Private_Clean", "Private_Dirty", "SwapPss"):
            fields[f"{key}_KiB"] = int(value.split()[0])
    fields["threads"] = int(next(line.split()[1] for line in status.read_text().splitlines() if line.startswith("Threads:")))
    return fields


def drain(sock):
    packets = []
    while True:
        try:
            packets.append(sock.recv(65536))
        except BlockingIOError:
            return packets


class Worker:
    def __init__(self, process, path, sink):
        self.process, self.path, self.sink = process, path, sink

    def send(self, script, query="", body=b"", content_type=None):
        params = {"QUERY_STRING": query}
        if content_type:
            params |= {"REQUEST_METHOD": "POST", "CONTENT_TYPE": content_type, "CONTENT_LENGTH": str(len(body))}
        before = time.perf_counter_ns()
        headers, payload, errors = request(str(self.path), script, self.process, raw=True, extra_params=params, body=body)
        elapsed = time.perf_counter_ns() - before
        if b"Status:" in headers or errors:
            raise RuntimeError(f"FPM unacceptable response: {headers!r} {payload[:300]!r} {errors[:300]!r}")
        return elapsed, payload

    def json(self, script, query):
        return json.loads(self.send(script, query)[1])


@contextmanager
def master(args, work, name, loaded, *, jit=None, event_sink=None):
    sub = work / name
    sub.mkdir()
    sock = sub / "listen"
    conf = sub / "fpm.conf"
    ini = sub / "php.ini"
    conf.write_text(f"[global]\ndaemonize=no\nerror_log={sub / 'fpm.log'}\n"
                    f"[bench]\nlisten={sock}\npm=static\npm.max_children=1\npm.max_requests=0\n")
    settings = ["opcache.enable=1", "opcache.file_update_protection=0", "opcache.memory_consumption=64",
                "opcache.jit_buffer_size=16M" if jit else "opcache.jit_buffer_size=0",
                f"opcache.jit={jit or 'disable'}", "session.serialize_handler=php_serialize",
                "session.upload_progress.enabled=0", "fastcgi.logging=0", "display_errors=stderr", "log_errors=1",
                f"upload_tmp_dir={sub}"]
    if loaded is not None:
        rules = sub / "policy.json"
        rules.write_text(json.dumps(loaded))
        settings += [f'zend_extension="{args.module}"', f'suhosin-ng.policy_file="{rules}"']
        if jit:
            settings += ["suhosin-ng.require_jit=1"]
    ini.write_text("\n".join(settings) + "\n")

    with ExitStack() as cleanup:
        sender = receiver = None
        log = cleanup.enter_context((sub / "stderr.log").open("w+b"))
        if event_sink:
            sender, receiver = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
            cleanup.enter_context(sender)
            cleanup.enter_context(receiver)
            sender.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 262144)
            receiver.setblocking(False)
            if event_sink == "full":
                while True:
                    try:
                        sender.send(b"fixture", socket.MSG_DONTWAIT)
                    except BlockingIOError:
                        break
        process = subprocess.Popen(cpu_command(args, [args.fpm, "-y", conf, "-c", ini, "-F"]),
                                   env=child_env(), stderr=sender if sender else log, stdout=subprocess.DEVNULL)
        try:
            yield Worker(process, sock, receiver)
        except BaseException:
            log.seek(0)
            print(log.read().decode(errors="replace")[-8000:], file=sys.stderr)
            logfile = sub / "fpm.log"
            if logfile.exists():
                print(logfile.read_text()[-8000:], file=sys.stderr)
            raise
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)


def make_bodies():
    data = {f"field{i}": "hello + warm page" for i in range(96)}
    form = urlencode(data).encode()
    boundary = b"bench-local-boundary"
    lines = []
    for name, value in data.items():
        lines.append(b"--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n"
                     % (boundary, name.encode(), value.encode()))
    for i, size in enumerate((8192, 32768)):
        lines.append(b"--%s\r\nContent-Disposition: form-data; name=\"upload%d\"; filename=\"fixture.txt\"\r\n"
                     b"Content-Type: text/plain\r\n\r\n%s\r\n" % (boundary, i, b"x" * size))
    multipart = b"".join(lines) + b"--" + boundary + b"--\r\n"
    return form, multipart, f"multipart/form-data; boundary={boundary.decode()}"


def comparable(peers, script, query, count, rng, body=b"", content_type=None, expected=None):
    witness = peers[next(iter(peers))].send(script, query, body, content_type)[1] if expected is None else expected

    def run(name, _):
        elapsed, response = peers[name].send(script, query, body, content_type)
        if response != witness:
            raise RuntimeError(f"response mismatch for {name}: {response[:350]!r} != {witness[:350]!r}")
        return elapsed

    return collect(peers, count, rng, run)


def web(args, root, script, rng):
    cold = []
    for i in range(args.cold_samples):
        dest = root / f"cold-{i:04d}.php"
        dest.write_bytes(FIXTURE)
        cold.append(dest)
    unit = root / "unit"
    unit.mkdir()
    for i in range(32):
        (unit / f"unit-{i:04d}.php").write_text(f"<?php return {i};\n")
    form, multipart, content = make_bodies()
    with ExitStack() as stack:
        peers = {name: stack.enter_context(master(args, root, name, rules))
                 for name, rules in (("baseline", None), ("web", policy()))}
        query = urlencode({"q": 'pear & "apples"'})
        for worker in peers.values():
            for _ in range(args.warmup):
                worker.send(script, query)
        initial = {name: w.json(root / "status.php", "") for name, w in peers.items()}
        for name, status in initial.items():
            if not status["cached"] or status["protected"] != (name != "baseline"):
                raise RuntimeError(f"unexpected state of {name}: {status}")
            if args.worker_cpu is not None and os.sched_getaffinity(status["pid"]) != {args.worker_cpu}:
                raise RuntimeError(f"the {name} worker does not have the requested CPU affinity")
        baseline_response = peers["baseline"].send(script, query)[1]

        def run_cold(name, i):
            elapsed, result = peers[name].send(cold[i], query)
            if result != baseline_response:
                raise RuntimeError(f"different response after cold compile in {name}")
            return elapsed

        results = {
            "typical_warm": comparable(peers, script, query, args.samples, rng, expected=baseline_response),
            "cold_compile": collect(peers, args.cold_samples, rng, run_cold),
            "urlencoded": comparable(peers, script, "case=form", args.samples, rng, form,
                                     "application/x-www-form-urlencoded", b'[96,"hello + warm page",0]'),
            "multipart": comparable(peers, script, "case=form", args.samples, rng, multipart, content,
                                    b'[96,"hello + warm page",40960]'),
        }
        later = {name: w.json(root / "status.php", "") for name, w in peers.items()}
        misses = {key: later[key]["misses"] - initial[key]["misses"] for key in peers}
        if any(value != args.cold_samples for value in misses.values()):
            raise RuntimeError(f"expected exactly {args.cold_samples} cold cache misses in each arm, got {misses}")
        footprint = {}
        for name, worker in peers.items():
            _, peak, real_peak = worker.json(script, "case=memory")
            count, storage = worker.json(script, "case=oparrays")
            if count != 32:
                raise RuntimeError(f"expected 32 one-op-array cache entries, got {count}")
            pid = later[name]["pid"]
            if pid != initial[name]["pid"]:
                raise RuntimeError(f"worker {name} restarted while measured")
            footprint[name] = {"master": memory(worker.process.pid), "worker": memory(pid),
                               "php_request_peak_B": peak, "php_request_arena_peak_B": real_peak,
                               "cache_bytes_per_one_oparray_script": storage / count}
        return results | {"cache_misses": misses, "footprint": footprint,
                          "body_bytes": {"urlencoded": len(form), "multipart": len(multipart)}}


def jit_measure(args, root, script, rng, mode):
    with ExitStack() as stack:
        peers = {name: stack.enter_context(master(args, root, f"jit-{mode}-{name}", rules, jit=mode))
                 for name, rules in (("baseline", None), ("unmarked", policy(marked=False)), ("marked", policy()))}
        hot = "case=hot&work=5000&channel=catalog-read"
        witness = {}
        for name, worker in peers.items():
            before = worker.json(root / "status.php", "")
            if not before["jit"] or not before["jit"]["on"] or before["cached"]:
                raise RuntimeError(f"JIT not active in {mode}/{name}: {before}")
            for _ in range(args.warmup):
                worker.send(script, hot)
            after = worker.json(root / "status.php", "")
            used = after["jit"]["buffer_size"] - after["jit"]["buffer_free"]
            before_used = before["jit"]["buffer_size"] - before["jit"]["buffer_free"]
            if not after["cached"] or used <= before_used:
                raise RuntimeError(f"JIT emitted no additional code for hot fixture in {mode}/{name}")
            if before["pid"] != after["pid"]:
                raise RuntimeError(f"worker {name} restarted during JIT warmup")
            actual_denial = worker.send(script, "case=hot&work=5000&channel=decline%3Afixture")[1] == b"hot:denied"
            if actual_denial != (name == "marked"):
                raise RuntimeError(f"wrong mediation at the hot call site in {mode}/{name}")
            witness[name] = {"jit_kind": after["jit"]["kind"], "additional_jit_code_bytes": used - before_used,
                             "denied_at_hot_call_site": actual_denial}
        latency = comparable(peers, script, hot, args.samples, rng)
        sweep = {}
        for calls in (0, 250, 1000):
            query = f"case=hot&work={calls}&channel=catalog-read"
            sweep[str(calls)] = comparable(peers, script, query, args.samples, rng)
        return {"latency": latency, "witness": witness, "calls_per_request": 5000, "sweep": sweep}


def event_measure(args, root, script, rng):
    with ExitStack() as stack:
        peers = {name: stack.enter_context(master(args, root, f"events-{name}", policy(event_limit=limit), event_sink=sink))
                 for name, limit, sink in (("disabled", 0, "drain"), ("drained", 32, "drain"), ("full", 32, "full"))}
        status = {name: worker.json(root / "status.php", "") for name, worker in peers.items()}
        if any(state["lost"] != 0 for state in status.values()):
            raise RuntimeError(f"could not validate event counters: {status}")
        expected = f"events:{EVENT_COUNT}".encode()
        query = f"case=event&count={EVENT_COUNT}"

        def run(name, _):
            worker = peers[name]
            elapsed, value = worker.send(script, query)
            if value != expected:
                raise RuntimeError(f"log pressure changed enforcement in {name}: {value!r}")
            if name != "full":
                received = drain(worker.sink)
                if len(received) != (EVENT_COUNT if name == "drained" else 0):
                    raise RuntimeError(f"unexpected number of events in {name}: {len(received)}")
                if any(json.loads(packet)["decision"] != "deny" for packet in received):
                    raise RuntimeError("expected native deny events")
            return elapsed

        stats = collect(peers, args.samples, rng, run)
        lost = {name: worker.json(root / "status.php", "")["lost"] for name, worker in peers.items()}
        want = {"disabled": 0, "drained": 0, "full": EVENT_COUNT * args.samples}
        if lost != want:
            raise RuntimeError(f"loss counters do not match test conditions: got {lost}, expected {want}")
        return {"latency": stats, "lost_events": lost, "denials_per_request": EVENT_COUNT}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--php", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--fpm", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--module", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--samples", type=int, default=250)
    parser.add_argument("--cold-samples", type=int, default=80)
    parser.add_argument("--startup-samples", type=int, default=30)
    parser.add_argument("--warmup", type=int, default=80)
    parser.add_argument("--worker-cpu", type=int)
    parser.add_argument("--client-cpu", type=int)
    parser.add_argument("--output", type=Path, required=True)
    parsed = parser.parse_args()
    if min(parsed.samples, parsed.cold_samples, parsed.startup_samples, parsed.warmup) < 1:
        parser.error("sample counts and warmup must be positive")
    if parsed.output.exists():
        parser.error("output already exists")
    if parsed.client_cpu is not None:
        os.sched_setaffinity(0, {parsed.client_cpu})
    def build_info(binary):
        info = subprocess.check_output([binary, "-n", "-i"], env=child_env(), text=True, timeout=15)
        rows = dict(line.split(" => ", 1) for line in info.splitlines() if " => " in line)
        return {key: rows[key] for key in ("PHP Version", "Zend Extension Build", "Debug Build")}

    counters = build_info(parsed.php)
    if build_info(parsed.fpm) != counters:
        parser.error("CLI and FPM do not have the same build identity")
    rng = random.Random(20261209)
    with tempfile.TemporaryDirectory(prefix="suhosin-bench-") as directory:
        root = Path(directory)
        script = root / "request.php"
        script.write_bytes(FIXTURE)
        (root / "status.php").write_bytes((ROOT / "probe.inc").read_bytes())
        report = {"schema_version": 1, "host": {"architecture": platform.machine(), "kernel": platform.release(),
                                               "client_cpu": parsed.client_cpu, "worker_cpu": parsed.worker_cpu},
                  "php_info": counters, "sha256": {label: file_hash(path) for label, path in (
                      ("php", parsed.php), ("fpm", parsed.fpm), ("module", parsed.module), ("fixture", ROOT / "request.inc"),
                      ("probe", ROOT / "probe.inc"), ("benchmark", Path(__file__)))}, "test_settings": {"warmup": parsed.warmup, "seed": 20261209}}
        for name, operation in (("startup", lambda: startup(parsed, root, rng)),
                                ("web", lambda: web(parsed, root, script, rng)),
                                ("jit_function", lambda: jit_measure(parsed, root, script, rng, "function")),
                                ("jit_tracing", lambda: jit_measure(parsed, root, script, rng, "tracing")),
                                ("event_output", lambda: event_measure(parsed, root, script, rng))):
            report[name] = operation()
            print(f"{name} verified", flush=True)
        with parsed.output.open("x") as stream:
            json.dump(report, stream, indent=2, sort_keys=True)
            stream.write("\n")


if __name__ == "__main__":
    main()
