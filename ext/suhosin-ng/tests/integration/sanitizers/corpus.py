#!/usr/bin/env python3
"""Exercise bounded parser mutations on stock and engine FPM, including recovery."""

import argparse
import base64
from collections import defaultdict, Counter
from contextlib import contextmanager, ExitStack
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile
import time
from urllib.parse import quote_from_bytes

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from fpm import request


ROOT = Path(__file__).resolve().parent
ENCODED_FORM = "application/x-www-form-urlencoded"
OCTETS = "application/octet-stream"
BOUNDARY = b"corpus-form-boundary"
MULTIPART = f"multipart/form-data; boundary={BOUNDARY.decode()}"
SERIALIZERS = ("php_serialize", "php", "php_binary")
DATA_RULE = "unserialize.native_parser"
FIELDS = {"fields": 12, "name_bytes": 64, "value_bytes": 128, "decoded_bytes": 512, "depth": 3}
POLICY = {
    "schema_version": 1, "profile": "engine", "code": {"dynamic_strings": "deny"},
    "unserialize": {"public_call": "allow", "input_bytes": 8192,
                    "native_parser": {"input_bytes": 2048, "depth": 6, "elements": 96, "object_values": "deny"}},
    "http_input": {
        "query_raw_bytes": 4096, "body_raw_bytes": 69632, "cookie_raw_bytes": 1024,
        "get": FIELDS, "post": FIELDS, "cookie": FIELDS,
        "duplicate_scalar_paths": "deny", "scalar_array_collisions": "deny",
        "multipart": {"parts": 12, "files": 4, "file_bytes": 32768, "files_total_bytes": 65536,
                      "header_bytes_per_part": 8192, "field_name_bytes": 64, "filename_bytes": 64,
                      "incomplete": "reject"},
    },
    "events": {"max_per_request": 8},
}


@dataclass(frozen=True)
class Case:
    family: str
    channel: str
    query: bytes = b""
    cookie: bytes = b""
    body: bytes = b""
    content: str = OCTETS
    method: str = "GET"
    serializer: str = "php_serialize"
    expected_denial: str | None = None


def b64(value):
    return base64.b64decode(value)


def registered(rng, index):
    name = rng.choice([f"f{index}".encode(), b"x.y", b"x y", b"x_y", b"x[]", b"x[a]", b"x[a][b]",
                       b"x[a][b][c]", b"x[a][b][c][d]", b"trail[", b"pref\0tail", b"99", b""])
    value = rng.choice([b"", b"news & weather", b"zero\0term", b"space+", b"%zz", "水".encode(),
                        b"v" * rng.choice((127, 128, 129))])
    return f"{quote_from_bytes(name)}={quote_from_bytes(value)}".encode()


def form_case(rng, variant):
    fields = [registered(rng, i) for i in range(rng.randrange(1, 18))]
    # Split points cover separators, bracket keys and percent triplets.
    pieces = rng.choice([b"&", b"&&", b"&;"]).join(fields)
    if rng.randrange(3) == 0:
        pieces = pieces[:rng.randrange(len(pieces) + 1)]
    if variant == "get":
        return Case("query", "input", query=pieces)
    if variant == "cookie":
        return Case("cookie", "input", cookie=b"; ".join(fields))
    method = "POST" if variant == "post" else "PUT"
    return Case("form-" + method.lower(), "input" if method == "POST" else "explicit",
                body=pieces, method=method, content=ENCODED_FORM)


def multipart_part(name, value, filename=None, extra=b""):
    if filename is not None:
        mime = b'; filename="' + filename + b'"\r\nContent-Type: application/octet-stream'
    else:
        mime = b""
    return (b"--" + BOUNDARY + b'\r\nContent-Disposition: form-data; name="' + name + b'"'
            + mime + extra + b"\r\n\r\n" + value + b"\r\n")


