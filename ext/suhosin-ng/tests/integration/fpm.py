#!/usr/bin/env python3
"""Verify that two requests in one worker get distinct suhosin-ng budgets."""

import argparse
import json
import os
from pathlib import Path
import pwd
import socket
import struct
import subprocess
import sys
import tempfile
import time


def record(kind, payload=b""):
    return struct.pack("!BBHHBB", 1, kind, 1, len(payload), 0, 0) + payload


def field(name, value):
    def length(data):
        return bytes([len(data)]) if len(data) < 128 else struct.pack("!I", len(data) | 0x80000000)

    name, value = name.encode(), os.fsencode(value)
    return length(name) + length(value) + name + value


def exact(stream, size):
    data = stream.read(size)
    if len(data) != size:
        raise RuntimeError("incomplete FPM response")
    return data


def request(sock_path, script, child, *, raw=False, extra_params=None, body=b""):
    deadline = time.monotonic() + 5
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        while True:
            try:
                connection.connect(sock_path)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if child.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError("FPM listener did not start")
                time.sleep(0.03)
        params = {
            "SCRIPT_FILENAME": script,
            "SCRIPT_NAME": "/test.php",
            "REQUEST_METHOD": "GET",
            "REQUEST_URI": "/test.php",
            "SERVER_PROTOCOL": "HTTP/1.1",
        }
        if extra_params:
            params.update(extra_params)
        connection.sendall(
            record(1, struct.pack("!HB5x", 1, 0))
            + record(4, b"".join(field(k, v) for k, v in params.items()))
            + record(4)
        )
        for offset in range(0, len(body), 32768):
            connection.sendall(record(5, body[offset:offset + 32768]))
        connection.sendall(record(5))
        output = bytearray()
        errors = bytearray()
        with connection.makefile("rb") as stream:
            while True:
                version, kind, req_id, size, padding, _ = struct.unpack("!BBHHBB", exact(stream, 8))
                if version != 1 or req_id != 1:
                    raise RuntimeError("unexpected FastCGI record")
                data = exact(stream, size)
                exact(stream, padding)
                if kind == 3:
                    break
                if kind == 6:
                    output.extend(data)
                if kind == 7:
                    errors.extend(data)
    if errors and not raw:
        raise RuntimeError(errors.decode())
    headers, body = bytes(output).split(b"\r\n\r\n", 1)
    return (headers, body, bytes(errors)) if raw else body


def check(php_fpm, extension, engine=False):
    with tempfile.TemporaryDirectory(prefix="suhosin-fpm-") as directory:
        root = Path(directory)
        sock = root / "listen"
        script = root / "request.php"
        engine_action = ", static fn() => fixtureBody()" if engine else ""
        script.write_text(
            """<?php
$result = [getmypid(), ini_get('suhosin-ng.mode')];
class TestWrapper {}
function fixtureBody() { return 'body was executed'; }
foreach ([
    static fn() => eval('return "was executed";'),
    static fn() => shell_exec('printf "was executed"'),
    static fn() => stream_wrapper_register('suhosinfixture', TestWrapper::class)
""" + engine_action + """
] as $operation) {
    try { $result[] = $operation(); }
    catch (Throwable $e) { $result[] = $e::class; }
}
echo json_encode($result);
"""
        )
        policy = root / "policy.json"
        config_policy = {
            "schema_version": 1,
            "profile": "engine" if engine else "extension",
            "code": {"dynamic_strings": "deny"},
            "process": {"default": "deny", "allow": []},
            "runtime_loading": {"user_stream_wrappers": "deny"},
            "events": {"max_per_request": 2},
        }
        if engine:
            config_policy["functions"] = {"default": "allow", "deny": ["fixtureBody"]}
        policy.write_text(json.dumps(config_policy))
        ini = root / "php.ini"
        ini.write_text(f"zend_extension={extension}\nsuhosin-ng.policy_file={policy}\n")
        # Also show that a pool-level admin value cannot replace the process policy.
        config = root / "fpm.conf"
        config.write_text(
            f"[global]\ndaemonize=no\nerror_log={root / 'fpm.log'}\n"
            f"[test]\nlisten={sock}\npm=static\npm.max_children=1\n"
            f"user={pwd.getpwuid(os.getuid()).pw_name}\n"
            "php_admin_value[suhosin-ng.mode]=observe\n"
        )
        env = os.environ.copy()
        env["PHP_INI_SCAN_DIR"] = ""
        env.pop("PHPRC", None)
        args = [php_fpm, "-y", config, "-c", ini, "-F"]
        if os.getuid() == 0:
            args.append("-R")
        with (root / "events.log").open("w+b") as stderr:
            child = subprocess.Popen(args, env=env, stderr=stderr, stdout=subprocess.DEVNULL)
            try:
                first = json.loads(request(str(sock), script, child))
                second = json.loads(request(str(sock), script, child))
                assert first == second, (first, second)
                assert first[1:] == ["enforce", *["SuhosinNg\\Violation"] * (4 if engine else 3)], first
            finally:
                child.terminate()
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
                stderr.seek(0)
                log = stderr.read()
                if sys.exc_info()[0] is not None:
                    print(log.decode(errors="replace"), file=sys.stderr)
                    fpm_log = root / "fpm.log"
                    if fpm_log.exists():
                        print(fpm_log.read_text(), file=sys.stderr)
        events = [json.loads(line) for line in log.splitlines() if line.startswith(b"{")]
        assert len(events) == 4, log
        operations = {}
        for event in events:
            operations.setdefault(event["request_id"], []).append(event["operation"])
        assert len(operations) == 2, events
        assert all(value == ["compile_string", "shell_exec"] for value in operations.values()), events
        assert all(event["decision"] == "deny" and event["sapi"] == "fpm-fcgi" for event in events)
        print(f"FPM ({config_policy['profile']}): two denied requests in one worker, separate event budgets and IDs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("php_fpm", type=Path)
    parser.add_argument("extension", type=Path)
    parser.add_argument("--engine", action="store_true")
    args = parser.parse_args()
    check(args.php_fpm.resolve(), args.extension.resolve(), args.engine)
