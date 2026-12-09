#!/usr/bin/env python3
"""Seal, check and launch a suhosin-ng deployment without PHP loader fallbacks."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys


class CheckError(Exception):
    pass


def read_object(path):
    value = json.loads(path.read_text())
    if not isinstance(value, dict):
        raise CheckError(f"expected a JSON object in {path}")
    return value


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def env_for_php():
    env = os.environ.copy()
    for name in ("PHPRC", "LD_PRELOAD", "LD_LIBRARY_PATH", "LD_AUDIT"):
        env.pop(name, None)
    env.update(PHP_INI_SCAN_DIR="")
    return env


def run_check(command, *, fpm_dump=False):
    result = subprocess.run(command, env=env_for_php() | {"LC_ALL": "C"},
                            capture_output=True, text=True, timeout=30)
    if result.returncode or (result.stderr and not fpm_dump):
        diagnostic = result.stderr.strip().splitlines()[:5]
        raise CheckError("PHP startup check failed" + ("\n" + "\n".join(diagnostic) if diagnostic else ""))
    if fpm_dump:
        rows = [line.partition("] NOTICE: ")[2] for line in result.stderr.splitlines() if "] NOTICE: " in line]
        if not rows or "test is successful" not in rows[-1]:
            raise CheckError("FPM configuration test did not report the effective pool configuration")
        return rows[:-1]
    return result.stdout


def ini_option(name, value):
    escaped = str(value).replace("\\", "\\\\").replace('"', '\\"').replace("$", "\\$")
    if "\n" in escaped or "\r" in escaped:
        raise CheckError(f"embedded newline in {name}")
    return ["-d", f'{name}="{escaped}"']


def info_rows(output):
    return dict(line.split(" => ", 1) for line in output.splitlines() if " => " in line)


def suhosin_info(output):
    marker = "\nsuhosin-ng support => active\n"
    if output.count(marker) != 1:
        raise CheckError("PHP did not load exactly one active suhosin-ng Zend module")
    return info_rows(output.split(marker, 1)[1].split("\n\n", 1)[0])


def verify_package(root):
    manifest = read_object(root / "manifest.json")
    if manifest.get("schema_version") != 1 or manifest.get("platform") != f"Linux-{platform.machine()}":
        raise CheckError("package manifest version or host architecture does not match")
    files = manifest["files"]
    required = {"bin/suhosin-ng", "php/bin/php", "php/sbin/php-fpm", "php/lib/suhosin-ng.so"}
    if not required <= files.keys():
        raise CheckError("incomplete package manifest")
    for relative, expected in files.items():
        member = root / relative
        if not member.resolve(strict=True).is_relative_to(root) or digest(member) != expected:
            raise CheckError(f"package member changed: {relative}")
    return manifest


def command_for(root, launch):
    executable = "php/sbin/php-fpm" if "fpm_config" in launch else "php/bin/php"
    options = [str(root / executable), "-c", launch["php_ini"]["path"]]
    options += ini_option("zend_extension", root / "php/lib/suhosin-ng.so")
    options += ini_option("suhosin-ng.policy_file", launch["policy"]["path"])
    options += ini_option("suhosin-ng.mode", launch["mode"])
    options += ini_option("suhosin-ng.require_jit", int(launch["require_jit"]))
    options += ini_option("suhosin-ng.log_target", "stderr")
    return options


def inspect_php(root, manifest, launch, pool_options=()):
    command = command_for(root, launch)
    settings = ["-d", "display_startup_errors=1", "-d", "display_errors=stderr", "-d", "log_errors=0"]
    # PHP starts OPcache even in info mode. Put this after all pool overrides.
    output = run_check(command + settings + list(pool_options) + ["-d", "opcache.preload=", "-i"])
    info = suhosin_info(output)
    want = {"PHP version": manifest["php_version"], "Zend build": manifest["zend_build"],
            "Version": manifest["suhosin_ng_version"], "Profile": manifest["profile"], "Mode": launch["mode"],
            "Patch API": "4" if manifest["profile"] == "engine" else "none"}
    for key, value in want.items():
        if info.get(key) != value:
            raise CheckError(f"runtime does not match package for {key}")
    sapi = "FPM/FastCGI" if "fpm_config" in launch else "Command Line Interface"
    if info_rows(output).get("Server API") != sapi:
        raise CheckError("unexpected PHP SAPI")
    fingerprint = info.get("Policy fingerprint", "")
    if not re.fullmatch(r"[a-f0-9]{64}", fingerprint):
        raise CheckError("missing effective policy fingerprint")
    if launch["require_jit"] and info.get("JIT") != "on":
        raise CheckError("configured JIT is not running")
    retained = {"Profile", "Mode", "Policy fingerprint", "Patch API", "Shared-memory OPcache", "JIT"}
    return {key: value for key, value in info.items() if key in retained or re.match(r"P[1-4] ", key)}


def inspect(root, manifest, launch):
    effective = inspect_php(root, manifest, launch)
    if "fpm_config" not in launch:
        return effective
    command = command_for(root, launch)
    # FPM starts PHP before testing its configuration, too.
    rows = run_check(command + ["-d", "opcache.preload=", "-y", launch["fpm_config"]["path"], "-tt"], fpm_dump=True)
    effective["FPM configuration SHA-256"] = hashlib.sha256("\n".join(rows).encode()).hexdigest()
    fixed = read_object(Path(launch["policy"]["path"])).get("ini", {}).get("fixed", {})
    soft_limit = fixed.get("memory_limit")

    def quantity(value):
        return int(run_check([str(root / "php/bin/php"), "-n", "-r",
                              "echo ini_parse_quantity($argv[1]);", "--", value]))

    pool, pools = None, {}
    for row in rows:
        match = re.fullmatch(r"\[([^]]+)\]", row.strip())
        if match:
            pool = match[1]
            continue
        setting = re.fullmatch(r"\s*php_(?:admin_)?value\[([^]]+)\] = (.*)", row)
        if not setting:
            continue
        key, value = setting.groups()
        if key in ("extension", "zend_extension") or key.startswith("suhosin-ng."):
            raise CheckError(f"put {key} in the master configuration, not the FPM pool {pool}")
        if key == "max_memory_limit" and soft_limit is not None and quantity(value) != quantity(soft_limit):
            # At worker startup this setter changes the effective soft limit as
            # well. A merged startup INI probe alone can miss that side effect.
            raise CheckError(f"FPM pool {pool}: max_memory_limit changes the fixed memory_limit")
        if key in ("allow_url_include", "memory_limit", "max_memory_limit",
                   "memory_hard_limit_percent", "max_execution_time") or key.startswith(("opcache.", "session.")):
            pools.setdefault(pool, []).extend(ini_option(key, value))
    for pool, overrides in pools.items():
        try:
            effective[f"FPM pool {pool}"] = inspect_php(root, manifest, launch, overrides)
        except CheckError as error:
            raise CheckError(f"FPM pool {pool}: {error}") from error
    return effective


def lock_file(path):
    canonical = path.resolve(strict=True)
    if not canonical.is_file():
        raise CheckError(f"expected a regular file: {canonical}")
    return {"path": str(canonical), "sha256": digest(canonical)}


def seal(root, manifest, args):
    launch = {
        "schema_version": 1,
        "package": digest(root / "manifest.json"),
        "policy": lock_file(args.policy),
        "php_ini": lock_file(args.php_ini),
        "mode": args.mode,
        "require_jit": args.require_jit,
    }
    if args.fpm_config:
        launch["fpm_config"] = lock_file(args.fpm_config)
    launch["effective"] = inspect(root, manifest, launch)
    with args.output.open("x") as stream:
        json.dump(launch, stream, indent=2, sort_keys=True)
        stream.write("\n")


def check(root, manifest, deployment):
    launch = read_object(deployment)
    if launch.get("schema_version") != 1 or launch.get("package") != digest(root / "manifest.json"):
        raise CheckError("deployment references a different package")
    if launch["mode"] not in ("enforce", "observe") or type(launch["require_jit"]) is not bool:
        raise CheckError("invalid deployment mode or JIT requirement")
    for key in ("policy", "php_ini", "fpm_config"):
        if key == "fpm_config" and key not in launch:
            continue
        if lock_file(Path(launch[key]["path"])) != launch[key]:
            raise CheckError(f"deployment file changed: {key}")
    if inspect(root, manifest, launch) != launch["effective"]:
        raise CheckError("effective PHP startup configuration differs from the sealed deployment")
    return launch


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    create = commands.add_parser("seal", help="record a verified deployment")
    create.add_argument("output", type=Path)
    create.add_argument("--policy", type=Path, required=True)
    create.add_argument("--php-ini", type=Path, required=True)
    create.add_argument("--fpm-config", type=Path)
    create.add_argument("--mode", choices=("enforce", "observe"), default="enforce")
    create.add_argument("--require-jit", action="store_true")
    commands.add_parser("check", help="verify the selected deployment").add_argument("deployment", type=Path)
    run = commands.add_parser("run", help="verify and execute the selected deployment")
    run.add_argument("deployment", type=Path)
    run.add_argument("script", type=Path, nargs="?")
    run.add_argument("script_args", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    try:
        manifest = verify_package(root)
        if args.action == "seal":
            seal(root, manifest, args)
            return
        launch = check(root, manifest, args.deployment)
        if args.action == "check":
            print(json.dumps(launch["effective"], sort_keys=True))
            return
        command = command_for(root, launch)
        if "fpm_config" in launch:
            if args.script or args.script_args:
                raise CheckError("an FPM deployment does not accept a script argument")
            command += ["-y", launch["fpm_config"]["path"], "-F"]
        else:
            if not args.script:
                raise CheckError("a CLI deployment requires a script")
            command += ["-f", str(args.script.resolve(strict=True)), "--", *args.script_args]
        os.execve(command[0], command, env_for_php())
    except (OSError, ValueError, KeyError, TypeError, CheckError, subprocess.SubprocessError) as error:
        print(f"suhosin-ng: {error}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
