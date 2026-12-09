#!/usr/bin/env python3
"""Check suhosin-ng native form budgets with real FastCGI request boundaries."""

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


sys.dont_write_bytecode = True
sys.path.insert(0, os.fspath(Path(__file__).resolve().parents[1]))
from fpm import request


BUDGET = {
    "query_raw_bytes": 64,
    "cookie_raw_bytes": 32,
    "body_raw_bytes": 400,
    "get": {"fields": 4, "name_bytes": 16, "value_bytes": 8, "decoded_bytes": 20, "depth": 2},
    "cookie": {"fields": 2, "name_bytes": 8, "value_bytes": 6, "depth": 1},
    "post": {"fields": 3, "name_bytes": 12, "value_bytes": 10, "decoded_bytes": 24, "depth": 2},
    "duplicate_scalar_paths": "deny",
    "scalar_array_collisions": "deny",
}

ENTRY = r"""<?php
$reply = ['worker' => getmypid(), 'get' => $_GET, 'cookie' => $_COOKIE, 'post' => $_POST];
$reply['cache_hits'] = function_exists('opcache_get_status')
    ? (opcache_get_status(false)['opcache_statistics']['hits'] ?? 0) : 0;
if ($_SERVER['REQUEST_METHOD'] === 'POST' && $_FILES) {
    $reply['files'] = array_map(static fn($v) => ['size' => $v['size'], 'error' => $v['error']], $_FILES);
    if (isset($_GET['again'])) {
        $original = reset($_FILES)['tmp_name'];
        $before = is_uploaded_file($original);
        try {
            request_parse_body();
        } catch (SuhosinNg\Violation $error) {
            $reply['repeat_failure'] = $error->reason;
        }
        $reply['original_upload'] = [$before, is_uploaded_file($original)];
    }
}
if ($_SERVER['REQUEST_METHOD'] === 'PUT') {
    $_POST['sentinel'] = 'kept';
    $_FILES['sentinel'] = 'kept';
    $opts = match ($_GET['option'] ?? '') {
        'strict' => ['max_input_vars' => 1],
        'size' => ['post_max_size' => 2],
        'parts' => ['max_multipart_body_parts' => 1],
        'files' => ['max_file_uploads' => 1],
        'filebytes' => ['upload_max_filesize' => 2],
        'loose' => ['max_input_vars' => 999, 'post_max_size' => 9999,
            'max_multipart_body_parts' => 999, 'max_file_uploads' => 999, 'upload_max_filesize' => 9999],
        default => [],
    };
    try {
        $reply['parsed'] = request_parse_body($opts);
    } catch (SuhosinNg\Violation $error) {
        $reply['failure'] = [$error::class, $error->ruleId, $error->reason];
        $reply['pending_uploads'] = count(glob(ini_get('upload_tmp_dir') . '/php*'));
    }
    $reply['restored'] = [$_POST, $_FILES];
}
echo json_encode($reply, JSON_THROW_ON_ERROR);
"""


@contextmanager
def worker(fpm, extension, scratch, budget, observe, synthetic_reader=None, ini_options=None, profile="engine"):
    scratch.mkdir()
    uploads = scratch / "uploads"
    uploads.mkdir()
    entry = scratch / "request.php"
    entry.write_text(ENTRY)
    config = scratch / "fpm.conf"
    socket = scratch / "socket"
    eventlog = scratch / "events.log"
    policy = scratch / "policy.json"
    frozen = {"schema_version": 1, "profile": profile, "code": {"dynamic_strings": "deny"},
              "events": {"max_per_request": 32}, "http_input": budget}
    policy.write_text(json.dumps(frozen))
    ini = scratch / "php.ini"
    mode = "observe" if observe else "enforce"
    settings = f"zend_extension={synthetic_reader}\n" if synthetic_reader else ""
    ini.write_text(settings + f"zend_extension={extension}\nsuhosin-ng.policy_file={policy}\n"
                   f"suhosin-ng.mode={mode}\nfastcgi.logging=0\nupload_tmp_dir={uploads}\n"
                   "session.upload_progress.enabled=0\n"
                   + "".join(f"{key}={value}\n" for key, value in (ini_options or {}).items()))
    config.write_text(f"[global]\ndaemonize=no\nerror_log={scratch / 'fpm.log'}\n"
                      f"[fixture]\nlisten={socket}\npm=static\npm.max_children=1\n")
    env = os.environ | {"PHP_INI_SCAN_DIR": ""}
    env.pop("PHPRC", None)
    with eventlog.open("wb") as logs, subprocess.Popen(
        [fpm, "-y", config, "-c", ini, "-F"], env=env, stdout=subprocess.DEVNULL, stderr=logs,
    ) as child:
        try:
            def invoke(query="", cookie="", body=b"", method="GET",
                       content="application/x-www-form-urlencoded", synthetic=False):
                offset = eventlog.stat().st_size
                params = {"QUERY_STRING": query, "HTTP_COOKIE": cookie, "REQUEST_METHOD": method}
                if method in ("PUT", "POST"):
                    params |= {"CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": content}
                if synthetic:
                    params["HTTP_X_SUHOSIN_TEST_READER"] = "synthetic"
                headers, payload, errors = request(str(socket), entry, child, raw=True, extra_params=params, body=body)
                assert not errors, errors
                with eventlog.open() as messages:
                    messages.seek(offset)
                    events = [json.loads(line) for line in messages if line.startswith("{")]
                return headers, payload, events

            yield invoke
        except BaseException:
            print(eventlog.read_text(), file=sys.stderr)
            logfile = scratch / "fpm.log"
            if logfile.exists():
                print(logfile.read_text(), file=sys.stderr)
            raise
        finally:
            child.terminate()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()


