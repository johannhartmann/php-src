# suhosin-ng performance on Linux AArch64

## Result and scope

The warm synthetic application stayed below the roughly 5% median
latency target in all six runs. Repeated mediated calls and sustained
denial logging cost more and are reported separately. This establishes
the result for this fixture and machine, not a WordPress claim, a
capacity measurement, or an x86-64 result.

The comparison uses the identical packaged PHP 8.6.0 Engine executables
with and without the suhosin-ng Zend module. Both NTS and ZTS are release
builds. All timings are client wall time over a local Unix FastCGI socket,
except startup, which times a fresh CLI process. The host had ARM
Cortex-X925 and Cortex-A725 cores and used the schedutil governor.
FPM workers were pinned to CPU 17 and the client to CPU 19. They were
not given exclusive cores. There was no HTTP server or external storage.

Each experiment has three runs per ABI with randomized variant order
within each paired round. Each run uses 100 startup samples, 200 cold
samples and 800 samples for each warm test, JIT work size and logging
configuration. The warm application renders a small JSON catalog,
with input parsing, scalar deserialization and one selected function
call. Its policy enables P1, P3 and P4 rules, without immutable-root
checks. Files were warmed in the filesystem cache. Cold compilation
uses a new pathname for each request and verifies the OPcache miss
count. Every timed comparison checks the PHP response. Upload fixtures
are 2,677 bytes of URL-encoded fields and 50,156 multipart bytes with
two local files totaling 40,960 bytes.

## Timing

Values are microseconds. The two timing columns per ABI are the
medians across the three run medians. Each change is the median of
the three per-run changes, so it need not equal a ratio of two rounded
values in the table. The data also records each run's p95 and paired
deltas.

| Workload | NTS off | NTS on | NTS change | ZTS off | ZTS on | ZTS change |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Startup, minimal policy | 3233.39 | 3437.03 | +5.51% | 3364.64 | 3528.26 | +5.28% |
| Startup, web policy | 3233.39 | 3456.67 | +7.26% | 3364.64 | 3540.21 | +5.64% |
| Startup, web plus 512 selectors | 3233.39 | 3623.97 | +12.11% | 3364.64 | 3688.91 | +10.07% |
| Warm catalog | 42.38 | 42.58 | +0.53% | 47.30 | 47.49 | +0.41% |
| Cold compilation and catalog | 132.48 | 132.02 | +0.68% | 136.15 | 136.62 | +0.34% |
| URL-encoded form | 53.42 | 54.09 | +1.24% | 58.02 | 58.45 | +0.90% |
| Multipart upload | 203.73 | 205.77 | +1.00% | 203.87 | 205.78 | +1.06% |
| Function JIT, 5,000 unmarked calls | 114.01 | 114.35 | +0.42% | 116.54 | 116.97 | +0.34% |
| Function JIT, 5,000 marked calls | 114.01 | 130.61 | +14.49% | 116.54 | 137.71 | +18.15% |
| Tracing JIT, 5,000 unmarked calls | 101.37 | 101.82 | +0.48% | 104.29 | 104.63 | +0.28% |
| Tracing JIT, 5,000 marked calls | 101.37 | 120.67 | +19.01% | 104.29 | 127.65 | +21.86% |

Warm catalog changes ranged from +0.40% to +0.68%
for NTS and +0.36% to +0.82% for ZTS.
Startup includes process launch, loading and policy validation. The
large policy differs from the web policy by 512 additional selectors
that are not used in the fixture.

### Selected calls under JIT

Only P1 selection changes between the two loaded-module arms. The
benchmark checks that both JIT modes emit code and that an argument
with the denied prefix is rejected at the previously warmed call site.
Allowed calls use an argument long enough to take the prefix-compare
path, without logging any events. The change below is marked minus
unmarked median latency, in microseconds.

| Calls per request | NTS function | NTS tracing | ZTS function | ZTS tracing |
| ---: | ---: | ---: | ---: | ---: |
| 0 | +0.11 | +0.05 | -0.03 | +0.22 |
| 250 | +0.98 | +1.07 | +1.10 | +1.13 |
| 1000 | +3.92 | +3.79 | +4.78 | +5.60 |
| 5000 | +16.05 | +18.50 | +20.85 | +22.50 |

