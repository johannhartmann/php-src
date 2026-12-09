#!/usr/bin/env python3
"""Verify immutable code roots with real owner separation in a Linux user namespace."""

import argparse
import json
import os
from pathlib import Path
import pwd
import subprocess
import sys
import tempfile


def verify_fpm(php_fpm, extension, policy, approved, outside, writable, expected, root_master, engine):
    sys.dont_write_bytecode = True
    from fpm import request

    ini = writable / "php.ini"
    identity = pwd.getpwuid(1000).pw_name if root_master else None
    settings = (
        f"zend_extension={extension}\nsuhosin-ng.policy_file={policy}\ninclude_path={approved}\n"
        f"opcache.enable=1\nopcache.file_update_protection=0\nopcache.preload={approved / 'preload_native.php'}\n"
    )
    if identity:
        settings += f"opcache.preload_user={identity}\n"
    ini.write_text(settings)
    config = writable / "fpm.conf"
    socket = writable / "listen"
    fpm_log = writable / "fpm.log"
    settings = (
        f"[global]\ndaemonize=no\nerror_log={fpm_log}\n"
        f"[fixture]\nlisten={socket}\npm=static\npm.max_children=1\n"
    )
    if identity:
        settings += f"user={identity}\nlisten.owner={identity}\n"
    config.write_text(settings)
    env = os.environ | {"PHP_INI_SCAN_DIR": ""}
    env.pop("PHPRC", None)
    command = [] if root_master else ["setpriv", "--reuid=1000", "--regid=1000", "--clear-groups"]
    with tempfile.TemporaryFile() as logs:
        child = subprocess.Popen(
            [*command, php_fpm, "-y", config, "-c", ini, "-F"],
            env=env, stderr=logs, stdout=subprocess.DEVNULL,
        )
        try:
            workers = set()
            for attempt in range(2):
                headers, body, errors = request(str(socket), approved / "main.php", child, raw=True)
                assert body.decode() == expected and not errors, (headers, body, errors)
                workers.add(next(header for header in headers.splitlines() if header.startswith(b"X-Fixture-Worker: ")))
                if attempt == 0 and engine:
                    headers, blocked, _ = request(str(socket), outside / "outside.php", child, raw=True)
                    assert b"Status: 403" in headers and b"outside-executed" not in blocked, (headers, blocked)
            assert len(workers) == 1, workers
        finally:
            child.terminate()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
            if sys.exc_info()[0] is not None:
                logs.seek(0)
                print(logs.read().decode(errors="replace"), file=sys.stderr)
                if fpm_log.exists():
                    print(fpm_log.read_text(), file=sys.stderr)
    print("Code provenance: two FPM requests with a warm cache and preloaded code")


