#!/usr/bin/env python3
"""Check that the P4 session writer has the same contract as the reader."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


SESSION = r"""<?php
class Storage implements SessionHandlerInterface, SessionIdInterface, SessionUpdateTimestampHandlerInterface {
    public function open(string $path, string $name): bool { return true; }
    public function close(): bool { $this->record('close'); return true; }
    public function read(string $id): string { return file_get_contents(session_save_path() . '/saved'); }
    public function write(string $id, string $data): bool {
        $this->record('write');
        return file_put_contents(session_save_path() . '/saved', $data) !== false;
    }
    public function destroy(string $id): bool { $this->record('destroy'); return true; }
    public function gc(int $max_lifetime): int|false { return 0; }
    public function create_sid(): string { return 'rotated'; }
    public function validateId(string $id): bool { return true; }
    public function updateTimestamp(string $id, string $data): bool { $this->record('touch'); return true; }
    public function record(string $call): void {
        file_put_contents(session_save_path() . '/calls', "$call\n", FILE_APPEND);
    }
}
class SessionValue {
    public function __serialize(): array {
        (new Storage)->record('serialize');
        return ['n' => 7];
    }
}
class ThrowingValue {
    public function __serialize(): array {
        (new Storage)->record('serialize');
        throw new LogicException('native exception');
    }
}
class SleepValue {
    public int $n = 7;
    public function __sleep(): array {
        (new Storage)->record('sleep');
        return ['n'];
    }
}
class PlainValue { public int $n = 7; }
enum SessionEnum { case Sample; }

$kind = $argv[1] ?? $_GET['kind'];
$operation = $argv[2] ?? $_GET['operation'];
$storage = new Storage;
session_set_save_handler($storage, $operation === 'registered');
session_id('fixture');
session_start();

