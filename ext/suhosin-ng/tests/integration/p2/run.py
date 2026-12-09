#!/usr/bin/env python3
"""Exercise the distinct source and object decisions in the P2 API."""

import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parent
EXPECTED = """\
file request denied
file request denied
string compile denied
bool(false)
opened object denied
bool(false)
bool(false)
"""
CACHE_EXPECTED = """\
bool(true)
bool(true)
bool(false)
bool(false)
cached precompile denied
cached object denied
bool(false)
bool(false)
"""


def command(args, env=None):
    child = subprocess.run(args, env=env, text=True, capture_output=True, timeout=30)
    assert child.returncode == 0 and not child.stderr, (args, child.returncode, child.stdout, child.stderr)
    return child.stdout


def verify_fpm(php_fpm, consumer, scratch):
    sys.dont_write_bytecode = True
    sys.path.insert(0, os.fspath(ROOT.parent))
    from fpm import request

    script = scratch / "warm.php"
    script.write_text(
        "<?php function p2_cached_definition() {} class P2CachedDefinition {} echo 'body was executed';"
    )
    entry = scratch / "request.php"
    entry.write_text(r"""<?php
header('X-Fixture-Worker: ' . getmypid());
$warm = __DIR__ . '/warm.php';
if (file_exists(__DIR__ . '/warmup')) {
    var_dump(opcache_compile_file($warm), opcache_is_script_cached($warm));
} else {
    var_dump(function_exists('p2_cached_definition'), class_exists('P2CachedDefinition', false));
    try { require $warm; } catch (Exception $error) { echo $error->getMessage(), "\n"; }
    var_dump(function_exists('p2_cached_definition'), class_exists('P2CachedDefinition', false));
}
""")
    ini = scratch / "fpm.ini"
    ini.write_text(f"zend_extension={consumer}\nopcache.enable=1\nopcache.file_update_protection=0\n")
    sock = scratch / "socket"
    fpm_config = scratch / "fpm.conf"
    fpm_config.write_text(
        f"[global]\ndaemonize=no\nerror_log={scratch / 'fpm.log'}\n"
        f"[fixture]\nlisten={sock}\npm=static\npm.max_children=1\n"
    )
    warmup = scratch / "warmup"
    warmup.touch()
    env = os.environ | {"PHP_INI_SCAN_DIR": ""}
    env.pop("PHPRC", None)
    with subprocess.Popen([php_fpm, "-y", fpm_config, "-c", ini, "-F"],
                          env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as child:
        try:
            first, warm, errors = request(str(sock), entry, child, raw=True)
            assert warm == b"bool(true)\nbool(true)\n" and not errors, (first, warm, errors)
            warmup.unlink()
            second, denied, errors = request(str(sock), entry, child, raw=True)
            assert denied == b"bool(false)\nbool(false)\ncached object denied\nbool(false)\nbool(false)\n" and not errors, (second, denied, errors)
            assert next(line for line in first.splitlines() if line.startswith(b"X-Fixture-Worker: ")) in second.splitlines()
        finally:
            child.terminate()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
    print("P2 FPM: warm cache denial before loading unconditional functions and classes in a new request")


def verify(php, config, php_fpm):
    compiler = shlex.split(os.environ.get("CC", "cc"))
    includes = shlex.split(command([config, "--includes"]))
    installed = Path(command([config, "--include-dir"]).strip()) / "Zend/zend_suhosin_abi.h"
    canonical = ROOT.parents[2] / "zend/call_abi.h"
    assert installed.read_bytes() == canonical.read_bytes()

    with tempfile.TemporaryDirectory(prefix="suhosin-p2-") as directory:
        scratch = Path(directory)
        consumer = scratch / "p2-consumer.so"
        command([*compiler, "-Wall", "-Wextra", "-Wno-unused-parameter",
                 *includes, "-fPIC", "-shared", ROOT / "consumer.c", "-o", consumer])
        fixture = scratch / "fixture.php"
        shutil.copyfile(ROOT / "fixture.php", fixture)
        for temp_file, label in (("cold.php", "Cold"), ("warm.php", "Warm")):
            (scratch / temp_file).write_text(
                "<?php if ($GLOBALS['p2_declare'] ?? true) {"
                f"function p2_{label.lower()}_effect() {{}} class P2{label}Class {{}}"
                "echo 'body was executed'; }"
            )
        base = [php, "-n", "-d", f"zend_extension={consumer}", "-d", "opcache.file_update_protection=0"]
        for options in (["opcache.enable_cli=0"],
                        ["opcache.enable_cli=1"],
                        ["opcache.enable_cli=1", "opcache.jit=tracing", "opcache.jit_buffer_size=16M"],
                        ["opcache.enable_cli=1", "opcache.jit=function", "opcache.jit_buffer_size=16M"]):
            flags = [value for option in options for value in ("-d", option)]
            output = command([*base, *flags, fixture])
            assert output == (EXPECTED if options[0].endswith("=0") else EXPECTED + CACHE_EXPECTED), output
        print("P2: denied source requests and cold/warm objects independently, before PHP declarations or bodies")

        env = os.environ | {"SUHOSIN_P2_STRING_REQUEST": "1"}
        assert command([*base, fixture], env) == EXPECTED.replace("string compile denied", "string request denied")
        env = os.environ | {"SUHOSIN_P2_LATE": "1"}
        assert command([*base, "-r", "echo 2;"], env) == "2"
        print("P2: distinct string phases and invalid, duplicate, and late registrations verified")

        cache = scratch / "file-cache"
        cache.mkdir()
        rejected = subprocess.run(
            [*base, "-d", "opcache.enable_cli=1", "-d", f"opcache.file_cache={cache}", fixture],
            text=True, capture_output=True, timeout=30,
        )
        assert rejected.returncode != 0 and not rejected.stdout and not any(cache.iterdir()), rejected
        assert "does not support OPcache file cache" in rejected.stderr, rejected

        preload = scratch / "preload.php"
        preload.write_text("<?php require __DIR__ . '/includes_empty.php';")
        (scratch / "includes_empty.php").write_text("<?php include __DIR__ . '/empty.php';")
        (scratch / "empty.php").write_text("<?php")
        entry = scratch / "preload_entry.php"
        entry.write_text("""<?php
try { require __DIR__ . '/includes_empty.php'; }
catch (Exception $error) { echo $error->getMessage(); }
""")
        assert command([*base, "-d", "opcache.enable_cli=1", "-d", f"opcache.preload={preload}",
                        entry]) == "empty include request denied"
        print("P2 preload: an otherwise empty include still reaches the runtime source decision")

        if php_fpm:
            verify_fpm(php_fpm, consumer, scratch)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("php", type=Path)
    parser.add_argument("php_config", type=Path)
    parser.add_argument("--fpm", type=Path)
    args = parser.parse_args()
    verify(args.php.resolve(), args.php_config.resolve(), args.fpm.resolve() if args.fpm else None)
