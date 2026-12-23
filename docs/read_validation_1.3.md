# 1.3 development read validation

This records local validation of the 1.3 working tree, not a release qualification for every
supported operating system/client version. Usage and reproduction are in
[read APIs](read_api_1.3.md) / [中文](read_api_1.3_zh.md).

The cancelled 1.2.1 changes are included in 1.3.0. After updating the version, Schema and package
contracts, the strict Core build, all 32 Core tests and installed Core consumer passed again.
Workflow YAML/actionlint checks and all seven benchmark-gate tests passed. Windows LocalDB setup
and the complete remote workflow still require validation after pushing the updated workflow.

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
The tests ran locally; the remote Windows/macOS Actions matrix has not been executed by this task.