def multipart_case(rng, explicit):
    parts = []
    for i in range(rng.randrange(1, 9)):
        name = rng.choice((b"x", b"a[]", f"p{i}".encode(), b"a[1]", b"z" * 64))
        header = rng.choice((b"", b"\r\nX-Note: q", b"\r\nX-Note: " + b"q" * 8190))
        if rng.randrange(3):
            parts.append(multipart_part(name, rng.choice((b"abc", b"\r\n", b"a\0z", b"q" * 129)), extra=header))
        else:
            width = rng.choice((0, 1, 63, 5118, 5119, 5120, 32767, 32768, 32769))
            value = (b"A\r\nQ\0" * (width // 5 + 1))[:width]
            parts.append(multipart_part(f"file{i}".encode(), value, b"fixture.txt", header))
    close = b"--" + BOUNDARY + b"--\r\n"
    body = b"".join(parts) + close
    if rng.randrange(3) == 0:
        body = body[:rng.randrange(len(body) + 1)]
    return Case("multipart-put" if explicit else "multipart-post", "explicit" if explicit else "input",
                body=body, content=MULTIPART, method="PUT" if explicit else "POST")


def php_str(value):
    return b's:%d:"%s";' % (len(value), value)


def values(rng, level=0):
    options = [
        b"N;", b"b:0;", b"b:1;", b"i:%d;" % rng.randint(-256, 256), b"d:3.125;",
        php_str(rng.choice((b"", b"a;:{}", b"text\0text", b"z" * 129, "数".encode()))),
        b'O:8:"stdClass":1:{s:1:"v";i:1;}', b'a:2:{i:0;s:1:"v";i:1;R:2;}',
    ]
    if level >= 8 or rng.randrange(3):
        return rng.choice(options)
    n = rng.choice((0, 1, 3, 10))
    return b"a:%d:{%s}" % (n, b"".join(b"i:%d;" % i + values(rng, level + 1) for i in range(n)))


def mutate(rng, raw):
    if not raw:
        return raw
    position = rng.randrange(len(raw))
    variation = rng.randrange(5)
    if variation == 0:
        return raw[:position]
    if variation == 1:
        return raw[:position] + rng.choice((b"\x00", b":", b";", b"0", b"{")) + raw[position + 1:]
    if variation == 2:
        return raw[:position] + raw[position + 1:]
    if variation == 3:
        return raw[:position] + raw[position:position + 2] + raw[position:]
    return raw


def session_prefix(serializer):
    return {"php_serialize": b'a:1:{s:1:"a";', "php_binary": b'\x01a', "php": b'a|'}[serializer]


def session_value(serializer, value):
    return session_prefix(serializer) + value + (b"}" if serializer == "php_serialize" else b"")


def empty_session(serializer):
    return b"a:0:{}" if serializer == "php_serialize" else b""


def saved_value(rng):
    choices = (None, False, 8, "text", "raw\u0000data", "z" * 2048,
               "make-object", list(range(97)), [[[["limited"]]]])
    if rng.randrange(2):
        return rng.choice(choices)
    return {f"key{i}": rng.choice(choices[:-1]) for i in range(rng.randrange(1, 8))}


def corpus(seed, count):
    rng = random.Random(seed)
    witness = [
        Case("query", "input", query=b"a=1&a=2", expected_denial="http"),
        Case("cookie", "input", cookie=b"a=1; a=2", expected_denial="http"),
        Case("form-post", "input", body=b"a=1&a=2", method="POST", content=ENCODED_FORM, expected_denial="http"),
        Case("form-put", "explicit", body=b"f[x]=1&f=x", method="PUT", content=ENCODED_FORM, expected_denial="http"),
        Case("multipart-post", "input", body=multipart_part(b"f", b"aaa", b"file.txt"),
             method="POST", content=MULTIPART, expected_denial="http"),
        Case("multipart-put", "explicit", body=multipart_part(b"f", b"aaa", b"file.txt"),
             method="PUT", content=MULTIPART, expected_denial="http"),
        Case("deserialize", "deserialize", body=b'O:8:"stdClass":0:{}', method="POST", expected_denial="data"),
    ]
    for serializer in SERIALIZERS:
        witness += [
            Case(f"session-decode-{serializer}", "session_decode",
                 body=session_value(serializer, b'O:8:"stdClass":0:{}'), method="POST",
                 serializer=serializer, expected_denial="data"),
            Case(f"session-write-{serializer}", "session_write", body=b'"make-object"', method="POST",
                 serializer=serializer, expected_denial="data"),
        ]
    for _ in range(count):
        for variant in ("get", "cookie", "post", "put"):
            yield form_case(rng, variant)
        for explicit in (False, True):
            yield multipart_case(rng, explicit)
        yield Case("deserialize", "deserialize", body=mutate(rng, values(rng)), method="POST")
        for serializer in SERIALIZERS:
            yield Case(f"session-decode-{serializer}", "session_decode",
                       body=mutate(rng, session_value(serializer, values(rng))), method="POST", serializer=serializer)
            yield Case(f"session-write-{serializer}", "session_write", body=json.dumps(saved_value(rng)).encode(),
                       method="POST", serializer=serializer)
    yield from witness


def wait_clean_uploads(path):
    deadline = time.monotonic() + 1
    while entries := list(path.iterdir()):
        if time.monotonic() >= deadline:
            raise RuntimeError(f"{len(entries)} temporary uploads still present after the request")
        time.sleep(0.002)


@contextmanager
def worker(fpm, module, root, entry, mode, detect_leaks):
    root.mkdir()
    uploads, sessions = root / "uploads", root / "sessions"
    uploads.mkdir()
    sessions.mkdir()
    policy, conf, ini, sock = (root / n for n in ("policy.json", "fpm.conf", "php.ini", "listen"))
    policy.write_text(json.dumps(POLICY))
    settings = ["display_errors=0", "log_errors=1", f"error_log={root / 'php.log'}",
                "fastcgi.logging=0", "opcache.enable=0", "post_max_size=128K",
                "upload_max_filesize=96K", "session.upload_progress.enabled=0", "session.use_cookies=0",
                "session.use_strict_mode=0", "session.cache_limiter=", "session.gc_probability=0",
                f"session.save_path={sessions}", f"upload_tmp_dir={uploads}"]
    if module:
        settings.extend((f'zend_extension="{module}"', f"suhosin-ng.mode={mode}", f'suhosin-ng.policy_file="{policy}"'))
    ini.write_text("\n".join(settings) + "\n")
    conf.write_text(f"[global]\ndaemonize=no\nerror_log={root / 'fpm.log'}\n"
                    f"[corpus]\nlisten={sock}\npm=static\npm.max_children=1\npm.max_requests=0\n")
    # The combined runtime shares log_path. Classify reports by content,
    # not by a filename implying which sanitizer produced them.
    report_path = root / "sanitizer"
    env = os.environ | {"PHP_INI_SCAN_DIR": "", "USE_ZEND_ALLOC": "0", "USE_TRACKED_ALLOC": "1",
                        "ASAN_OPTIONS": f"abort_on_error=1:detect_leaks={int(detect_leaks)}:log_path={report_path}",
                        "UBSAN_OPTIONS": f"halt_on_error=1:print_stacktrace=1:log_path={report_path}"}
    env.pop("PHPRC", None)
    with (root / "events").open("w+b") as logs, subprocess.Popen(
            [fpm, "-y", conf, "-c", ini, "-F"], env=env, stdout=subprocess.DEVNULL, stderr=logs,
    ) as process:
        active_pid = None
        saved = sessions / "sess_fixture"

        def call(case):
            nonlocal active_pid
            before = None
            if case.channel.startswith("session_"):
                before = empty_session(case.serializer)
                saved.write_bytes(before)
            headers, payload, wire_error = request(str(sock), entry, process, raw=True, body=case.body, extra_params={
                "REQUEST_METHOD": case.method, "QUERY_STRING": case.query, "HTTP_COOKIE": case.cookie,
                "CONTENT_TYPE": case.content, "CONTENT_LENGTH": str(len(case.body)),
                "HTTP_X_CORPUS_CASE": case.channel, "HTTP_X_CORPUS_SERIALIZER": case.serializer,
            })
            if wire_error:
                raise RuntimeError(f"unexpected FastCGI error: {wire_error[:300]!r}")
            wait_clean_uploads(uploads)
            status = re.search(rb"(?m)^Status: (\d+)", headers)
            if status:
                if int(status[1]) not in (400, 413) or payload != b"Request input rejected.\n":
                    raise RuntimeError(f"unexpected FPM status: {headers!r}; {payload[:220]!r}")
                return {"http": int(status[1])}, None
            try:
                data = json.loads(payload)
            except ValueError as error:
                raise RuntimeError(f"FPM did not return JSON in {mode}: {payload[:220]!r}") from error
            if active_pid is None:
                active_pid = data["worker"]
            if data["worker"] != active_pid:
                raise RuntimeError(f"{mode} worker unexpectedly changed from {active_pid} to {data['worker']}")
            data = data["result"]
            disk = saved.read_bytes() if before is not None and saved.exists() else None
            if data.get("policy", [None])[0] == DATA_RULE and before is not None and disk != before:
                raise RuntimeError(f"{mode} changed the saved session after a data-policy refusal")
            return data, disk

        try:
            yield call
        except BaseException:
            for path in [*root.glob("sanitizer.*"), root / "fpm.log", root / "php.log"]:
                if path.exists():
                    print(f"--- {path.name} ({mode}) ---\n{path.read_text(errors='replace')[-6000:]}", file=sys.stderr)
            raise
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
            failures = list(root.glob("sanitizer.*"))
            logs.seek(0)
            if failures:
                raise RuntimeError("\n".join(path.read_text(errors="replace")[-12000:] for path in failures))
            if process.returncode:
                raise RuntimeError(f"FPM master {mode} exited with {process.returncode}: {logs.read()[-3000:]!r}")
            if re.search(rb"exited (?:on signal|with code [1-9])", (root / "fpm.log").read_bytes()):
                raise RuntimeError(f"an FPM worker in {mode} exited abnormally")


def run(stock, engine, module, seed, count, detect_leaks):
    with tempfile.TemporaryDirectory(prefix="suhosin-corpus-") as directory, ExitStack() as stack:
        root = Path(directory)
        entry = root / "request.php"
        entry.write_bytes((ROOT / "request.inc").read_bytes())
        peers = {
            "stock": stack.enter_context(worker(stock, None, root / "stock", entry, "stock", detect_leaks)),
            "observe": stack.enter_context(worker(engine, module, root / "observe", entry, "observe", detect_leaks)),
            "enforce": stack.enter_context(worker(engine, module, root / "enforce", entry, "enforce", detect_leaks)),
        }
        stats = defaultdict(Counter)
        seen = hashlib.sha256()
        health = Case("health", "health")
        for i, case in enumerate(corpus(seed, count), 1):
            if i == 1 or i % 16 == 0:
                for mode, probe in peers.items():
                    if probe(health) != ({"health": True}, None):
                        raise RuntimeError(f"{mode} failed clean-request recovery before case {i}")
            for item in (case.family.encode(), case.query, case.cookie, case.body):
                seen.update(len(item).to_bytes(8, "big"))
                seen.update(item)
            try:
                baseline = peers["stock"](case)
                observed = peers["observe"](case)
                protected = peers["enforce"](case)
                if observed != baseline:
                    raise RuntimeError(f"observe differs from stock: {observed[0]!r} instead of {baseline[0]!r}")
                expected_kind = (
                    "http" if "http" in protected[0] or protected[0].get("policy", [""])[0].startswith("http_input.")
                    else "data" if protected[0].get("policy", [None])[0] == DATA_RULE else None
                )
                if case.expected_denial and case.expected_denial != expected_kind:
                    raise RuntimeError(f"witness expected {case.expected_denial} denial, got {protected[0]!r}")
                if not expected_kind and protected != baseline:
                    raise RuntimeError(f"enforce without a policy denial differs from stock: {protected[0]!r} instead of {baseline[0]!r}")
                if case.channel == "explicit" and not protected[0].get("same_superglobals"):
                    raise RuntimeError("explicit parser changed original request globals")
                if case.channel == "session_decode" and expected_kind == "data":
                    if b64(protected[0]["session"]) != b'a:1:{s:6:"before";s:4:"kept";}':
                        raise RuntimeError("denied session decode failed to restore the prior values")
                stats[case.family][expected_kind or "native"] += 1
            except BaseException as error:
                raise RuntimeError(f"seed {seed}, case {i} ({case.family})") from error
        for probe in peers.values():
            if probe(health) != ({"health": True}, None):
                raise RuntimeError("worker failed the final clean request")
        return {"seed": seed, "iterations_per_family": count, "cases": i, "corpus_sha256": seen.hexdigest(),
                "detect_leaks": detect_leaks, "results": {k: dict(v) for k, v in stats.items()}}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stock-fpm", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--engine-fpm", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--module", required=True, type=lambda s: Path(s).resolve(strict=True))
    parser.add_argument("--seed", type=int, default=20261209)
    parser.add_argument("--count", type=int, default=100)
    parser.add_argument("--no-leak-check", action="store_true", help="for an unsanitized smoke run")
    args = parser.parse_args()
    if args.count < 1:
        parser.error("--count must be positive")
    result = run(args.stock_fpm, args.engine_fpm, args.module, args.seed, args.count, not args.no_leak_check)
    print(json.dumps(result, indent=2, sort_keys=True))
