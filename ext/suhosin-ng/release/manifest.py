#!/usr/bin/env python3
"""Record package identity and checksums from the built runtime."""

import json
import os
from pathlib import Path
import shlex
import sys

sys.dont_write_bytecode = True
from launch import digest, info_rows, inspect, run_check, verify_package


root = Path(sys.argv[1]).resolve()
profile, threading, arch, php_source_sha = sys.argv[2:]
php = root / "php/bin/php"
version = info_rows(run_check([str(php), "-n", "-i"]))
sample = root / "examples" / ("engine-policy.json" if profile == "engine" else "session-policy.json")
ini = root / "examples/session.ini"
extension = Path(__file__).resolve().parents[1]
header = extension / "suhosin_ng.h"
suhosin_ng_version = next(line.rsplit('"', 2)[1] for line in header.read_text().splitlines()
                          if line.startswith("#define SUHOSIN_NG_VERSION "))
manifest = {
    "schema_version": 1,
    "php_version": version["PHP Version"],
    "zend_build": version["Zend Extension Build"],
    "suhosin_ng_version": suhosin_ng_version,
    "profile": profile,
    "platform": f"Linux-{arch}",
    "threading": threading,
    "php_source_sha256": php_source_sha,
    "source_date_epoch": int(os.environ["SOURCE_DATE_EPOCH"]),
    "toolchain": {name: run_check([*tool, "--version"]).splitlines()[0] for name, tool in {
        "cc": shlex.split(os.environ["CC"]), "make": ["make"], "autoconf": ["autoconf"],
        "bison": ["bison"], **({"re2c": [os.environ.get("RE2C", "re2c")]} if profile == "engine" else {}),
    }.items()},
    "php_configure": version["Configure Command"],
    "extension_sources": {p.relative_to(extension).as_posix(): digest(p) for p in (
        header, extension / "suhosin_ng.c", extension / "config.m4",
        *(p for name in ("adapters", "events", "policy", "zend") for p in (extension / name).rglob("*")
          if p.suffix in (".c", ".h")),
    )},
    "files": {p.relative_to(root).as_posix(): digest(p) for p in root.rglob("*") if p.is_file()},
}
assert manifest["php_version"] == "8.6.0"
assert manifest["zend_build"].split(",")[1] == {"nts": "NTS", "zts": "TS"}[threading]
manifest["sample_startup"] = inspect(root, manifest, {
    "policy": {"path": str(sample)}, "php_ini": {"path": str(ini)}, "mode": "enforce", "require_jit": False,
})
(root / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
verify_package(root)
