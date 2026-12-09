#!/usr/bin/env python3
"""Check that the FPM maximum-memory setter cannot bypass a fixed soft limit."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

import sys
sys.dont_write_bytecode = True
from fpm import request


def verify(fpm, module, mode):
    with tempfile.TemporaryDirectory(prefix="suhosin-resource-") as directory:
        root = Path(directory)
        entry = root / "index.php"
        entry.write_text("<?php echo strlen(str_repeat('x', 9 * 1024 * 1024));\n")
        policy = root / "policy.json"
        policy.write_text(json.dumps({
            "schema_version": 1, "profile": "extension", "code": {"dynamic_strings": "deny"},
            "ini": {"fixed": {"memory_limit": "8M"}}, "events": {"max_per_request": 32},
        }))
        ini = root / "php.ini"
        ini.write_text(f'zend_extension="{module}"\nsuhosin-ng.policy_file="{policy}"\nsuhosin-ng.mode={mode}\n'
                       f"max_memory_limit=16M\nmemory_limit=8M\ndisplay_errors=0\nlog_errors=1\n"
                       f"error_log={root / 'php.log'}\nfastcgi.logging=0\n")
        config = root / "fpm.conf"
        sock = root / "backend.sock"
        config.write_text(f"[global]\ndaemonize=no\nerror_log={root / 'fpm.log'}\n"
                          f"[fixture]\nlisten={sock}\npm=static\npm.max_children=1\n")
        env = os.environ | {"PHP_INI_SCAN_DIR": ""}
        env.pop("PHPRC", None)
        with (root / "events").open("w+b") as logs, subprocess.Popen(
            [fpm, "-y", config, "-c", ini, "-F"], env=env, stdout=subprocess.DEVNULL, stderr=logs,
        ) as process:
            try:
                headers, payload, _ = request(str(sock), entry, process, raw=True)
                assert b"Status: 500" in headers and not payload, (headers, payload)
                headers, payload, errors = request(
                    str(sock), entry, process, raw=True, extra_params={"PHP_ADMIN_VALUE": "max_memory_limit=20M"},
                )
                assert not errors, errors
                if mode == "enforce":
                    assert b"Status: 500" in headers and not payload, (headers, payload)
                else:
                    assert b"Status:" not in headers and payload == b"9437184", (headers, payload)
                logs.seek(0)
                [event] = [json.loads(line) for line in logs.read().splitlines() if line.startswith(b"{")]
                assert event["operation"] == "max_memory_limit" and event["reason"] == "fixed_ini_value", event
                assert event["decision"] == ("deny" if mode == "enforce" else "would_deny"), event
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
    print(f"{mode}: the maximum-memory change was mediated and the effective soft limit was checked")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fpm", type=Path)
    parser.add_argument("module", type=Path)
    args = parser.parse_args()
    for current in ("enforce", "observe"):
        verify(args.fpm.resolve(), args.module.resolve(), current)