def allowed(result):
    headers, payload, events = result
    assert b"Status:" not in headers and not events, (headers, payload, events)
    return json.loads(payload)


def rejected(result, status, reason):
    headers, payload, events = result
    assert f"Status: {status}".encode() in headers, (headers, payload, events)
    assert payload == b"Request input rejected.\n", payload
    assert [event["reason"] for event in events] == [reason], events
    assert events[0]["decision"] == "deny" and events[0]["phase"] == "request_startup", events


def explicit_rejection(result, reason, rule="http_input.post"):
    headers, payload, events = result
    assert b"Status:" not in headers, (headers, payload, events)
    response = json.loads(payload)
    assert response["failure"] == ["SuhosinNg\\Violation", rule, reason], response
    assert "parsed" not in response and response["pending_uploads"] == 0, response
    assert response["restored"] == [{"sentinel": "kept"}, {"sentinel": "kept"}], response
    assert [event["reason"] for event in events] == [reason] and events[0]["operation"] == "request_parse_body", events
    return response


def verify(fpm, extension, php_config, measurements=False):
    with tempfile.TemporaryDirectory(prefix="suhosin-forms-") as directory:
        root = Path(directory)
        with worker(fpm, extension, root / "enforce", BUDGET, False) as http:
            initial = allowed(http(query="a[]=%41&a[]=2", cookie="safe=coffee"))
            assert initial["get"] == {"a": ["A", "2"]} and initial["cookie"] == {"safe": "coffee"}
            raw = http(query="a=" + "x" * 63)
            rejected(raw, 413, "raw_bytes_exceeded")
            if measurements:
                [event] = raw[2]
                assert (event["limit"], event["observed"], event["source"]) == (64, 65, None), event
            rejected(http(cookie="a=" + "x" * 31), 413, "raw_bytes_exceeded")
            rejected(http(query="a=1&b=2&c=3&d=4&e=5"), 413, "field_count_exceeded")
            rejected(http(cookie="=skip; a=1; b=2"), 413, "field_count_exceeded")
            rejected(http(query="a.%62=1&a_b=2"), 400, "normalized_path_collision")
            rejected(http(query="%61=1&a=2"), 400, "normalized_path_collision")
            rejected(http(query="a[0]=1&a[0]=2"), 400, "duplicate_scalar_path")
            rejected(http(query="a[]=1&a[0]=2"), 400, "normalized_path_collision")
            rejected(http(cookie="a.b=x; a_b=y"), 400, "normalized_path_collision")
            assert allowed(http(query="a[01]=1&a[1]=2"))["get"] == {"a": {"01": "1", "1": "2"}}
            rejected(http(query="a=1&a[]=2"), 400, "scalar_array_collision")
            rejected(http(query="a[]=2&a=1"), 400, "scalar_array_collision")
            rejected(http(query="a[b][c]=1"), 413, "depth_exceeded")
            rejected(http(query="abcdefghijklmnopq=x"), 413, "name_bytes_exceeded")
            rejected(http(query="a=" + "%41" * 9), 413, "value_bytes_exceeded")
            rejected(http(query="a=12345678&b=12345678&c=12"), 413, "decoded_bytes_exceeded")

            post = allowed(http(body=b"go[]=a&go[]=%62", method="POST"))
            assert post["post"] == {"go": ["a", "b"]}, post
            rejected(http(body=b"a=1&a=2", method="POST"), 400, "duplicate_scalar_path")
            rejected(http(body=b"a=1&%61=2", method="POST"), 400, "normalized_path_collision")
            rejected(http(body=b"same[one]=1&same[one]=2", method="POST"), 400, "duplicate_scalar_path")
            explicit_rejection(http(body=b"a.b=1&a_b=2", method="PUT"), "normalized_path_collision")
            rejected(http(body=b"x=" + b"v" * 399, method="POST"), 413, "raw_bytes_exceeded")
            rejected(http(body=b"a=1&b=2&c=3&d=4", method="POST"), 413, "field_count_exceeded")

            ok = allowed(http(body=b"x=%41", method="PUT"))
            assert ok["parsed"] == [{"x": "A"}, []], ok
            assert ok["restored"] == [{"sentinel": "kept"}, {"sentinel": "kept"}], ok
            strict = http(query="option=strict", body=b"a=1&b=2", method="PUT")
            explicit_rejection(strict, "field_count_exceeded")
            if measurements:
                [event] = strict[2]
                source = "sha256:" + hashlib.sha256(os.fsencode(root / "enforce/request.php")).hexdigest()
                assert (event["limit"], event["observed"], event["source"]) == (1, 2, source), event
            explicit_rejection(http(query="option=size", body=b"a=1", method="PUT"), "raw_bytes_exceeded")
            explicit_rejection(http(query="option=loose", body=b"a=1&b=2&c=3&d=4", method="PUT"), "field_count_exceeded")
            explicit_rejection(http(query="option=loose", body=b"x=" + b"v" * 399, method="PUT"), "raw_bytes_exceeded")

            good_multipart = b'--p3\r\nContent-Disposition: form-data; name="x"\r\n\r\n1234567890\r\n--p3--\r\n'
            content = "multipart/form-data; boundary=p3"
            assert allowed(http(body=good_multipart, content=content, method="POST"))["post"] == {"x": "1234567890"}
            over_multipart = good_multipart.replace(b"1234567890", b"01234567890")
            rejected(http(body=over_multipart, content=content, method="POST"), 413, "value_bytes_exceeded")
            explicit_rejection(http(body=over_multipart, content=content, method="PUT"), "value_bytes_exceeded")
            file = (b'--p3\r\nContent-Disposition: form-data; name="file"; filename="note.txt"\r\n'
                    b'Content-Type: text/plain\r\n\r\nsome test data\r\n')
            explicit_rejection(http(body=file + over_multipart, content=content, method="PUT"), "value_bytes_exceeded")
            repeated = allowed(http(query="again=1", body=file + b"--p3--\r\n", content=content, method="POST"))
            assert repeated["original_upload"] == [True, True], repeated
            assert allowed(http(query="a=1"))["worker"] == initial["worker"]
        print("P3 form budgets: raw/decoded limits, shape, post fields, both explicit formats and upload cleanup")

        with worker(fpm, extension, root / "observe", BUDGET, True) as http:
            headers, payload, events = http(query="a[]=2&a=1", cookie="a=1; a=2")
            assert b"Status:" not in headers and json.loads(payload)["get"] == {"a": "1"}, (headers, payload)
            assert json.loads(payload)["cookie"] == {"a": "1"}, payload
            assert {event["reason"] for event in events} == {"scalar_array_collision", "duplicate_scalar_path"}, events
            assert all(event["decision"] == "would_deny" for event in events), events
            headers, payload, events = http(body=b"a=12345678901", method="PUT")
            assert b"Status:" not in headers and json.loads(payload)["parsed"] == [{"a": "12345678901"}, []]
            assert [event["reason"] for event in events] == ["value_bytes_exceeded"], events
            if measurements:
                [event] = events
                assert (event["limit"], event["observed"], event["decision"]) == (10, 11, "would_deny"), event
                assert "12345678901" not in json.dumps(event), event
        print("P3 form budgets: observe logged the decisions and retained native parse results")

        with worker(fpm, extension, root / "zero", {"get": {"value_bytes": 0, "depth": None}}, False) as http:
            assert allowed(http(query="empty"))["get"] == {"empty": ""}
            rejected(http(query="not=0"), 413, "value_bytes_exceeded")
        print("P3 form budgets: zero is a hard limit and null leaves PHP's limit unchanged")
        if php_config:
            reader = root / "reader.so"
            compiler = shlex.split(os.environ.get("CC", "cc"))
            includes = shlex.split(subprocess.check_output([php_config, "--includes"], text=True))
            subprocess.run([*compiler, "-Wall", "-Wextra", "-Wno-unused-parameter",
                            *includes, "-fPIC", "-shared", Path(__file__).with_name("reader.c"), "-o", reader],
                           check=True, timeout=30)
            with worker(fpm, extension, root / "transport", {"body_raw_bytes": 3}, False, reader) as http:
                assert allowed(http(body=b"a=x", method="POST"))["post"] == {"a": "x"}
                rejected(http(body=b"x", method="POST", synthetic=True), 413, "raw_bytes_exceeded")
                rejected(http(body=b"x", method="POST", content="multipart/form-data; boundary=p3",
                              synthetic=True), 413, "raw_bytes_exceeded")
                explicit_rejection(http(body=b"x", method="PUT", synthetic=True), "raw_bytes_exceeded")
            print("P3 form budgets: actual SAPI data was bounded independently of Content-Length")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fpm", type=Path)
    parser.add_argument("extension", type=Path)
    parser.add_argument("--php-config", type=Path)
    parser.add_argument("--measurements", action="store_true", help="Require the optional event measurement ABI")
    args = parser.parse_args()
    verify(args.fpm.resolve(), args.extension.resolve(), args.php_config.resolve() if args.php_config else None,
           args.measurements)
