#!/usr/bin/env python3
"""Check suhosin-ng SAPI filters and upload events on unpatched PHP."""

import argparse
import json
from pathlib import Path
import sys
import tempfile

sys.dont_write_bytecode = True
from forms import allowed, explicit_rejection, worker
from multipart import CLOSE, CTYPE, upload


def rejected(result, reason):
    headers, payload, events = result
    assert b"Status: 413" in headers and payload == b"", (headers, payload, events)
    assert [event["reason"] for event in events] == [reason], events
    assert events[0]["decision"] == "deny" and events[0]["phase"] == "request_startup", events
    assert events[0]["profile"] == "extension", events


def verify(fpm, extension):
    limits = {
        "get": {"fields": 2, "decoded_bytes": 6},
        "cookie": {"value_bytes": 3},
        "post": {"fields": 2, "name_bytes": 3},
        "multipart": {"file_bytes": 3, "filename_bytes": 5},
    }
    with tempfile.TemporaryDirectory(prefix="suhosin-stock-input-") as directory:
        root = Path(directory)
        prepend = root / "prepend.php"
        marker = root / "prepend.log"
        prepend.write_text(f"<?php file_put_contents({json.dumps(str(marker))}, 'entered\\n', FILE_APPEND);")
        ini = {"auto_prepend_file": prepend, "opcache.enable": 1, "opcache.file_update_protection": 0}
        with worker(fpm, extension, root / "enforce", limits, False, ini_options=ini, profile="extension") as http:
            initial = allowed(http(query="a=123&b=4"))
            assert initial["get"] == {"a": "123", "b": "4"}
            warmed = allowed(http(query="x=1"))
            assert warmed["worker"] == initial["worker"] and warmed["cache_hits"] > 0, warmed
            assert marker.read_bytes() == b"entered\\nentered\\n", marker.read_bytes()
            fields = http(query="a=1&b=2&c=3")
            rejected(fields, "field_count_exceeded")
            [event] = fields[2]
            assert (event["limit"], event["observed"]) == (2, 3), event
            rejected(http(query="a=1234&b=1"), "decoded_bytes_exceeded")
            rejected(http(cookie="a=1234"), "value_bytes_exceeded")
            rejected(http(body=b"name=x", method="POST"), "name_bytes_exceeded")
            rejected(http(body=upload(b"x", b"four") + CLOSE, content=CTYPE, method="POST"), "multipart_file_bytes_exceeded")
            assert marker.read_bytes() == b"entered\\nentered\\n", marker.read_bytes()
            # An explicit parse starts only after the healthy request has entered its script.
            explicit_rejection(http(body=b"name=x", method="PUT"), "name_bytes_exceeded")
            explicit_rejection(http(body=upload(b"x", b"four") + CLOSE, content=CTYPE, method="PUT"),
                               "multipart_file_bytes_exceeded", rule="http_input.multipart")
            explicit_rejection(http(body=upload(b"x", b"xyz", b"longer.txt") + CLOSE, content=CTYPE, method="PUT"),
                               "multipart_filename_bytes_exceeded", rule="http_input.multipart")
            assert allowed(http(body=upload(b"x", b"xyz") + CLOSE, content=CTYPE,
                                method="POST"))["files"] == {"x": {"size": 3, "error": 0}}
            repeated = allowed(http(query="again=1", body=upload(b"x", b"xyz") + CLOSE,
                                    content=CTYPE, method="POST"))
            assert repeated["original_upload"] == [True, True], repeated
            assert allowed(http())["worker"] == initial["worker"]
        print("Stock HTTP adapters: field and upload denials, explicit cleanup, warm OPcache and prepend blocked")

        with worker(fpm, extension, root / "observe", limits, True, profile="extension") as http:
            headers, payload, events = http(body=upload(b"x", b"four") + CLOSE, content=CTYPE, method="POST")
            assert b"Status:" not in headers and json.loads(payload)["files"] == {"x": {"size": 4, "error": 0}}
            assert [event["reason"] for event in events] == ["multipart_file_bytes_exceeded"], events
            [event] = events
            assert (event["limit"], event["observed"], event["decision"]) == (3, 4, "would_deny"), event
        print("Stock HTTP adapters: observe retained the upload")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fpm", type=Path)
    parser.add_argument("extension", type=Path)
    args = parser.parse_args()
    verify(args.fpm.resolve(), args.extension.resolve())