The gap grows with the number of selected calls and is near zero when
the loop makes no calls. That localizes the cost to the selected-call
path, which dispatches the P1 check and evaluates the argument rule.
This is not a cycle-by-cycle attribution or a claim that the entire
difference is in the callback.

### Optional all-call depth checks

A separate NTS run compared the selective web policy with the same
policy plus `functions.max_depth=32`. The unprotected PHP build is not
the denominator in this table. It reports the additional cost of
marking and checking all eligible calls.

| Execution mode | Warm catalog | Hot loop with 5,000 calls |
| --- | ---: | ---: |
| Cached interpreter | +0.09% | +19.97% |
| Function JIT | +0.26% | +29.41% |
| Tracing JIT | −0.04% | +30.27% |

This was one run with 800 paired samples per case. The hot loop also
calls a built-in from its selected function. With the optional depth
rule that built-in is marked too. This is a separate stress
measurement, not an estimate for general PHP applications. Reproduce
it with `bench/depth.py`. The
[separate result file](../bench/results/depth-aarch64-nts.json)
records the tested module and FPM digests.

### Event output under load

The baseline here keeps enforcement and exceptions active but sets
the event budget to zero. Each request attempts 24 denials. The other
arms use a local Unix datagram sink, either drained after each request
or filled before the run and left full.

| Event channel | NTS median µs | NTS change | ZTS median µs | ZTS change |
| --- | ---: | ---: | ---: | ---: |
| Emission disabled | 102.00 | +0.00% | 108.25 | +0.00% |
| Drained | 154.54 | +51.51% | 159.23 | +49.29% |
| Full | 124.25 | +22.09% | 131.81 | +22.83% |

The drained channel delivered all events. The full channel dropped
exactly 19,200 events per run, with all 19,200 denials still enforced.
The full sink fails the nonblocking send without a delivered packet.
Formatting and attempting the send still cost time. These percentages
are for an intentionally exception- and logging-heavy request.

## Memory

These values are paired snapshots after the workload, not allocator
samples. Ranges give web-policy minus module-off KiB across the three
runs. PSS can vary with sharing and residency.

| Process and metric | NTS delta KiB | ZTS delta KiB |
| --- | ---: | ---: |
| Master Pss | -388 to +280 | +169 to +805 |
| Worker Pss | -1428 to +447 | +538 to +1170 |
| Master Private Dirty | +24 to +76 | +100 to +108 |
| Worker Private Dirty | -1856 to +184 | +324 |

The catalog's PHP allocation peak was 426,528 B on NTS and 426,560 B on
ZTS, identical between arms. The allocated arena peak also matched at
2,097,152 B. OPcache reported 600 B per synthetic one-op-array script in
both arms for 32 scripts. That estimate includes cache entry metadata
and does not cover every op-array shape. The C layout of the extension's
request-global payload is 256 B on both measured ABIs. Every process
sampled here had one thread. The payload size does not account for
allocator or TSRM overhead, so there is no multithread scaling result.

Individual NTS snapshots differed by about 2 MiB in both directions
across the measured and exploratory runs. In a separate warm NTS test,
the same two workers each processed 6,000 alternating form/upload pairs
without restarting. Private-dirty memory settled after the first 100
pairs at 596 KiB without the module and 912 KiB with the policy, then
stayed at those values across the remaining snapshots. This does not
explain the isolated snapshots or substitute for leak or sanitizer
testing.

## Reproduce

Run from the php-src repository with the CLI, FPM and Zend module from
one Engine bundle. Choose two separate cores available to the process.

```sh
python3 ext/suhosin-ng/bench/measure.py   --php /path/to/bundle/php/bin/php   --fpm /path/to/bundle/php/sbin/php-fpm   --module /path/to/bundle/php/lib/suhosin-ng.so   --samples 800 --cold-samples 200 --startup-samples 100 --warmup 150   --worker-cpu 17 --client-cpu 19 --output run.json
```

For the retention check, use `bench/retention.py` with the same FPM,
module and CPU arguments and a fresh output path.
The [machine-readable results](../bench/results/) include inputs' SHA-256
digests, per-run summaries, cold-cache and JIT witnesses, memory
snapshots and event counts. The x86-64 results, production workload data,
multithread scaling and native memory-safety runs are still open.
