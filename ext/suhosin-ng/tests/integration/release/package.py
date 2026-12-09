#!/usr/bin/env python3
"""Exercise a built suhosin-ng package, including the real FPM worker."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from fpm import request


def verify(archive, directory):
    subprocess.run(["tar", "-xJf", archive, "-C", directory], check=True, timeout=30)
    bundle = directory / "suhosin-ng"
    launcher = bundle / "bin/suhosin-ng"
    manifest_path = bundle / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    profile = manifest["profile"]
    policy_path = directory / "policy.json"
    examples = bundle / "examples"
    policy = json.loads((examples / ("engine-policy.json" if profile == "engine" else "session-policy.json")).read_text())
    policy["ini"]["fixed"]["memory_limit"] = "96M"
    policy_path.write_text(json.dumps(policy))
    ini = directory / "php.ini"
    ini.write_bytes((examples / "session.ini").read_bytes() + b"\nfastcgi.logging=0\nmemory_limit=96M\n")
    entry = directory / "index.php"
    entry.write_text("""<?php
$blocked = false;
try { eval('return 1;'); } catch (SuhosinNg\\Violation $e) { $blocked = true; }
echo json_encode([PHP_SAPI, $blocked, phpversion('suhosin-ng')]);
""")
    spawn = ("--policy", policy_path, "--php-ini", ini)

    def launch(*args, expected_error=None, expected_rule=None):
        outcome = subprocess.run([launcher, *args], text=True, capture_output=True, timeout=30)
        if expected_error is not None:
            assert outcome.returncode != 0 and expected_error in outcome.stderr, outcome
        elif expected_rule is not None:
            assert outcome.returncode == 0, outcome
            [event] = [json.loads(line) for line in outcome.stderr.splitlines()]
            assert event["decision"] == "deny" and event["rule_id"] == expected_rule, event
        else:
            assert outcome.returncode == 0 and not outcome.stderr, outcome
        return outcome.stdout

    cli = directory / "cli.json"
    launch("seal", cli, *spawn)
    status = json.loads(launch("check", cli))
    assert status["Profile"] == profile and status["Mode"] == "enforce", status
    expected = manifest["suhosin_ng_version"]
    assert json.loads(launch("run", cli, entry, expected_rule="code.dynamic_strings")) == ["cli", True, expected]
    ini_content = ini.read_bytes()
    ini.write_bytes(ini_content + b"opcache.enable_cli=1\nopcache.jit=function\nopcache.jit_buffer_size=32M\n")
    jit = directory / "jit.json"
    launch("seal", jit, *spawn, "--require-jit")
    assert json.loads(launch("check", jit))["JIT"] == "on"
    launch("check", cli, expected_error="deployment file changed: php_ini")
    ini.write_bytes(ini_content)

    sock = directory / "backend.sock"
    fpm = directory / "fpm.conf"
    include = directory / "app.conf"
    fpm.write_text(f"[global]\ndaemonize=no\nerror_log={directory / 'fpm.log'}\ninclude={include}\n")
    pool = f"[application]\nlisten={sock}\npm=static\npm.max_children=1\n"
    include.write_text(pool + "php_admin_value[session.cookie_secure]=0\n")
    deployment = directory / "fpm.json"
    launch("seal", deployment, *spawn, "--fpm-config", fpm, expected_error="FPM pool application")
    assert not deployment.exists(), deployment
    include.write_text(pool + "php_admin_value[max_memory_limit]=128M\n")
    launch("seal", deployment, *spawn, "--fpm-config", fpm, expected_error="max_memory_limit changes the fixed memory_limit")
    assert not deployment.exists(), deployment
    include.write_text(pool + "php_admin_value[session.cookie_secure]=1\n")
    # Neither a master preflight nor the extra protected pool probe may run
    # a preload script. This path would fail normal PHP startup if used.
    missing = directory / "no-preload.php"
    ini.write_bytes(ini_content + f"opcache.enable_cli=1\nopcache.preload={missing}\n".encode())
    preload_cli = directory / "preload-cli.json"
    launch("seal", preload_cli, *spawn)
    assert "Preloading" not in json.loads(launch("check", preload_cli))
    include.write_text(pool + f"php_admin_value[opcache.preload]={missing}\n")
    preload_fpm = directory / "preload-fpm.json"
    launch("seal", preload_fpm, *spawn, "--fpm-config", fpm)
    assert "FPM pool application" in json.loads(launch("check", preload_fpm))
    ini.write_bytes(ini_content)
    include.write_text(pool + "php_admin_value[session.cookie_secure]=1\n")
    launch("seal", deployment, *spawn, "--fpm-config", fpm)
    assert "FPM pool application" in json.loads(launch("check", deployment))
    with subprocess.Popen(
        [launcher, "run", deployment], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
    ) as worker:
        try:
            headers, payload, errors = request(str(sock), entry, worker, raw=True)
            assert not errors and b"Status:" not in headers, (headers, payload, errors)
            assert json.loads(payload) == ["fpm-fcgi", True, expected], payload
        finally:
            worker.terminate()
            try:
                worker.wait(timeout=5)
            except subprocess.TimeoutExpired:
                worker.kill()
                worker.wait()

    include.write_text(pool + "php_admin_value[session.cookie_secure]=1\npm.max_requests=100\n")
    launch("check", deployment, expected_error="effective PHP startup configuration differs")
    prior = policy_path.read_bytes()
    policy_path.write_bytes(prior + b"\n")
    launch("check", cli, expected_error="deployment file changed: policy")
    policy_path.write_bytes(prior)

    module = bundle / "php/lib/suhosin-ng.so"
    module.write_bytes(b"not an ELF shared object\n")
    launch("check", cli, expected_error="package member changed: php/lib/suhosin-ng.so")
    manifest["files"]["php/lib/suhosin-ng.so"] = hashlib.sha256(module.read_bytes()).hexdigest()
    manifest_path.write_text(json.dumps(manifest))
    launch("check", cli, expected_error="deployment references a different package")
    bad = directory / "rejected.json"
    launch("seal", bad, *spawn, expected_error="PHP startup check failed")
    assert not bad.exists()
    print(f"{profile}: verified CLI, required JIT, FPM preflight and real worker; refused drift and loader failure")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suhosin-release-") as work:
        verify(args.archive.resolve(), Path(work))
