#!/usr/bin/env python3
"""Verify the P1 API on a patched PHP 8.6.0 build and compare its ABI with stock."""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parent
EXPECTED = """\
direct: Exception P1 denied
named: Exception P1 denied
dynamic: Exception P1 denied
first-class: Exception P1 denied
reflection: Exception P1 denied
native callback: Exception P1 denied
fiber: Exception P1 denied
special opcode: Exception P1 denied
constant fold: Exception P1 denied
frameless candidate: Exception P1 denied
nested builtin rewrite: Exception P1 denied
constant declaration: Exception P1 denied
bool(false)
inherited implementation: Exception P1 denied
magic implementation: Exception P1 denied
override blocked
int(6)
entry permit
int(65)
generator created
generator start: Exception P1 generator start denied
generator entered
int(1)
generator resume: Exception P1 generator resume denied
generator entered
int(1)
generator send: Exception P1 generator resume denied
generator fiber: Exception P1 generator start denied
delegated: Exception P1 generator start denied
generator entered
int(1)
generator close: Exception P1 generator close denied
generator entered
int(1)
generator finally
generator throw: Exception caller exception
"""


def command(args, env=None):
    child = subprocess.run(args, env=env, text=True, capture_output=True, timeout=30)
    if child.returncode:
        raise RuntimeError(f"{args[0]} returned {child.returncode}\n{child.stdout}\n{child.stderr}")
    return child


def compile_c(config, source, output, *flags):
    compiler = shlex.split(os.environ.get("CC", "cc"))
    includes = shlex.split(command([config, "--includes"]).stdout)
    return command([*compiler, "-Wall", "-Wextra", "-Wno-unused-parameter",
                    *includes, *flags, ROOT / source, "-o", output])


def verify(php, config, stock_config):
    with tempfile.TemporaryDirectory(prefix="suhosin-p1-") as directory:
        scratch = Path(directory)
        if stock_config:
            patched_layout, stock_layout = scratch / "patched", scratch / "stock"
            compile_c(config, "layout.c", patched_layout)
            compile_c(stock_config, "layout.c", stock_layout)
            assert command([patched_layout]).stdout == command([stock_layout]).stdout
            print("P1 ABI: sampled public sizes and offsets match stock")
        consumer = scratch / "p1-consumer.so"
        compile_c(config, "consumer.c", consumer, "-fPIC", "-shared")
        base = [php, "-n", "-d", f"zend_extension={consumer}", "-d", "opcache.file_update_protection=0"]

        for enabled in (0, 1):
            output = command([*base, "-d", f"opcache.enable_cli={enabled}",
                              "-d", "opcache.jit_buffer_size=0", ROOT / "calls.php"])
            assert output.stdout == EXPECTED and not output.stderr, (output.stdout, output.stderr)
        print("P1: expected VM/C-API behavior with the optimizer off and on")
        optimized = command([*base, "-d", "opcache.enable_cli=1", "-d", "opcache.jit_buffer_size=0",
                             "-d", "opcache.opt_debug_level=131072", ROOT / "calls.php"])
        unrelated = optimized.stderr.split("p1_unrelated:", 1)[1].split("\n\n", 1)[0]
        assert "RETURN int(65)" in unrelated and "DO_ICALL" not in unrelated, unrelated
        print("P1: the optimizer still folds an unselected function's constant call")

        for mode in ("tracing", "function"):
            flags = [*base, "-d", "opcache.enable_cli=1", "-d", f"opcache.jit={mode}",
                     "-d", "opcache.jit_buffer_size=16M", "-d", "opcache.jit_hot_func=2",
                     "-d", "opcache.jit_hot_loop=2"]
            output = command([*flags, ROOT / "calls.php"])
            assert output.stdout == EXPECTED and not output.stderr, (mode, output.stdout, output.stderr)
            output = command([*flags, "-d", "opcache.jit_debug=33554432", ROOT / "hot.php"])
            assert output.stdout.splitlines()[:4] == ["int(12096)", "int(16)", "bool(true)", "bool(true)"], output.stdout
            if mode == "function":
                assert "JIT$p1_call: ; final" in output.stderr, "p1_call was not compiled"
            else:
                assert output.stdout.splitlines()[4] == "bool(true)" and "p1_call" in output.stderr
        print("P1: allow and deny survived native tracing and function JIT compilation")

        env = os.environ | {"SUHOSIN_P1_LATE": "1"}
        output = command([*base, "-r", 'echo strlen("blocked");'], env=env)
        assert output.stdout == "7" and not output.stderr, (output.stdout, output.stderr)
        print("P1: rejected registrations with invalid ABI, duplicate registrations and registration after startup")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("php", type=Path)
    parser.add_argument("php_config", type=Path)
    parser.add_argument("--stock-php-config", type=Path)
    options = parser.parse_args()
    verify(options.php.resolve(), options.php_config.resolve(),
           options.stock_php_config.resolve() if options.stock_php_config else None)
