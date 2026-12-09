#!/usr/bin/env python3
"""Exercise multipart policy boundaries through both automatic and explicit PHP parsing."""

import argparse
import json
from pathlib import Path
import sys
import tempfile

sys.dont_write_bytecode = True
from forms import allowed, explicit_rejection, rejected, worker


CTYPE = "multipart/form-data; boundary=p3"
CLOSE = b"--p3--\r\n"
RULE = "http_input.multipart"


def part(headers, data):
    return b"--p3\r\n" + headers + b"\r\n\r\n" + data + b"\r\n"


def field(name, data=b"x"):
    return part(b'Content-Disposition: form-data; name="' + name + b'"', data)


def upload(name, data, filename=b"x.txt"):
    return part(b'Content-Disposition: form-data; name="' + name + b'"; filename="' + filename + b'"', data)


def explicit(http, body, reason, query=""):
    explicit_rejection(http(query=query, body=body, content=CTYPE, method="PUT"), reason, RULE)


def post(http, body, reason=None, status=413, content=CTYPE):
    result = http(body=body, content=content, method="POST")
    if reason:
        return rejected(result, status, reason)
    return allowed(result)


def verify(fpm, extension):
    with tempfile.TemporaryDirectory(prefix="suhosin-multipart-") as directory:
        root = Path(directory)
        with worker(fpm, extension, root / "parts", {"multipart": {"parts": 1}}, False) as http:
            assert post(http, field(b"f") + CLOSE)["post"] == {"f": "x"}
            discarded = part(b"X-Note: ignored", b"unassigned")
            post(http, discarded + field(b"f") + CLOSE, "multipart_parts_exceeded")
            explicit(http, field(b"a") + field(b"b") + CLOSE, "multipart_parts_exceeded", "option=loose")
        with worker(fpm, extension, root / "native-parts", {"multipart": {"parts": 3}}, False) as http:
            explicit(http, field(b"a") + field(b"b") + CLOSE, "multipart_parts_exceeded", "option=parts")

        with worker(fpm, extension, root / "files", {"multipart": {"files": 1}}, False) as http:
            assert post(http, upload(b"f", b"abc") + CLOSE)["files"] == {"f": {"size": 3, "error": 0}}
            post(http, upload(b"f", b"abc") + upload(b"empty", b"", b"") + CLOSE, "multipart_files_exceeded")
            explicit(http, upload(b"f", b"abc") + upload(b"g", b"xy") + CLOSE, "multipart_files_exceeded",
                     "option=loose")
        with worker(fpm, extension, root / "native-files", {"multipart": {"files": 3}}, False) as http:
            explicit(http, upload(b"f", b"abc") + upload(b"g", b"xy") + CLOSE, "multipart_files_exceeded",
                     "option=files")

        with worker(fpm, extension, root / "bytes", {"multipart": {"file_bytes": 4, "files_total_bytes": 6}}, False) as http:
            assert post(http, upload(b"f", b"x\r\ny") + CLOSE)["files"] == {"f": {"size": 4, "error": 0}}
            post(http, upload(b"f", b"abcde") + CLOSE, "multipart_file_bytes_exceeded")
            explicit(http, upload(b"f", b"abcde") + CLOSE, "multipart_file_bytes_exceeded", "option=loose")
            explicit(http, upload(b"f", b"abc") + CLOSE, "multipart_file_bytes_exceeded", "option=filebytes")
            two = upload(b"f", b"abc") + upload(b"g", b"def") + CLOSE
            assert set(post(http, two)["files"]) == {"f", "g"}
            explicit(http, upload(b"f", b"abcd") + upload(b"g", b"xyz") + CLOSE, "multipart_total_file_bytes_exceeded")
        with worker(fpm, extension, root / "discarded-files", {"multipart": {"file_bytes": 4}}, False,
                    ini_options={"file_uploads": 0}) as http:
            assert "files" not in post(http, upload(b"f", b"x\r\ny") + CLOSE)
            post(http, upload(b"f", b"x\r\nyz") + CLOSE, "multipart_file_bytes_exceeded")
        data = (b"a" * 5118 + b"\r\n") * 2 + b"tail"
        with worker(fpm, extension, root / "chunked-file", {"multipart": {"file_bytes": len(data)}}, False) as http:
            assert post(http, upload(b"f", data) + CLOSE)["files"]["f"]["size"] == len(data)
            explicit(http, upload(b"f", data + b"x") + CLOSE, "multipart_file_bytes_exceeded")
        with worker(fpm, extension, root / "chunked-discarded-file", {"multipart": {"file_bytes": len(data)}}, False,
                    ini_options={"file_uploads": 0}) as http:
            assert "files" not in post(http, upload(b"f", data) + CLOSE)
            explicit(http, upload(b"f", data + b"x") + CLOSE, "multipart_file_bytes_exceeded")
        with worker(fpm, extension, root / "file-count-vs-fields", {"post": {"fields": 0, "decoded_bytes": 0},
                    "multipart": {"files": 1}}, False) as http:
            assert "f" in post(http, upload(b"f", b"abc") + CLOSE)["files"]
            post(http, field(b"a") + CLOSE, "field_count_exceeded")

        base = b'Content-Disposition: form-data; name="x"'
        with worker(fpm, extension, root / "headers", {"multipart": {"header_bytes_per_part": len(base) + 4}}, False) as http:
            assert post(http, part(base, b"x") + CLOSE)["post"] == {"x": "x"}
            post(http, part(base + b" ", b"x") + CLOSE, "multipart_header_bytes_exceeded")
            explicit(http, part(base + b"\r\nX-Note: raw", b"x") + CLOSE, "multipart_header_bytes_exceeded")
        long_header = b"X-Note: " + b"q" * 5200
        with worker(fpm, extension, root / "chunked-headers",
                    {"multipart": {"header_bytes_per_part": len(long_header) + len(base) + 6}}, False) as http:
            assert post(http, part(long_header + b"\r\n" + base, b"x") + CLOSE)["post"] == {"x": "x"}
            post(http, part(long_header + b"q\r\n" + base, b"x") + CLOSE, "multipart_header_bytes_exceeded")
        with worker(fpm, extension, root / "names", {"multipart": {"field_name_bytes": 2, "filename_bytes": 3}}, False) as http:
            assert post(http, field("é".encode()) + CLOSE)["post"] == {"é": "x"}
            assert set(post(http, upload(b"f", b"abc", rb"a\\b") + CLOSE)["files"]) == {"f"}
            post(http, field("éx".encode()) + CLOSE, "multipart_field_name_bytes_exceeded")
            explicit(http, upload(b"f", b"abc", rb"a\\bc") + CLOSE, "multipart_filename_bytes_exceeded")

        with worker(fpm, extension, root / "complete", {"multipart": {"incomplete": "reject"}}, False) as http:
            assert post(http, field(b"x") + CLOSE[:-2])["post"] == {"x": "x"}
            assert post(http, CLOSE)["post"] == []
            headers, payload, events = http(query="again=1", body=upload(b"f", b"abc") + CLOSE,
                                           content=CTYPE, method="POST")
            repeated = json.loads(payload)
            assert b"Status:" not in headers and repeated["original_upload"] == [True, True], repeated
            assert repeated["repeat_failure"] == "incomplete_input", repeated
            assert [event["reason"] for event in events] == ["incomplete_input"], events
            post(http, field(b"x"), "incomplete_input", 400)
            post(http, b"", "incomplete_input", 400)
            post(http, field(b"x"), "incomplete_input", 400, content="multipart/form-data")
            post(http, field(b"x") + CLOSE + field(b"y") + CLOSE, "malformed_multipart", 400)
            explicit(http, upload(b"f", b"abc") + field(b"x"), "incomplete_input")
            post(http, part(b"X-Test: misplaced", b"no field") + CLOSE, "malformed_multipart", 400)
        hints = {"multipart": {"incomplete": "reject"}, "duplicate_scalar_paths": "deny"}
        with worker(fpm, extension, root / "aliases", hints, False) as http:
            post(http, field(b"a.b") + field(b"a_b") + CLOSE, "normalized_path_collision", 400)
            post(http, field(b"a") + field(b"a") + CLOSE, "duplicate_scalar_path", 400)
            assert post(http, field(b"a[]") + field(b"a[]") + CLOSE)["post"] == {"a": ["x", "x"]}
        print("P3 multipart: parts, upload attempts, discarded data, per-file and aggregate bytes, metadata and completeness")

        with worker(fpm, extension, root / "observe",
                    {"multipart": {"files": 0, "file_bytes": 2, "parts": 1, "incomplete": "reject"}}, True) as http:
            headers, payload, events = http(body=upload(b"f", b"abc") + field(b"x"), content=CTYPE, method="POST")
            result = json.loads(payload)
            assert b"Status:" not in headers and result["post"] == {"x": "x"}, (headers, result, events)
            assert result["files"] == {"f": {"size": 3, "error": 0}}, result
            assert {event["reason"] for event in events} == {
                "multipart_files_exceeded", "multipart_file_bytes_exceeded", "multipart_parts_exceeded", "incomplete_input",
            }, events
            assert all(event["decision"] == "would_deny" for event in events), events
        print("P3 multipart: observe retained PHP's original output on incomplete input")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fpm", type=Path)
    parser.add_argument("extension", type=Path)
    args = parser.parse_args()
    verify(args.fpm.resolve(), args.extension.resolve())