switch ($kind) {
    case 'seed':
        $_SESSION = ['seed' => 7];
        break;
    case 'references':
        $value = ['key' => 'text'];
        $_SESSION = ['value' => [&$value, &$value], 'control' => true];
        break;
    case 'object':
        $value = new SessionValue;
        $_SESSION['value'] = ['nested' => [&$value, &$value]];
        break;
    case 'throwing':
        $_SESSION['value'] = new ThrowingValue;
        break;
    case 'objects_allowed':
        $_SESSION['value'] = [new SessionValue, new PlainValue, new SleepValue, SessionEnum::Sample];
        break;
    case 'bytes':
        $_SESSION['value'] = str_repeat('b', 64);
        break;
    case 'key':
        $_SESSION[str_repeat('k', 72)] = 1;
        break;
    case 'depth':
        $_SESSION['value'] = [[7]];
        break;
    case 'elements':
        $_SESSION['value'] = [1, 2, 3];
        break;
}
$result = ['worker' => getmypid()];
try {
    $result['return'] = match ($operation) {
        'explicit' => session_write_close(),
        'alias' => session_commit(),
        'encode' => base64_encode(session_encode()),
        'rotate' => session_regenerate_id(false),
        'shutdown', 'registered' => null,
        'abort' => session_abort(),
    };
} catch (SuhosinNg\Violation $e) {
    $result['denial'] = [$e::class, $e->ruleId, $e->reason];
} catch (LogicException $e) {
    $result['exception'] = $e->getMessage();
}
$result['active'] = session_status() === PHP_SESSION_ACTIVE;
$result['seed'] = $_SESSION['seed'] ?? null;
$result['value'] = isset($_SESSION['value']);
if ($kind === 'inspect') {
    $result['roundtrip'] = array_column($_SESSION['value'], 'key');
    $_SESSION['value'][0]['key'] = 'updated';
    $result['reference_preserved'] = $_SESSION['value'][1]['key'] === 'updated';
}
if ($result['active'] && !in_array($operation, ['shutdown', 'registered'], true)) {
    session_abort();
}
echo json_encode($result, JSON_THROW_ON_ERROR), "\n";
"""


def runtime(root, serializer):
    return ["session.cache_limiter=", "session.use_cookies=0", "session.use_strict_mode=0",
            "session.gc_probability=0", "session.lazy_write=1", f"session.save_path={root}",
            f"session.serialize_handler={serializer}"]


def policy(path, settings):
    path.write_text(json.dumps({
        "schema_version": 1, "profile": "engine", "code": {"dynamic_strings": "deny"},
        "unserialize": {"public_call": "deny", "native_parser": settings},
        "events": {"max_per_request": 32},
    }))


def refused(result, reason, active=False, seed=7):
    assert result["denial"] == ["SuhosinNg\\Violation", "unserialize.native_parser", reason], result
    assert result["active"] == active and result["seed"] == seed, result


def event_is(event, reason, decision="deny"):
    assert event["operation"] == "session_commit" and event["reason"] == reason, event
    assert event["decision"] == decision, event


def verify_cli(php, stock, extension, root, entry):
    saved = root / "saved"
    calls = root / "calls"
    config = root / "policy.json"

    def run(kind, op, settings=None, mode="enforce", seed=b""):
        saved.write_bytes(seed)
        calls.write_text("")
        args = [php if settings else stock, "-n", *flags]
        if settings:
            policy(config, settings)
            for ini in (f"zend_extension={extension}", f"suhosin-ng.policy_file={config}", f"suhosin-ng.mode={mode}"):
                args += ["-d", ini]
        result = subprocess.run([*args, entry, kind, op], text=True, capture_output=True, timeout=15)
        assert not result.returncode, result
        assert result.stdout.startswith("{"), result
        events = [json.loads(line) for line in result.stderr.splitlines()]
        return json.loads(result.stdout), saved.read_bytes(), calls.read_text().splitlines(), events

    for serializer in ("php_serialize", "php", "php_binary"):
        flags = [value for rule in runtime(root, serializer) for value in ("-d", rule)]
        initial = b"a:0:{}" if serializer == "php_serialize" else b""
        _, seed, callbacks, _ = run("seed", "explicit", seed=initial)
        assert callbacks == ["write", "close"], callbacks
        strict = {"object_values": "deny", "depth": 4, "input_bytes": 2048, "elements": 40}
        for op in ("explicit", "alias", "encode", "rotate", "shutdown", "registered"):
            result, disk, callbacks, events = run("object", op, strict, seed=seed)
            if op in ("shutdown", "registered"):
                assert result["active"] and result["return"] is None, result
            else:
                refused(result, "object_value_denied", op == "encode")
            assert result["value"] and disk == seed and callbacks == ["close"], (result, disk, callbacks)
            assert len(events) == 1, events
            event_is(events[0], "object_value_denied")
            assert events[0]["phase"] == ("shutdown" if op in ("shutdown", "registered") else "request")

        cases = [
            ("bytes", "input_bytes", "data_bytes_exceeded", 40),
            ("key", "input_bytes", "data_bytes_exceeded", 40),
            ("depth", "depth", "data_depth_exceeded", 1),
            ("elements", "elements", "data_elements_exceeded", 4),
        ]
        for kind, field, reason, limit in cases:
            result, disk, callbacks, events = run(kind, "explicit", strict | {field: limit}, seed=seed)
            refused(result, reason)
            assert disk == seed and callbacks == ["close"] and len(events) == 1, (disk, callbacks, events)
            event_is(events[0], reason)
            _, stock_bytes, stock_calls, _ = run(kind, "explicit", seed=seed)
            result, disk, callbacks, events = run(kind, "explicit", strict | {field: limit}, "observe", seed=seed)
            assert result["return"] and disk == stock_bytes and callbacks == stock_calls == ["write", "close"]
            assert len(events) == 1, events
            event_is(events[0], reason, "would_deny")

        result, disk, callbacks, events = run("unchanged", "explicit", strict, seed=seed)
        assert result["return"] and disk == seed and callbacks == ["touch", "close"] and not events
        stock_result, allowed, stock_calls, _ = run("references", "explicit", seed=seed)
        boundaries = strict | {"input_bytes": len(allowed), "depth": 3 if serializer == "php_serialize" else 2,
                               "elements": 11 if serializer == "php_serialize" else 8}
        result, disk, callbacks, events = run("references", "explicit", boundaries, seed=seed)
        assert result["return"] == stock_result["return"] and disk == allowed, (result, disk, allowed)
        assert callbacks == stock_calls == ["write", "close"] and not events, (callbacks, events)
        result, _, callbacks, events = run("inspect", "abort", boundaries, seed=disk)
        assert result["roundtrip"] == ['text'] * 2 and result["reference_preserved"], result
        assert callbacks == ["close"] and not events, (callbacks, events)

        _, stock_bytes, stock_calls, _ = run("object", "explicit", seed=seed)
        result, disk, callbacks, events = run("object", "explicit", strict, "observe", seed=seed)
        assert result["return"] and disk == stock_bytes and callbacks == stock_calls == ["serialize", "write", "close"]
        assert len(events) == 1, events
        event_is(events[0], "object_value_denied", "would_deny")
        _, stock_bytes, stock_calls, _ = run("objects_allowed", "explicit", seed=seed)
        result, disk, callbacks, events = run("objects_allowed", "explicit",
                                              strict | {"object_values": "allow"}, seed=seed)
        assert result["return"] and disk == stock_bytes and not events, (result, disk, events)
        assert callbacks == stock_calls == ["serialize", "sleep", "write", "close"]
        result, disk, callbacks, events = run("throwing", "encode", strict, "observe", seed=seed)
        assert result["exception"] == "native exception" and disk == seed and callbacks == ["serialize", "close"], result
        assert len(events) == 1, events
        event_is(events[0], "object_value_denied", "would_deny")
        print(f"P4 {serializer}: byte-exact round trip, all commits guarded, and observe preserves writes and exceptions")


def verify_fpm(fpm, stock, extension, root, entry):
    sys.dont_write_bytecode = True
    sys.path.insert(0, os.fspath(Path(__file__).resolve().parents[1]))
    from fpm import request

    work = root / "fpm"
    work.mkdir()
    sock = work / "listen"
    rules = work / "policy.json"
    ini = work / "php.ini"
    config = work / "fpm.conf"
    saved = work / "saved"
    calls = work / "calls"
    settings = runtime(work, "php_serialize")
    policy(rules, {"object_values": "deny"})
    ini.write_text(f"zend_extension={extension}\nsuhosin-ng.policy_file={rules}\nfastcgi.logging=0\n"
                   + "\n".join(settings) + "\n")
    config.write_text(f"[global]\ndaemonize=no\nerror_log={work / 'fpm.log'}\n"
                      f"[fixture]\nlisten={sock}\npm=static\npm.max_children=1\n")
    env = os.environ | {"PHP_INI_SCAN_DIR": ""}
    env.pop("PHPRC", None)
    flags = [value for flag in settings for value in ("-d", flag)]
    saved.write_bytes(b"a:0:{}")
    subprocess.run([stock, "-n", *flags, entry, "seed", "explicit"], check=True, timeout=15, capture_output=True)
    seed = saved.read_bytes()
    with (work / "events").open("w+b") as logs, subprocess.Popen(
        [fpm, "-y", config, "-c", ini, "-F"], env=env, stdout=subprocess.DEVNULL, stderr=logs,
    ) as child:
        try:
            def invoke(kind, op, expected):
                calls.write_text("")
                outcome = request(str(sock), entry, child, raw=True,
                                  extra_params={"QUERY_STRING": f"kind={kind}&operation={op}"})
                headers, payload, errors = outcome
                assert not errors and b"Status:" not in headers, outcome
                assert calls.read_text().splitlines() == expected, outcome
                return json.loads(payload)

            clean = invoke("unchanged", "explicit", ["touch", "close"])
            denied = invoke("object", "explicit", ["close"])
            refused(denied, "object_value_denied")
            late = invoke("object", "shutdown", ["close"])
            assert saved.read_bytes() == seed, saved.read_bytes()
            later = invoke("references", "explicit", ["write", "close"])
            assert later["return"] and len({case["worker"] for case in (clean, denied, late, later)}) == 1
            logs.seek(0)
            events = [json.loads(line) for line in logs.read().splitlines() if line.startswith(b"{")]
            assert len(events) == 2 and len({event["request_id"] for event in events}) == 2, events
            for event in events:
                event_is(event, "object_value_denied")
        finally:
            child.terminate()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
    print("P4 FPM: the same worker commits valid sessions before and after explicit and shutdown refusals")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("php", type=Path)
    parser.add_argument("stock", type=Path)
    parser.add_argument("extension", type=Path)
    parser.add_argument("--fpm", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suhosin-p4-write-") as directory:
        root = Path(directory)
        entry = root / "case.php"
        entry.write_text(SESSION)
        php, stock, extension = (path.resolve() for path in (args.php, args.stock, args.extension))
        verify_cli(php, stock, extension, root, entry)
        if args.fpm:
            verify_fpm(args.fpm.resolve(), stock, extension, root, entry)
