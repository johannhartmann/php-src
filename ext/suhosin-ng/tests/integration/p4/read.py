#!/usr/bin/env python3
"""Verify the P4 read policy through public and native PHP parsers."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


PHP = r"""<?php
error_reporting(E_ALL & ~E_DEPRECATED);
$GLOBALS['effects'] = [];
class P4Probe {
    public function __wakeup(): void { $GLOBALS['effects'][] = 'wakeup'; }
}
class P4Custom implements Serializable {
    public function serialize(): string { return 'abc'; }
    public function unserialize(string $data): void { $GLOBALS['effects'][] = 'custom:' . $data; }
}
enum P4Enum { case Sample; }
spl_autoload_register(static function ($class) { $GLOBALS['effects'][] = 'autoload:' . $class; });

function evaluate(callable $fn): array {
    $GLOBALS['effects'] = [];
    try {
        $value = $fn();
        $result = ['value' => is_object($value) ? get_class($value) : $value];
    } catch (SuhosinNg\Violation $error) {
        $result = ['denial' => [$error::class, $error->ruleId, $error->reason]];
    }
    $result['effects'] = $GLOBALS['effects'];
    return $result;
}
$result = match ($argv[1]) {
    'objects' => [
        'object' => evaluate(static fn() => unserialize(serialize(new P4Probe))),
        'custom' => evaluate(static fn() => unserialize('C:8:"P4Custom":3:{abc}')),
        'enum' => evaluate(static fn() => unserialize(serialize(P4Enum::Sample))),
        'incomplete' => evaluate(static fn() => unserialize('O:9:"P4Missing":0:{}', ['allowed_classes' => false])),
        'autoload' => evaluate(static fn() => unserialize('O:9:"P4Missing":0:{}')),
        'native' => evaluate(static function () {
            $saved = (new ArrayObject([new P4Probe]))->serialize();
            $target = new ArrayObject([]);
            $target->unserialize($saved);
            return get_class($target[0]);
        }),
        'data' => evaluate(static fn() => unserialize('a:1:{s:1:"k";i:7;}')),
    ],
    'ipc' => [
        'message' => evaluate(static function () {
            $queue = msg_get_queue(0, 0600);
            try {
                msg_send($queue, 1, new P4Probe);
                msg_receive($queue, 0, $type, 4096, $output, true, MSG_IPC_NOWAIT);
                return $output;
            } finally { msg_remove_queue($queue); }
        }),
        'shared' => evaluate(static function () {
            $memory = shm_attach(0, 4096, 0600);
            try {
                shm_put_var($memory, 1, new P4Probe);
                return shm_get_var($memory, 1);
            } finally { shm_remove($memory); shm_detach($memory); }
        }),
    ],
    'depth' => [
        'flat' => evaluate(static fn() => unserialize('i:7;')),
        'empty' => evaluate(static fn() => unserialize('a:0:{}')),
        'nested' => evaluate(static fn() => unserialize('a:1:{i:0;i:1;}', ['max_depth' => 999])),
        'autoload' => evaluate(static fn() => unserialize('O:9:"P4Missing":1:{s:1:"k";i:3;}')),
    ],
    'elements' => [
        'full' => evaluate(static fn() => unserialize('a:1:{s:1:"k";i:7;}')),
        'keys' => evaluate(static fn() => unserialize('a:2:{s:1:"k";i:7;s:1:"k";i:8;}')),
        'reference' => evaluate(static function () {
            $decoded = unserialize('a:2:{i:0;s:1:"v";i:1;R:2;}');
            $decoded[0] = 'changed';
            return $decoded[1];
        }),
    ],
    'delayed' => evaluate(static fn() => unserialize('a:2:{i:0;O:7:"P4Probe":0:{}i:1;a:1:{i:0;i:5;}}')),
    'bytes' => [
        'at' => evaluate(static fn() => unserialize('i:7;')),
        'over' => evaluate(static fn() => unserialize('i:77;')),
    ],
};
echo json_encode($result, JSON_THROW_ON_ERROR), "\n";
"""

SESSION = r"""<?php
class P4SessionValue {
    public function __wakeup(): void { $GLOBALS['callbacks']++; }
}
$GLOBALS['callbacks'] = 0;
session_id('fixture');
$mode = $argv[1] ?? ($_GET['mode'] ?? 'start');
if ($mode === 'prepare') {
    session_start();
    $_SESSION['first'] = 'kept on disk';
    $_SESSION['value'] = $argv[2] === 'object' ? new P4SessionValue : 7;
    session_write_close();
    exit;
}
$stored = file_get_contents(session_save_path() . '/sess_fixture');
if ($mode === 'explicit') {
    session_id('other');
    session_start();
    $_SESSION['prior'] = 'unchanged';
}
try {
    $return = $mode === 'explicit' ? session_decode($stored) : session_start();
    $result = ['return' => $return, 'value' => isset($_SESSION['value']) && is_object($_SESSION['value'])
        ? get_class($_SESSION['value']) : ($_SESSION['value'] ?? null)];
} catch (SuhosinNg\Violation $e) {
    $result = ['denial' => [$e::class, $e->ruleId, $e->reason]];
}
$result['active'] = session_status() === PHP_SESSION_ACTIVE;
$result['prior'] = $_SESSION['prior'] ?? null;
$result['first'] = $_SESSION['first'] ?? null;
$result['callbacks'] = $GLOBALS['callbacks'];
$result['worker'] = getmypid();
$result['unchanged'] = $stored === file_get_contents(session_save_path() . '/sess_fixture');
if (session_status() === PHP_SESSION_ACTIVE) {
    session_abort();
}
echo json_encode($result, JSON_THROW_ON_ERROR), "\n";
"""


def verify_fpm(fpm, stock, module, root, entry):
    sys.dont_write_bytecode = True
    sys.path.insert(0, os.fspath(Path(__file__).resolve().parents[1]))
    from fpm import request

    work = root / "fpm"
    work.mkdir()
    sock = work / "listen"
    policy = work / "policy.json"
    policy.write_text(json.dumps({
        "schema_version": 1, "profile": "engine", "code": {"dynamic_strings": "deny"},
        "unserialize": {"public_call": "deny", "native_parser": {"object_values": "deny"}},
        "events": {"max_per_request": 32},
    }))
    runtime = ["session.cache_limiter=", "session.use_cookies=0", "session.use_strict_mode=0",
               f"session.save_path={work}", "session.serialize_handler=php_serialize", "session.gc_probability=0"]
    ini = work / "php.ini"
    ini.write_text(f"zend_extension={module}\nsuhosin-ng.policy_file={policy}\nfastcgi.logging=0\n"
                   + "\n".join(runtime) + "\n")
    config = work / "fpm.conf"
    config.write_text(f"[global]\ndaemonize=no\nerror_log={work / 'fpm.log'}\n"
                      f"[fixture]\nlisten={sock}\npm=static\npm.max_children=1\n")
    env = os.environ | {"PHP_INI_SCAN_DIR": ""}
    env.pop("PHPRC", None)
    flags = [value for flag in runtime for value in ("-d", flag)]

    def prepare(value):
        subprocess.run([stock, "-n", *flags, entry, "prepare", value], check=True, timeout=15)

    prepare("scalar")
    with (work / "events").open("w+b") as logs, subprocess.Popen(
        [fpm, "-y", config, "-c", ini, "-F"], env=env, stdout=subprocess.DEVNULL, stderr=logs,
    ) as child:
        try:
            def invoke(mode):
                result = request(str(sock), entry, child, raw=True, extra_params={"QUERY_STRING": f"mode={mode}"})
                headers, payload, errors = result
                assert not errors and b"Status:" not in headers, result
                return json.loads(payload)

            clean = invoke("start")
            assert clean["active"] and clean["value"] == 7, clean
            prepare("object")
            previous = (work / "sess_fixture").read_bytes()
            for mode in ("start", "explicit"):
                refused = invoke(mode)
                assert refused["denial"] == ["SuhosinNg\\Violation", "unserialize.native_parser", "object_value_denied"]
                assert refused["worker"] == clean["worker"] and refused["unchanged"] and refused["callbacks"] == 0, refused
                assert refused["active"] == (mode == "explicit")
                assert previous == (work / "sess_fixture").read_bytes()
            prepare("scalar")
            recovered = invoke("start")
            assert recovered["worker"] == clean["worker"] and recovered["value"] == 7, recovered
            logs.seek(0)
            events = [json.loads(line) for line in logs.read().splitlines() if line.startswith(b"{")]
            assert len(events) == 2 and len({event["request_id"] for event in events}) == 2, events
        finally:
            child.terminate()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
    print("P4 FPM: the same worker serves valid sessions before and after read refusals")


def verify(php, stock, extension, fpm, native_extras):
    with tempfile.TemporaryDirectory(prefix="suhosin-p4-read-") as directory:
        root = Path(directory)
        case = root / "case.php"
        case.write_text(PHP)
        sessions = root / "sessions.php"
        sessions.write_text(SESSION)
        policy = root / "policy.json"

        def run(script, kind, options, mode="enforce", ini=(), extra=(), binary=php):
            policy.write_text(json.dumps({
                "schema_version": 1, "profile": "engine", "code": {"dynamic_strings": "deny"},
                "unserialize": {"public_call": "allow", "input_bytes": 100000, "native_parser": options},
                "events": {"max_per_request": 32},
            }))
            flags = [value for flag in ini for value in ("-d", flag)]
            child = subprocess.run([binary, "-n", "-d", f"zend_extension={extension}", "-d", f"suhosin-ng.policy_file={policy}",
                                    "-d", f"suhosin-ng.mode={mode}", *flags, script, kind, *extra],
                                   text=True, capture_output=True, timeout=15)
            assert child.returncode == 0, (child.returncode, child.stdout, child.stderr)
            assert all(line.startswith("{") for line in child.stderr.splitlines()), child.stderr
            return json.loads(child.stdout), [json.loads(line) for line in child.stderr.splitlines()]

        def denial(outcome, reason, effects=()):
            assert outcome["denial"] == ["SuhosinNg\\Violation", "unserialize.native_parser", reason], outcome
            if "effects" in outcome:
                assert outcome["effects"] == list(effects), outcome

        values, events = run(case, "objects", {"object_values": "deny"})
        for name in ("object", "custom", "enum", "incomplete", "autoload", "native"):
            denial(values[name], "object_value_denied")
        assert values["data"] == {"value": {"k": 7}, "effects": []}, values
        assert [event["operation"] for event in events] == ["unserialize"] * 5 + ["native_unserialize"], events

        values, events = run(case, "objects", {"object_values": "deny"}, "observe")
        assert values["object"] == {"value": "P4Probe", "effects": ["wakeup"]}, values
        assert values["custom"] == {"value": "P4Custom", "effects": ["custom:abc"]}, values
        assert values["enum"] == {"value": "P4Enum", "effects": []}, values
        assert values["incomplete"] == {"value": "__PHP_Incomplete_Class", "effects": []}, values
        assert values["autoload"]["effects"] == ["autoload:P4Missing"], values
        assert all(event["decision"] == "would_deny" for event in events), events
        print("P4 objects: public and SPL paths rejected object tokens without autoload or deserializers")

        values, events = run(case, "depth", {"depth": 0})
        assert values["flat"]["value"] == 7 and values["empty"]["value"] == [], values
        denial(values["nested"], "data_depth_exceeded")
        denial(values["autoload"], "data_depth_exceeded")
        values, events = run(case, "elements", {"elements": 3})
        assert values["full"]["value"] == {"k": 7}, values
        for name in ("keys", "reference"):
            denial(values[name], "data_elements_exceeded")
        values, events = run(case, "elements", {"elements": 5})
        assert values["reference"]["value"] == "changed", values
        assert values["keys"]["value"] == {"k": 8}, values
        values, events = run(case, "delayed", {"elements": 6})
        denial(values, "data_elements_exceeded")
        values, events = run(case, "bytes", {"input_bytes": 4})
        assert values["at"]["value"] == 7, values
        denial(values["over"], "data_bytes_exceeded")
        print("P4 limits: exact byte/depth/token boundaries, keys, references and delayed-hook cleanup")

        for serializer in ("php_serialize", "php", "php_binary"):
            saved = root / serializer
            saved.mkdir()
            ini = (f"session.save_path={saved}", f"session.serialize_handler={serializer}",
                   "session.use_cookies=0", "session.cache_limiter=", "session.gc_probability=0", "session.use_strict_mode=0")
            flags = [value for flag in ini for value in ("-d", flag)]
            fixture = saved / "sess_fixture"
            subprocess.run([stock, "-n", *flags, sessions, "prepare", "object"], check=True, timeout=15)
            raw = fixture.read_bytes()
            for source in ("start", "explicit"):
                values, events = run(sessions, source, {"object_values": "deny"}, ini=ini)
                denial(values, "object_value_denied")
                assert values["unchanged"] and values["callbacks"] == 0 and values["first"] is None, values
                assert values["active"] == (source == "explicit"), values
                assert values["prior"] == ("unchanged" if source == "explicit" else None), values
                assert [event["operation"] for event in events] == ["session_decode"], events
                assert fixture.read_bytes() == raw
            values, events = run(sessions, "start", {"object_values": "deny"}, "observe", ini)
            assert values["value"] == "P4SessionValue" and values["callbacks"] == 1 and values["active"], values
            assert [event["decision"] for event in events] == ["would_deny"], events
            values, events = run(sessions, "start", {"input_bytes": len(raw) - 1}, ini=ini)
            denial(values, "data_bytes_exceeded")
            assert values["callbacks"] == 0 and fixture.read_bytes() == raw, values
            subprocess.run([stock, "-n", *flags, sessions, "prepare", "scalar"], check=True, timeout=15)
            values, events = run(sessions, "start", {"object_values": "deny"}, ini=ini)
            assert values["value"] == 7 and values["active"] and not events, (values, events)
        print("P4 session reads: all built-in serializers, no disk writes or partial state on refusal")
        if fpm:
            verify_fpm(fpm, stock, extension, root, sessions)
        if native_extras:
            values, events = run(case, "ipc", {"object_values": "deny"}, binary=native_extras)
            for outcome in values.values():
                denial(outcome, "object_value_denied")
            assert [event["operation"] for event in events] == ["native_unserialize"] * 2, events
            print("P4 native data: private IPC message and memory readers preserve the typed denial")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("php", type=Path)
    parser.add_argument("stock", type=Path)
    parser.add_argument("extension", type=Path)
    parser.add_argument("--fpm", type=Path)
    parser.add_argument("--native-extras", type=Path, help="Patched CLI built with sysvmsg and sysvshm")
    args = parser.parse_args()
    verify(args.php.resolve(), args.stock.resolve(), args.extension.resolve(),
           args.fpm.resolve() if args.fpm else None, args.native_extras.resolve() if args.native_extras else None)
