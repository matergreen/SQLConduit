# Oracle validation and resource measurements

## Environment and scope

Validation used OrbStack on Apple ARM64, Oracle Free/OCI 23.26.4, FREEPDB1,
Oracle Linux 8 and GCC 13.3.1. The database container had a 3 GiB memory limit.
The image manifest digest is pinned in `scripts/oracle-validation.Dockerfile`.
This record applies to the working development changes after v1.2.0.
The historical v1.2.0 release's Oracle validation exception remains recorded in its release notes.

All 32 CTest targets passed before and after the topology extraction. The Oracle integration
executable passed 126 checks in its final run, covering parameters, types, LOBs, transactions, savepoints,
prepared reuse, routines, native/fallback async, pagination, deadline/cancellation and reuse.
An independent Client also verified visibility of a completed native asynchronous write.
The independently installed Oracle component compiled and passed its consumer smoke test.

Validation exposed missing autocommit outside explicit transactions. A synchronous write
was visible on its own connection while an async COUNT on another connection returned zero.
OCI execution now requests commit-on-success for standalone writes and preserves explicit
transaction control. Routine calls preserve the existing transaction state. Setting transaction
isolation occurs with the explicit-transaction flag already active.

## Reproduction

Use a dedicated test instance. The integration suite creates and drops its own tables and routines.
Set ORACLE_PASSWORD and SQLCONDUIT_TEST_ORACLE_PASSWORD to matching test credentials in your shell.

```sh
docker run -d --name sqlconduit-oracle-validation --memory 3g \
  -e ORACLE_PASSWORD gvenzl/oracle-free:23-full@sha256:7e95311077d8d4a2d839883f7eb8717c0a7f04fe3d4b1cd330dde8b39aa588ab
docker exec sqlconduit-oracle-validation healthcheck.sh
docker build -t sqlconduit-oracle-validation-runner -f scripts/oracle-validation.Dockerfile .
docker run --name sqlconduit-oracle-check \
  --network container:sqlconduit-oracle-validation \
  -e SQLCONDUIT_TEST_ORACLE_PASSWORD -v "$PWD:/source:ro" \
  sqlconduit-oracle-validation-runner
```

Wait for healthcheck success before starting the runner. Keep the runner container to inspect
its CTest logs and temporary build directory. The runner executes the full test suite, installs
the library, compiles an independent Oracle consumer and runs the resource scenarios.
No host OCI installation is required. Each invocation needs a fresh runner name.

## Initial resource measurements

Each scenario ran in a separate client process. Payloads were 1024-character strings generated
by Oracle CONNECT BY. RSS includes OCI and application allocations. These are single-run
local measurements. Server CPU/memory, network deployment variance and long-duration soak
behavior need separate measurement before choosing production capacity limits.

| Read mode | Rows | Elapsed ms | Peak RSS KiB | Process CPU ms |
| --- | ---: | ---: | ---: | ---: |
| Materialized | 10000 | 56 | 43276 | 26 |
| Cursor, batches of 256 | 10000 | 44 | 30528 | 18 |
| Materialized | 40000 | 141 | 84164 | 65 |
| Cursor, batches of 256 | 40000 | 133 | 31236 | 58 |

Materialized memory grew with result size. Cursor memory stayed near 30 MiB across these two sizes.
Use cursor/row consumption when processing large results incrementally.

Pagination used four pool connections and two compatibility workers. Each page requested 100
entities plus an explicit COUNT over 10000 generated rows. Four batches ran for each concurrency.

| Concurrent pages | Returned rows | Elapsed ms | Peak RSS KiB | Process CPU ms | Sampled max async waiters |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 400 | 1355 | 33632 | 49 | 0 |
| 8 | 3200 | 7347 | 34876 | 393 | 9 |
| 32 | 12800 | 29098 | 35528 | 1530 | 55 |

All page totals and item counts were checked. Data and COUNT can occupy two connections or queue
independently. The waiter maximum is sampled at result consumption and can miss shorter peaks.
These figures report whole-workload elapsed time. Per-request p95/p99 were not measured.
Optional totals increase work and pool pressure. Configure caller concurrency and pool size
together, and request totals only where the application needs them.

## First structural extraction

`database_topology.cpp` now owns DatabaseManager topology construction/publication, dynamic
membership changes, shutdown and aggregate diagnostics. Its collector lifetime state and
rate-limiter construction helper moved with it. `database_manager.cpp` retains Session and
DataSource execution. No internal shared helper header was introduced for this extraction.
The original file decreased from 3009 to 2250 lines. Oracle and the complete Core regression
suite passed after extraction.
