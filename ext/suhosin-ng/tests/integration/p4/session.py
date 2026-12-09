#!/usr/bin/env python3
"""Verify request-local Session configuration changes before FPM auto-start."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.fspath(Path(__file__).resolve().parents[1]))
from fpm import request


SCRIPT = """<?php
if (isset($_GET['check_events'])) {
    try { @ini_set('session.use_only_cookies', '0'); }
    catch (Error $e) {}
}
$result = [
    'worker' => getmypid(),
    'active_before_script' => session_status() === PHP_SESSION_ACTIVE,
    'loaded_fixture' => ($_SESSION['marker'] ?? null) === 42,
    'serializer' => ini_get('session.serialize_handler'),
    'upload_progress' => ini_get('session.upload_progress.enabled'),
];
session_abort();
echo json_encode($result, JSON_THROW_ON_ERROR);
"""

BASE = {
    "session.save_handler": "files",
    "session.serialize_handler": "php_serialize",
    "session.use_strict_mode": "1",
    "session.use_only_cookies": "1",
    "session.use_cookies": "1",
    "session.cookie_secure": "1",
    "session.cookie_httponly": "1",
    "session.cookie_samesite": "Lax",
    "session.upload_progress.enabled": "0",
    "session.cache_limiter": "",
    "session.gc_probability": "0",
    "session.auto_start": "1",
}
SESSION = {"save_handlers": ["files"], "serializers": ["php_serialize"], "strict_ids": True,
           "cookie_secure": True, "cookie_httponly": True, "cookie_samesite": "Lax", "upload_progress": False}
POOL_OVERRIDES = {
    "session.cookie_secure": "0",
    "session.cookie_httponly": "0",
    "session.cookie_samesite": "Strict",
    "session.serialize_handler": "php",
    "session.upload_progress.enabled": "1",
}


def run(fpm, module, profile, mode, invalid_pool=False):
    with tempfile.TemporaryDirectory(prefix="suhosin-session-") as directory:
        root = Path(directory)
        entry = root / "index.php"
        entry.write_text(SCRIPT)
        stored = root / "sess_prepared"
        fixture = b'a:1:{s:6:"marker";i:42;}'
        stored.write_bytes(fixture)
        ini = root / "php.ini"
        pool = root / "pool.conf"
        sock = root / "fpm.sock"
        diagnostics = root / "fpm.log"
        events = root / "events.log"
        policy = root / "policy.json"
        policy.write_text(json.dumps({
            "schema_version": 1, "profile": profile, "code": {"dynamic_strings": "deny"},
            "session": SESSION, "ini": {"fixed": {"session.use_only_cookies": "1"}},
            "events": {"max_per_request": 32},
        }))
        config = BASE | {"session.save_path": root, "fastcgi.logging": 0, "log_errors": 1,
                         "error_log": diagnostics}
        if module:
            config |= {"zend_extension": module, "suhosin-ng.policy_file": policy, "suhosin-ng.mode": mode}
        ini.write_text("".join(f"{key}={value}\n" for key, value in config.items()))
        pool.write_text(f"[global]\ndaemonize=no\nerror_log={diagnostics}\n"
                        f"[pool]\nlisten={sock}\npm=static\npm.max_children=1\ncatch_workers_output=yes\n"
                        + ("php_admin_value[session.cookie_secure]=0\n" if invalid_pool else ""))
        env = os.environ | {"PHP_INI_SCAN_DIR": ""}
        env.pop("PHPRC", None)
        with events.open("wb") as logs, subprocess.Popen([fpm, "-y", pool, "-c", ini, "-F"],
                                                          env=env, stdout=subprocess.DEVNULL, stderr=logs) as child:
            try:
                if invalid_pool:
                    deadline = time.monotonic() + 4
                    while time.monotonic() < deadline:
                        messages = diagnostics.read_bytes() if diagnostics.exists() else b""
                        if b"mismatched FPM pool startup condition: session.cookie_secure" in messages + events.read_bytes():
                            break
                        time.sleep(0.02)
                    else:
                        raise AssertionError("FPM pool did not report the startup mismatch")
                    print(f"{profile}/{mode}: bad worker pool configuration is a startup error")
                    return

                def invoke(**params):
                    before = events.stat().st_size
                    result = request(str(sock), entry, child, raw=True, extra_params=params)
                    headers, payload, errors = result
                    assert not errors and b"Status:" not in headers, result
                    with events.open() as logged:
                        logged.seek(before)
                        data = [json.loads(line) for line in logged if line.startswith("{")]
                    assert payload.startswith(b"{"), result
                    response = json.loads(payload)
                    assert response["active_before_script"], response
                    assert stored.read_bytes() == fixture, stored.read_bytes()
                    cookies = [line.lower() for line in headers.splitlines() if line.lower().startswith(b"set-cookie:")]
                    return response, cookies, data

                first, cookies, log = invoke(QUERY_STRING="PHPSESSID=prepared")
                assert not first["loaded_fixture"] and not log, (first, log)
                assert first["serializer"] == "php_serialize" and first["upload_progress"] == "0", first
                assert len(cookies) == 1 and b"; secure" in cookies[0] and b"; httponly" in cookies[0]
                assert b"; samesite=lax" in cookies[0], cookies

                pool_options = "\n".join(f"{key}={value}" for key, value in POOL_OVERRIDES.items())
                attempted, cookies, log = invoke(PHP_ADMIN_VALUE=pool_options, QUERY_STRING="check_events=1")
                if module:
                    assert sorted(event["operation"] for event in log[:-1]) == sorted(POOL_OVERRIDES), log
                    assert {event["phase"] for event in log[:-1]} == {"request_startup"}, log
                    assert log[-1]["phase"] == "request" and log[-1]["operation"] == "session.use_only_cookies", log
                    assert len({event["request_id"] for event in log}) == 1, log
                else:
                    assert not log, log
                assert all(event["decision"] == ("deny" if mode == "enforce" else "would_deny") for event in log), log
                assert len(cookies) == 1, cookies
                if mode == "enforce":
                    assert attempted["serializer"] == "php_serialize" and attempted["upload_progress"] == "0", attempted
                    assert b"; secure" in cookies[0] and b"; httponly" in cookies[0] and b"; samesite=lax" in cookies[0]
                else:
                    assert attempted["serializer"] == "php" and attempted["upload_progress"] == "1", attempted
                    assert b"; secure" not in cookies[0] and b"; httponly" not in cookies[0] and b"; samesite=strict" in cookies[0]

                if mode == "observe":
                    # PHP applies FastCGI PHP_ADMIN_VALUE to the worker's master
                    # INI. Observe must preserve that native behavior.
                    persisted, _, log = invoke()
                    assert persisted["serializer"] == "php" and persisted["upload_progress"] == "1" and not log
                restore = "\n".join(f"{key}={BASE[key]}" for key in POOL_OVERRIDES)
                again, _, log = invoke(HTTP_COOKIE="PHPSESSID=prepared", PHP_ADMIN_VALUE=restore)
                assert again["loaded_fixture"] and not log, (again, log)
                assert again["serializer"] == "php_serialize" and again["upload_progress"] == "0", again
                assert first["worker"] == attempted["worker"] == again["worker"]
            except BaseException:
                print(events.read_text(), file=sys.stderr)
                if diagnostics.exists():
                    print(diagnostics.read_text(), file=sys.stderr)
                raise
            finally:
                child.terminate()
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
    print(f"{profile}/{mode}: pre-script FPM Session, actual cookie attributes, and clean worker reuse")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fpm", type=Path)
    parser.add_argument("extension", type=Path)
    parser.add_argument("--engine", action="store_true")
    parser.add_argument("--stock-oracle", type=Path)
    args = parser.parse_args()
    if args.stock_oracle:
        run(args.stock_oracle.resolve(), None, "stock", "observe")
    for current in ("enforce", "observe"):
        profile = "engine" if args.engine else "extension"
        run(args.fpm.resolve(), args.extension.resolve(), profile, current)
        run(args.fpm.resolve(), args.extension.resolve(), profile, current, invalid_pool=True)
