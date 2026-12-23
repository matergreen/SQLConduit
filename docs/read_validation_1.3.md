# 1.3 development read validation

This records local validation of the 1.3 working tree, not a release qualification for every
supported operating system/client version. Usage and reproduction are in
[read APIs](read_api_1.3.md) / [中文](read_api_1.3_zh.md).

The [Oracle follow-up](#oracle-latency-fix-and-automatic-traversal-follow-up) records the current
optimization results; the earlier resource/latency tables are retained as the original baseline.

The cancelled 1.2.1 changes are included in 1.3.0. After updating the version, Schema and package
contracts, the strict Core build, all 32 Core tests and installed Core consumer passed again.
Workflow YAML/actionlint checks and all seven benchmark-gate tests passed. Commit `91f6e10` passed
the Windows LocalDB 2022/Microsoft ODBC and macOS MySQL/PostgreSQL live CI lanes. The subsequently
consolidated macOS build/live job and new automatic traversal still need remote validation after pushing.

## Environment and correctness

- macOS ARM64, AppleClang 17: strict Release Core build (`-Wall -Wextra -Wpedantic -Werror`),
  standalone public headers and all 32 Core CTest targets passed.
- AddressSanitizer + UndefinedBehaviorSanitizer and ThreadSanitizer: batch, pagination and
  operation tests passed. Apple ASan leak detection is unavailable and was disabled.
- OrbStack Linux ARM64, GCC 13, Ubuntu 24.04: all 35 CTest targets passed with MySQL 8.4,
  PostgreSQL 16 and SQL Server 2022 via FreeTDS/unixODBC. SQL Server runs as an amd64 container
  under emulation. Installed MySQL/Postgres/ODBC consumer builds and runtime smoke tests passed.
- Oracle Free 23 ARM64 with OCI 23.26.4/GCC 13: all 33 CTest targets and the installed Oracle
  consumer passed. The pinned image and SDK recipe are in [Oracle validation](oracle_validation.md).

Shared live tests exercise mixed-direction composite keys with tied leading values, sync/async
continuation, exhausted pages, typed batch boundaries/early stop, Session helpers and eight
simultaneous pages under each policy. Unit tests additionally cover invalid keys/projection,
mapping failure, callback exceptions, cancellation/cleanup, stalled cursors, close errors,
one-worker/one-connection sequential completion, Client move and native-only rejection.
The batch target is also included in the GitHub TSan build/test selection.

## Large results

Each process creates a separate table with 1 KiB payloads. Full reads and typed batches (256 rows)
return exactly the inserted count. Peak RSS is measured for the whole process, including setup;
these are single local observations, not throughput claims or CI limits.

| Driver | 10k full RSS KiB | 10k batches RSS KiB | 40k full RSS KiB | 40k batches RSS KiB |
| --- | ---: | ---: | ---: | ---: |
| MySQL | 40600 | 16320 | 117132 | 16340 |
| PostgreSQL | 39660 | 15392 | 117472 | 15448 |
| SQL Server / FreeTDS | 38268 | 13656 | 114780 | 13700 |
| Oracle / OCI | 56544 | 31936 | 133132 | 32016 |

For this workload, batch process memory remained approximately flat as row count increased.
This does not bound vendor buffering, LOB materialization or data retained by application callbacks.

## Keyset and page load

Keyset reads 10k rows using 127-row pages ordered by `(bucket ASC, id DESC)` and verifies every
id exactly once. Page load uses 10k rows, page size 100 with COUNT, four connections, two workers,
32 simultaneous requests × four rounds, returning 12,800 entity rows per policy.

| Driver | Concurrent p95 / p99 ms | Sequential p95 / p99 ms | Concurrent / sequential sampled waiters | Page execution modes |
| --- | ---: | ---: | ---: | --- |
| MySQL | 62.15 / 65.66 | 66.99 / 79.46 | 57 / 28 | 128 fallback |
| PostgreSQL | 17.55 / 19.17 | 16.21 / 16.25 | 54 / 28 | 128 native |
| SQL Server / FreeTDS | 39.69 / 45.01 | 43.41 / 47.24 | 59 / 28 | 128 fallback |
| Oracle / OCI | 7263.91 / 7344.78 | 7222.59 / 7255.44 | 60 / 28 | 128 native |

All four Keyset probes verified exactly 10,000 distinct ids. Their total read times were MySQL
193 ms, PostgreSQL 69 ms, FreeTDS 419 ms and Oracle 43,645 ms. The Oracle observation highlights
substantial per-request latency in this local native-async setup; it is not evidence of a throughput
improvement. These runs do not isolate driver/network/scheduler costs or provide an indexed
Keyset-versus-deep-OFFSET comparison.

Latency is observed completion latency with 1 ms polling; sampled waiters may miss brief peaks.
Parameterized MySQL and FreeTDS fallback modes are expected capability boundaries. Sequential
execution reduces simultaneously submitted pool work; it is not a promise of lower RSS or latency.
These resource probes ran locally; they are separate from the remote build/live CI lanes.

## Oracle latency fix and automatic traversal follow-up

Profiling the state-machine structure identified two avoidable costs: every successfully fetched
row was requeued with a polling sleep, and OCI's default one-row prefetch caused repeated network
round trips. Ready transitions now yield immediately to the FIFO queue; only `OCI_STILL_EXECUTING`
backs off. Native query statements request bounded prefetch (256 rows and 1 MiB). LOB capability
boundaries, nonblocking execution and cancellation semantics remain unchanged.
See [Oracle prefetch semantics](https://docs.oracle.com/en/database/oracle/oracle-database/21/lnoci/using-sql_statements-in-oci.html).

The same pinned OCI container and workload passed all **34 Oracle-enabled CTest targets**, including
automatic sync/async traversal, resume/early stop, cancellation, LOB and connection reuse cases.
The three-driver Ubuntu runner passed all **36 targets** and its installed consumers.
The updated Core build has **33 tests**. Targeted ASan/UBSan and TSan cover automatic traversal,
cursor batches and reactor readiness/fairness. The documentation website builds successfully.

| Oracle workload | Before | After (latest run) |
| --- | ---: | ---: |
| Manual Keyset, 10k rows / 127-row pages | 43,645 ms | 400 ms |
| 32 concurrent pages × 4, concurrent data/COUNT elapsed | 29,224 ms | 755 ms |
| Concurrent data/COUNT observed p95 / p99 | 7,263.91 / 7,344.78 ms | 213.60 / 234.95 ms |
| Sequential data/COUNT observed p95 / p99 | 7,222.59 / 7,255.44 ms | 201.44 / 208.73 ms |
| Concurrent / sequential sampled waiters | 60 / 28 | 60 / 28 |

These are before/after local observations, not cross-host guarantees. The earlier tables are
retained as the original baseline. Follow-up Oracle native page results still reported 128 native
and zero fallback traversals of the page API per policy. Process RSS remained about 34–41 MiB.

Automatic `queryKeysetBatchesAsync` also verified 10,000 unique ids in the expected mixed-direction
order. Times were MySQL 147 ms, PostgreSQL 57 ms, FreeTDS 600 ms and Oracle 410 ms. This probe
retains ids to check coverage; application-retained data is outside the helper's memory bound.
Reproduce with mode `keyset_batches`, in addition to the existing manual `keyset` mode.