def verify(php, extension, php_fpm, root_master, engine):
    with tempfile.TemporaryDirectory(prefix="suhosin-provenance-") as directory:
        root = Path(directory)
        root.chmod(0o755)
        approved = root / "release"
        outside = root / "release-other"
        writable = root / "mutable"
        for path in [approved, outside, writable]:
            path.mkdir(mode=0o755)
        os.chown(writable, 1000, 1000)
        (approved / "helper.php").write_text("<?php echo 'helper ';")
        (approved / "p2fixtureautoload.php").write_text("<?php class P2FixtureAutoload {}")
        (outside / "data.txt").write_text("data-readable")
        (approved / "cli.phar").write_text("<?php echo 'archive-name-executed ';")
        (approved / "once.php").write_text("<?php echo 'once ';")
        (approved / "external.php").symlink_to(outside / "outside.php")
        (approved / "link.php").symlink_to("helper.php")
        (writable / "indirect.php").symlink_to(approved / "helper.php")
        (approved / "prepend.php").write_text("<?php echo 'prepend ';")
        (approved / "append.php").write_text("<?php echo 'append ';")
        (approved / "preloaded.php").write_text("<?php function suhosin_fixture_preloaded() { return 'preloaded'; }")
        (approved / "preload.php").write_text("<?php require __DIR__ . '/preloaded.php';")
        (approved / "preload_native.php").write_text(
            "<?php opcache_compile_file(__DIR__ . '/preloaded.php');"
        )
        (outside / "outside.php").write_text("<?php echo 'outside-executed ';")
        (outside / "preload.php").write_text("<?php echo 'outside-preload ';")
        (approved / "main.php").write_text(r"""<?php
header('X-Fixture-Worker: ' . getmypid());
require 'link.php';
include __DIR__ . '/helper.php';
include 'file://' . __DIR__ . '/helper.php';
include_once __DIR__ . '/once.php';
require_once __DIR__ . '/once.php';
echo function_exists('suhosin_fixture_preloaded') ? suhosin_fixture_preloaded() . ' ' : '';
class SuhosinFixtureWrapper {
    public $context;
    public function stream_open($path, $mode, $options, &$openedPath) {
        echo 'wrapper-called ';
        return false;
    }
}
stream_wrapper_register('suhosinfixture', SuhosinFixtureWrapper::class);
foreach ([
    static fn() => include __DIR__ . '/../release-other/outside.php',
    static fn() => include __DIR__ . '/external.php',
    static fn() => include __DIR__ . '/../mutable/indirect.php',
    static fn() => include 'suhosinfixture://source.php',
] as $load) {
    try { $load(); } catch (SuhosinNg\Violation $error) { echo "$error->reason "; }
}
if (opcache_get_status(false)) {
    try { opcache_compile_file(__DIR__ . '/../release-other/outside.php'); }
    catch (SuhosinNg\Violation $error) { echo "$error->reason "; }
    echo opcache_is_script_cached(__DIR__ . '/../release-other/outside.php') ? 'bad-cache ' : 'not-cached ';
    echo opcache_get_status(false)['opcache_statistics']['hits'] > 0 ? 'warm ' : 'not-warm ';
}
echo 'main ';
""")
        (approved / "p2.php").write_text(r"""<?php
spl_autoload_extensions('.missing,.php');
spl_autoload_register('spl_autoload');
var_dump(class_exists('P2FixtureAutoload'));
var_dump(@include 'missing-in-stock.php', file_get_contents(__DIR__ . '/../release-other/data.txt'));
try { eval('echo "eval body";'); } catch (SuhosinNg\Violation $e) { echo "$e->reason\n"; }
""")
        policy = root / "policy.json"

        def set_policy(source):
            policy.write_text(json.dumps({
                "schema_version": 1,
                "profile": "engine" if engine else "extension",
                "code": {
                    "dynamic_strings": "deny",
                    "local_roots": [os.fspath(source)],
                    "require_immutable_roots": True,
                    "non_file_sources": "deny",
                },
                "events": {"max_per_request": 32},
            }))

        def run(script=None, *, ini=None, source=None, extra=()):
            args = [
                "setpriv", "--reuid=1000", "--regid=1000", "--clear-groups", php,
                "-n", "-d", "display_errors=stderr", "-d", "log_errors=0",
                "-d", f"zend_extension={extension}", "-d", f"suhosin-ng.policy_file={policy}",
                "-d", f"include_path={approved}",
            ]
            for name, value in (ini or {}).items():
                args.extend(["-d", f"{name}={value}"])
            args.extend(extra)
            if script is not None:
                args.append(script)
            with tempfile.TemporaryFile() as stderr:
                child = subprocess.run(args, cwd=root, input=source, capture_output=False, stdout=subprocess.PIPE,
                                       stderr=stderr, text=True, timeout=15)
                stderr.seek(0)
                return child.returncode, child.stdout, stderr.read().decode()

        set_policy(approved)
        common = {"auto_prepend_file": approved / "prepend.php", "auto_append_file": approved / "append.php"}
        shell_free = "helper helper helper once "
        denied = "code_outside_roots code_outside_roots mutable_code_path non_file_code_source "
        exit_code, output, errors = run(approved / "main.php", ini=common)
        assert exit_code == 0 and output == "prepend " + shell_free + denied + "main append ", (exit_code, output, errors)

        cache = {"opcache.enable_cli": 1, "opcache.file_update_protection": 0}
        exit_code, output, errors = run(approved / "main.php", ini=common | cache)
        assert exit_code == 0 and output == "prepend " + shell_free + denied + "code_outside_roots not-cached warm main append ", (exit_code, output, errors)

        for name in ("preload.php", "preload_native.php"):
            exit_code, output, errors = run(approved / "main.php", ini=common | cache | {"opcache.preload": approved / name})
            assert exit_code == 0, (name, output, errors)
            assert output == "prepend " + shell_free + "preloaded " + denied + "code_outside_roots not-cached warm main append ", (name, output, errors)

        exit_code, output, errors = run(approved / "main.php", ini=cache | {"opcache.preload": outside / "preload.php"})
        assert exit_code != 0 and "outside-preload" not in output and "code_outside_roots" in errors, (output, errors)

        exit_code, output, errors = run(outside / "outside.php")
        assert exit_code != 0 and not output and "code_outside_roots" in errors, (output, errors)

        exit_code, output, errors = run(outside / "outside.php", ini={"suhosin-ng.mode": "observe"})
        assert exit_code == 0 and output == "outside-executed " and '"decision":"would_deny"' in errors, (output, errors)

        for phase in ("auto_prepend_file", "auto_append_file"):
            exit_code, output, errors = run(approved / "main.php", ini={phase: outside / "outside.php"})
            assert exit_code != 0 and "outside-executed" not in output and "code_outside_roots" in errors, (output, errors)

        exit_code, output, errors = run(source="<?php echo 'stdin-executed';")
        assert exit_code != 0 and not output and "non_file_code_source" in errors, (output, errors)

        _, modules, _ = run(extra=("-m",))
        if "Phar" in modules.splitlines():
            exit_code, output, errors = run(approved / "cli.phar")
            assert exit_code != 0 and not output and "non_file_code_source" in errors, (output, errors)
            builder = root / "build_archive.php"
            builder.write_text("""<?php
$archive = new Phar($argv[1]);
$archive['entry.php'] = "<?php echo 'phar entry';";
$archive->setStub("<?php echo 'phar stub'; __HALT_COMPILER();");
""")
            archive = approved / "package.phar"
            subprocess.run([php, "-n", "-d", "phar.readonly=0", builder, archive], check=True, timeout=15)
            raw = subprocess.run([php, "-n", archive], check=True, capture_output=True, text=True, timeout=15)
            assert raw.stdout == "phar stub" and not raw.stderr, (raw.stdout, raw.stderr)
            exit_code, output, errors = run(archive, ini=cache)
            assert exit_code != 0 and not output and "non_file_code_source" in errors, (output, errors)
            wrapper_reader = approved / "archive_reader.php"
            wrapper_reader.write_text(r"""<?php
try { require 'phar://' . __DIR__ . '/package.phar/entry.php'; }
catch (SuhosinNg\Violation $error) { echo $error->reason; }
""")
            exit_code, output, errors = run(wrapper_reader, ini=cache)
            assert exit_code == 0 and output == "non_file_code_source", (output, errors)
            print("Code provenance: denied archive stub and member paths with the native Phar module")

        if engine:
            expected = 'bool(true)\nbool(false)\nstring(13) "data-readable"\ndynamic_string_denied\n'
            for flags in ({}, cache, cache | {"opcache.jit": "function", "opcache.jit_buffer_size": "16M"}):
                result, out, err = run(approved / "p2.php", ini=flags)
                assert result == 0 and out == expected, (result, out, err)
        if php_fpm:
            verify_fpm(php_fpm, extension, policy, approved, outside, writable,
                       shell_free + "preloaded " + denied + "code_outside_roots not-cached warm main ", root_master, engine)

        set_policy(writable)
        exit_code, output, errors = run(approved / "main.php")
        assert exit_code != 0 and not output and "immutable for the PHP identity" in errors, (output, errors)
        print("Code provenance: immutable roots, aliases, CLI entry, prepend/append, includes, warmed OPcache and preload")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("php", type=Path)
    parser.add_argument("extension", type=Path)
    parser.add_argument("--fpm", type=Path)
    parser.add_argument("--engine", action="store_true", help="Use the patched engine code admission API")
    parser.add_argument("--root-master", action="store_true", help="Run the FPM master as namespace root")
    parser.add_argument("--in-user-namespace", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not args.in_user_namespace:
        command = [
            "unshare", "--user", "--map-root-user", "--map-auto", "--fork",
            sys.executable, os.fspath(Path(__file__).resolve()), os.fspath(args.php.resolve()),
            os.fspath(args.extension.resolve()), "--in-user-namespace",
        ]
        if args.fpm:
            command.extend(["--fpm", os.fspath(args.fpm.resolve())])
            if args.root_master:
                command.append("--root-master")
        if args.engine:
            command.append("--engine")
        os.execvp("unshare", command)
    verify(args.php.resolve(), args.extension.resolve(), args.fpm.resolve() if args.fpm else None, args.root_master, args.engine)
