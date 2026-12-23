# SQLConduit Detailed Guide

For unreleased 1.2 direct entity/scalar results, named bindings, async mapping and configuration
starters/previews, see [Direct query results](query_api.md).

> 中文版：[guide.md](guide.md) · Quick start: [README.md](../README.md)

A database connection middleware written in C++17, supporting:

- **Multiple data sources**: one JSON config describes any number of data sources, dispatched by name.
- **Connection pool**: each data source has its own thread-safe pool, with borrow validation, failure rebuild, and min/max connection counts.
- **Pool toggle**: `pool.enabled` decides whether connections are reused; when off, every operation opens and closes a fresh physical connection — suited to low-frequency cron jobs, short-lived processes, or databases that strictly limit long-lived connections. The upper-layer API is unchanged.
- **Heartbeat keepalive**: a background thread periodically `ping`s idle connections, reclaims dead ones, and tops back up to the minimum count.
- **Production-grade connection lifecycle**: idle reclamation, maximum-lifetime rotation, borrow-leak warnings, and pool runtime metrics.
- **Transactions & sessions**: `transaction()` runs multiple statements on one exclusive connection; commits on success, and auto-rolls-back on failure or exception.
- **Transaction enhancements**: isolation level, read-only transactions, whole-transaction timeout cancellation, and savepoints.
- **Parameterized queries**: `?` placeholders + bound parameters, eliminating the injection risk of SQL string concatenation.
- **Prepared statements / generated keys / large-parameter streaming**: connection-level prepared-statement handle cache (hot SQL prepared only once, transparently), `execute` returns the auto-increment key (`GeneratedKeys`), and large-BLOB streaming writes (`StreamSource`). See the "Prepared statements / generated keys / large-parameter streaming" section below.
- **Resilience & routing**: safe retry for read-only queries, exponential backoff, circuit breaker (open/half-open), primary/replica read-write routing, and read-after-write window.
- **Primary failover**: candidates are used only after explicitly acknowledging that an external system provides single-leader fencing; the volatile write buffer separately requires acknowledgement of loss/duplicate risk and is never used for transactions.
- **Rate limiting & backpressure**: a token-bucket cap on per-source total QPS and (optionally) per-SQL-fingerprint QPS; over the limit fails fast with `RateLimited` — no retry, no flooding the pool.
- **SQL auditing & interception**: lightweight static analysis of SQL before execution; can block WHERE-less UPDATE/DELETE, LIMIT-less SELECT, writes on read-only sources, and block/allow by fingerprint blacklist/whitelist; a `warn` action provides a canary phase.
- **Query result cache**: caches non-transactional, non-session reads keyed by `(data source + raw SQL + type-tagged params)` — LRU + TTL + memory cap, invalidated per source on write; off by default.
- **Large data processing**: row-by-row callbacks and batch execution; MySQL/ODBC consume by row, PostgreSQL uses server-side cursors in chunks.
- **Observability**: tunable full SQL logging, slow-SQL aggregation/recent records, per-pool detail snapshots, and an operation-event callback.
- **Periodic stats to log**: a background thread samples pool and slow-SQL stats on the `observability.stats_report` cadence and appends them to a log file (human-readable `text` or one-object-per-line `json` for collectors), without touching business threads.
- **Result-set row guard**: each data source can set `max_result_rows`; when `query()` would materialize more rows than allowed it errors out and suggests `queryEach()` streaming instead — preventing one LIMIT-less query from exhausting process memory.
- **Secure configuration**: environment-variable passwords, TLS, driver-error redaction, and structured SQLSTATE.
- **Hot reload**: a new config is built in full, then atomically swapped in, draining the old pool within a grace period.
- **Multiple database types**: built-in **MySQL / PostgreSQL / ODBC (SQL Server · Oracle)** drivers, plus a **driver extension interface** — adding a database only requires implementing `IDriver` and registering it.

> Status: the core layer (config / pool / heartbeat / transaction / parameter binding / Client API) is fully implemented
> and validated by 146 behavioral tests in `tests/sqlconduit_core_test.cpp` (mock driver, no real database needed).
>
> Driver implementation progress:
> - **MySQL — fully implemented** (libmysqlclient): connection timeout / charset, ping, column-type-aware result mapping,
>   explicit transactions, `mysql_real_escape_string` escaping; plus **`mysql_stmt_prepare` server-side prepared statements**
>   (connection-level handle cache), `mysql_insert_id` **generated keys**, and large-BLOB **streaming writes**.
> - **PostgreSQL — fully implemented** (libpqxx): connstring assembly / timeout / charset, ping,
>   OID-based result mapping, explicit transactions; **server-side parameter binding** via `pqxx::params` (wrapped by `execParams()`),
>   plus named-statement **prepared-statement cache** (LRU `DEALLOCATE`), `RETURNING` **generated keys**, and large-BLOB **streaming writes**.
> - **ODBC — fully implemented** (unixODBC): DSN / connection string, diagnostic records, type mapping, native parameter binding,
>   query timeout / cancellation, SQL Server / standard savepoint dialects; plus **`SQLPrepare`/`SQLExecute` prepared-statement cache**,
>   `OUTPUT INSERTED`/`RETURNING` **generated keys**, and large-BLOB **streaming writes**.
> - **Oracle — fully implemented** (OCI / Instant Client): `OCILogon2` connections, `?` -> `:n` placeholder
>   rewriting, SQLT-based result mapping, native `OCIBindByPos` parameter binding, LOB streaming reads,
>   transactions and savepoints, `OCIBreak` cancellation; plus **statement cache** via `OCIStmtPrepare2`
>   (LRU eviction), `RETURNING ... INTO` **generated keys**, and large-BLOB **streaming writes**.
>   See [Oracle driver (OCI)](#oracle-driver-oci).
>
> Prepared statements and generated keys are implemented per driver; large-parameter streaming (`StreamSource`) currently uses a
> **buffered-degradation** path uniformly across all four drivers (read fully into a `Blob` then bound as a normal parameter), so
> calling code stays identical — true chunked MySQL `send_long_data` / ODBC `SQLPutData` is a future enhancement.
> All four drivers are controlled by the `SQLCONDUIT_ENABLE_*` compile-time switches.

---

## Directory layout

```
include/sqlconduit/
  common/    types.h(value/row/resultset/status/error code)  observer.h(observability events)  logger.h(lightweight logging)
  config/    datasource_config.h  config_loader.h(JSON parsing)
  core/      idatabase_connection.h(connection abstraction + streaming/batch defaults)
             connection_pool.h     heartbeat_manager.h  database_manager.h
  driver/    idriver.h  driver_registry.h
  drivers/   mysql.h  postgres.h  odbc.h  oracle.h (lightweight registration factories)
  async/     async_types.h(Client async results and executor statistics)
  mapping.h  (entity mapping layer v0.5.0: header-only, row <-> business entity, read+write)
  client.h         (sole high-level runtime entry)
  sqlconduit.h     (public umbrella header)
src/         corresponding implementations
tests/       sqlconduit_core_test.cpp  sqlconduit_client_test.cpp
             sqlconduit_mapping_test.cpp(entity mapping)
config/      datasources.json.example  datasource.yaml.example
third_party/nlohmann/json.hpp  (vendored single-header, works offline)
scripts/     setup-wsl.sh
```

## Building (WSL / Linux)

```bash
# 1) Install the toolchain (install only the drivers you enable)
sudo apt update
sudo apt install -y build-essential cmake
# Enable MySQL: sudo apt install -y default-libmysqlclient-dev
# Enable PG:     sudo apt install -y libpqxx-dev libpq-dev
# Enable ODBC:   sudo apt install -y unixodbc-dev
# Enable Oracle: manually install Oracle Instant Client (Basic + SDK), see "Oracle driver (OCI)"

# 2) Configure + build
mkdir -p build && cd build
cmake ..                                   # core layer only
# Enable drivers example:
# cmake .. -DSQLCONDUIT_ENABLE_MYSQL=ON -DSQLCONDUIT_ENABLE_POSTGRES=ON -DSQLCONDUIT_ENABLE_ODBC=ON -DSQLCONDUIT_ENABLE_ORACLE=ON
cmake --build .

```

Run the tests (optional, no real database needed — uses a mock driver to validate core semantics):

```bash
cmake .. -DSQLCONDUIT_BUILD_TESTS=ON && cmake --build . && ctest --output-on-failure
# or run directly: ./tests/sqlconduit_core_test
```

You can also run `scripts/setup-wsl.sh` in one shot (installs dependencies and builds per arguments).

## Building (macOS)

On macOS, dependencies are managed with [Homebrew](https://brew.sh) and the compiler is the system **clang++** (install Xcode Command Line Tools first). Homebrew packages live under `/opt/homebrew` (Apple Silicon) or `/usr/local` (Intel); CMake's default search paths may not cover them, so pass `CMAKE_PREFIX_PATH` explicitly to locate the client libraries.

> **Note**: `SQLCONDUIT_ENABLE_ODBC` and `SQLCONDUIT_ENABLE_ORACLE` are both **OFF by default**. Install unixODBC
> (or Instant Client for Oracle) and pass the matching switch only when that driver is needed.

```bash
# 1) Command-line tools (provides clang++ / make)
xcode-select --install

# 2) Install dependencies (the three client libraries, matching apt on Linux)
brew install mysql-client libpqxx libpq unixodbc
#    - mysql-client is keg-only and does not symlink into /usr/local automatically;
#      it MUST be added to CMAKE_PREFIX_PATH explicitly.
#    - libpqxx depends on libpq; unixodbc provides the ODBC headers and libodbc.
#    - Oracle has no Homebrew formula; install Instant Client (Basic + SDK) manually.

# 3) Configure + build (use brew --prefix to locate headers/libs; separate paths with ';')
mkdir -p build && cd build
cmake .. \
  -DCMAKE_PREFIX_PATH="$(brew --prefix mysql-client);$(brew --prefix libpq);$(brew --prefix libpqxx);$(brew --prefix unixodbc);$(brew --prefix)" \
  -DSQLCONDUIT_ENABLE_MYSQL=ON -DSQLCONDUIT_ENABLE_POSTGRES=ON -DSQLCONDUIT_ENABLE_ODBC=ON
# Enable Oracle (directory where Instant Client was extracted):
#   -DSQLCONDUIT_ENABLE_ORACLE=ON -DOCI_INCLUDE_DIR=.../sdk/include -DOCI_LIBRARY=.../libclntsh.dylib
cmake --build . -j"$(sysctl -n hw.ncpu)"

```

> Place client prefixes before the generic Homebrew prefix, which may point at a PostgreSQL server's separate libpq. The driver and libpqxx must load the same libpq; mixing clients can cause segmentation faults. Use a fresh build directory after changing paths so cached CMake entries cannot retain another version.
>
> When enabling only some drivers, drop the corresponding `-DSQLCONDUIT_ENABLE_*` and remove any uninstalled package from `CMAKE_PREFIX_PATH` (an uninstalled `brew --prefix <pkg>` errors out); the core layer needs no client library and builds with a plain `cmake ..`.

Run the tests (optional, mock driver, no real database needed):

```bash
cmake .. -DSQLCONDUIT_BUILD_TESTS=ON && cmake --build . -j"$(sysctl -n hw.ncpu)" && ctest --output-on-failure
```

## Quick start

```cpp
#include "sqlconduit/sqlconduit.h"
#include "sqlconduit/drivers/postgres.h"

sqlconduit::Client client;
client.addDriver(sqlconduit::drivers::postgres());
client.init("config/datasources.json");   // load multiple data sources + start heartbeat

sqlconduit::common::ResultSet rs;
auto st = client.query("SELECT 1", rs);    // default data source
if (st.ok()) { /* use rs */ }

int64_t n = 0;
client.execute("UPDATE t SET c = 1 WHERE id = 2", n); // default data source

client.shutdown();
```

Target a named source: `client.query("pg", "SELECT now()", rs);`

## Transactions & sessions

`query()` / `execute()` **borrow a fresh connection every time**, so a transaction spanning multiple statements must first pin the connection down:

```cpp
auto st = client.transaction([](sqlconduit::core::Session& s) {
    int64_t n = 0;
    if (auto r = s.execute("UPDATE accounts SET bal = bal - 100 WHERE id = 1", n); !r.ok())
        return r;                       // return failure -> auto rollback
    return s.execute("UPDATE accounts SET bal = bal + 100 WHERE id = 2", n);
});                                      // return success -> auto commit
```

- An exception thrown by the callback also triggers rollback (captured and converted to `TxError`, never escapes `transaction`).
- The callback may call `commit()` / `rollback()` itself; once the outer layer detects the transaction has ended it will not commit again.
- When you don't need a transaction but just want to run a few things on one connection (temp tables, session variables, etc.), use `withSession()`.

## Parameterized queries

Use `?` as a placeholder in SQL and pass parameter values via `common::Params` — **they are not concatenated into the SQL string**:

```cpp
sqlconduit::common::ResultSet rs;
sqlconduit::common::Params p{ std::string("O'Brien"), std::int64_t(42) };
auto st = client.query("SELECT * FROM t WHERE name = ? AND age > ?", p, rs);
```

- PostgreSQL / MySQL / Oracle / ODBC all use **native parameter binding**. Oracle additionally rewrites
  `?` to `:n` (1-based) before `OCIBindByPos`; the rewriter skips `?` inside strings, identifiers, and comments.
- A custom driver that has not implemented native binding returns `NotSupported` by default, never silently degrading to SQL concatenation.
- Literal interpolation is enabled only for compatible drivers that explicitly override `allowsLiteralInterpolation()`; the scanner skips `?` inside strings, identifiers, and comments.
- A placeholder count that does not match the parameter count returns `QueryError`, never silently producing wrong SQL.

### Structured CRUD builder

`sqlconduit/sql_builder.h` constructs the portable subset of `SELECT`, `INSERT`, `UPDATE`, and
`DELETE` while preserving native binding:

```cpp
using namespace sqlconduit;

auto statement = sql::Builder::update("accounts", common::util::Dialect::Postgres)
    .value("enabled", false)
    .value("reason", std::string("expired"))
    .where(sql::lt("expires_at", common::Timestamp{std::chrono::system_clock::now()}))
    .build();

std::int64_t affected = 0;
if (statement.ok())
    client.execute(statement.statement.sql, statement.statement.params, affected);
```

- Supported predicates are comparisons, `LIKE`, `IN` / `NOT IN`, `BETWEEN`, null checks, nested
  `all` / `any`, and `not_`. Repeated `where()` calls are joined with `AND`.
- Values are never rendered into SQL. Insertion order is retained so generated SQL, prepared-cache
  keys, fingerprints, and parameter positions are deterministic.
- `UPDATE` and `DELETE` without conditions fail with `QueryError`; `.allowAllRows()` is the explicit
  opt-in for a full-table operation.
- `Dialect::Auto`, PostgreSQL, SQL Server, and Oracle use standard double quotes. MySQL uses
  backticks only when `Dialect::MySQL` is selected. ODBC backends must choose their actual dialect
  explicitly rather than relying on the transport name.
- Pagination, upsert, returned/generated columns, locks, joins, expressions, CTEs, and raw fragments
  are intentionally outside this portable phase. Unsupported features are not guessed or silently
  translated.

The entity helpers `mapping::insertSql` and `mapping::updateSql` delegate their base CRUD generation
to the same builder, while their existing generated-key dialect handling remains unchanged.

Database-specific values retain their semantics instead of collapsing into `string` or `double`:

| C++ type | Database type | Semantics |
|---|---|---|
| `std::uint64_t` | MySQL unsigned integer | Covers `BIGINT UNSIGNED`; PostgreSQL sends it as decimal text |
| `common::Decimal` | DECIMAL / NUMERIC | Preserves exact decimal text without a `double` round trip |
| `common::Date` / `common::Time` | DATE / TIME | Kept separate from the point-in-time `Timestamp` type |
| `common::Uuid` | PostgreSQL UUID / ODBC GUID | Retains UUID type identity |
| `common::Json` | PostgreSQL JSON/JSONB, MySQL JSON | Preserves JSON text; parsing remains an application choice |

Each wrapper exposes a public `value` member, for example `common::Decimal{"12.3400"}`.
Binding, full-SQL diagnostics, cache keys, and prepared signatures distinguish these types.

## Prepared statements / generated keys / large-parameter streaming

Three high-frequency capabilities that all official drivers ship — but which `IDatabaseConnection` had not yet wrapped — are now unified. None of them break the existing architectural invariants (the gate runs only once at the `DataSource` entry point, the result-cache key is unchanged, and failover / write buffer are never used in transactions).

> Note: the explicit `prepare` / `executePrepared` handle API exists only on `Session` (a handle binds to a concrete connection and cannot be retained across pooled `Client` borrows); generated keys and large-parameter streaming are available on both `DataSource` (via `client.dataSource()`) and `Session`.

### Prepared statement reuse (connection-level handle cache)

When the driver supports it and `prepared_cache.enabled` is on, `client.query(sql, params)` / `execute(sql, params)` look up an already-compiled handle in the connection's cache keyed by `(normalized SQL + parameter type signature)`; if absent they `prepare` and store it, then run via `executePrepared`. **Fully transparent to the caller, with an unchanged signature** — a hot SQL is prepared only once automatically.

```cpp
// Transparent auto-cache: identical to before, no changes needed
sqlconduit::common::ResultSet rs;
sqlconduit::common::Params p{ std::int64_t(1) };
auto st = client.query("SELECT * FROM t WHERE id = ?", p, rs);
```

For fine-grained control on a stable connection, or to reuse one handle across many rows, use the explicit handle API on `Session`:

```cpp
auto st = client.transaction([](sqlconduit::core::Session& s) {
    sqlconduit::core::PreparedStatementHandle h;
    // typesSample is only used to infer the parameter type signature (placeholder values suffice, no real data needed)
    if (auto r = s.prepare("INSERT INTO t(a,b) VALUES(?,?)",
                           sqlconduit::common::Params{std::int64_t(0), std::string("")}, h); !r.ok())
        return r;
    int64_t n = 0;
    for (const auto& row : rowsToInsert)
        if (auto r = s.executePrepared(h, sqlconduit::common::Params{row.a, row.b}, n); !r.ok())
            return r;
    return sqlconduit::common::Status::OK();
});
```

- A handle's lifetime is bound to "the current physical connection" and valid only while the connection / `Session` is alive; once the connection is returned / closed the handle is invalid, and the driver calls `closeAllPrepared()` from `close()` to release the native handle (MySQL `mysql_stmt_close` / PG `DEALLOCATE` / ODBC `SQLFreeHandle` / Oracle `OCIStmtRelease`).
- The cache lives on the driver connection object; it survives being returned to the pool and is reused when the same connection is borrowed again. Pools are per data source, so prepared statements never leak across sources.
- `max_per_connection > 0` evicts the least-recently-used handle via LRU; the default is `128`; explicitly setting `0` means unlimited and is recommended only for a strictly bounded SQL set.
- A prepared execution still passes the `DataSource` entry-point `preGate` (once); the result-cache key logic is unchanged; auditing still classifies by SQL text.

### Generated keys / auto-increment ID (GeneratedKeys)

`execute` gains an overload that returns the generated columns of the inserted row:

```cpp
auto ds = client.dataSource();          // default data source (pass a name for a specific one)
int64_t n = 0;
sqlconduit::common::GeneratedKeys keys;

// MySQL: works out of the box, no SQL change needed
ds->execute("INSERT INTO t(name) VALUES('x')", n, keys);
int64_t id = keys.lastInsertId();            // MySQL auto-increment

// PostgreSQL / Oracle / ODBC: returned directly via the SQL's own RETURNING / OUTPUT — SQLConduit does not append it
ds->execute("INSERT INTO t(name) VALUES('x') RETURNING id", n, keys);
if (!keys.empty()) id = keys.rows[0].asInt64(0);  // take the first column of the RETURNING row
```

Unified model: `GeneratedKeys` is always "a result set of the generated columns" — MySQL synthesizes one row / one column via `mysql_insert_id`, while PG/Oracle/ODBC emit directly via `RETURNING`/`OUTPUT`. **sqlconduit never appends `RETURNING` to the SQL *you* pass in** (that would change semantics and couple to a dialect), so for PG/ODBC to get the auto-increment id, write `RETURNING id` in your SQL yourself; on Oracle it must be written as `RETURNING id INTO :2` (`:1` is already taken by `VALUES(?)`) and the driver parses and reads the `RETURNING ... INTO` output binds. When there is no `RETURNING` and it is not a MySQL auto-increment, `keys.empty()` is true (not an error). Call `keys.clear()` before reusing the same `GeneratedKeys` object, so a retried statement doesn't mistake stale old rows for this run's generated keys.

> That constraint applies only to **caller-supplied SQL**. When sqlconduit generates the SQL itself
> (the entity-mapping helpers `insertAs` / `insertBatchAs`), SQLConduit does complete it per dialect —
> see the "Write" section. The dividing line: whoever writes the SQL owns it.

### Large-parameter streaming (StreamSource)

A huge BLOB/CLOB need not be materialized into memory all at once: wrap a synchronous read callback or a `std::istream` in a `StreamSource`, and the driver pulls bytes in chunks during execution. This is **input-direction** streaming — the opposite of result-set streaming (`queryEach` / cursor); don't confuse the two.

```cpp
auto ds = client.dataSource();
std::ifstream f("big.bin", std::ios::binary);
sqlconduit::common::StreamParams sp{ std::int64_t(1), sqlconduit::common::StreamSource(f) };
int64_t n = 0;
ds->execute("INSERT INTO t(id, blob) VALUES(?, ?)", sp, n);   // or query / executeBatch
```

- `StreamSource(read, totalSize, isBinary)`: a custom `read(buf, n)` callback returns the bytes read this chunk (0 = EOF); there is also a convenience `StreamSource(std::istream&)` constructor. When built from an istream, the stream must stay alive for the duration of the execution.
- `isBinary=true` means binary (bytea / blob), `false` means text (clob).
- **All four drivers currently use a buffered-degradation path**: `StreamSource` is read fully into a `Blob` and then bound as a normal parameter (libpq does not support parameter data-at-execution, so PG is this way by nature; true chunked MySQL `send_long_data` / ODBC `SQLPutData` is a future enhancement). Calling code stays identical regardless of driver.
- A query containing a `StreamSource` is **not cached** (streamed content is not a fixed value and cannot participate in `cacheKey`); auditing still classifies by SQL text and stream content never enters the log.

### Configuration

```json
{
  "prepared_cache": {
    "enabled": true,
    "max_per_connection": 128
  }
}
```

- `enabled` defaults to `true` (a pure, transparent, side-effect-free performance optimization); turning it off degrades to re-binding every time.
- `max_per_connection`: defaults to `128`; `0` = unlimited; `>0` enables O(1) LRU eviction.
- Generated keys / large-parameter streaming are API-driven and need no config switch.

## Timeouts, cancellation & transaction options

A data source's `query_timeout_ms` maps to PostgreSQL `statement_timeout`, ODBC `SQL_ATTR_QUERY_TIMEOUT`, and the MySQL client read/write timeout; on Oracle it maps to `OCI_ATTR_CALL_TIME` (a server-side call timeout). Independently, `cancel()` issues `OCIBreak` on the in-flight statement. A transaction can additionally set isolation level, read-only, and an overall deadline:

```cpp
sqlconduit::common::TransactionOptions options;
options.isolation = sqlconduit::common::IsolationLevel::Serializable;
options.readOnly = false;
options.timeout = std::chrono::seconds(5);

auto st = client.transaction(options, [](sqlconduit::core::Session& s) {
    s.savepoint("before_optional_step");
    // ...
    return sqlconduit::common::Status::OK();
});
```

When the deadline is reached, the middleware asks the driver (from the watchdog thread) to cancel the current statement and rolls the transaction back.

> **`options.timeout` is a best-effort upper bound, not a hard interrupt.**
> When the selected built-in driver implements `cancel()`, the statement is interrupted through its vendor API. When cancellation is unavailable or fails, C++ cannot safely force-kill a blocking vendor call, so the result is classified as `QueryTimeout` only after that call finishes naturally. The returned `message` carries a `could not cancel` hint, distinguishing successful interruption from late classification.

The cancellation path itself is exception-safe: the watchdog thread swallows any exception thrown by the driver's `cancel()`. An exception escaping from a thread would `std::terminate` the whole process — a "robustness mechanism that becomes a crash point" problem that must be blocked at the framework level.

## Streaming reads & batch execution

```cpp
std::uint64_t rows = 0;
client.queryEach("SELECT * FROM large_table", {},
    [](const sqlconduit::common::Row& row) {
        // returning false stops early
        return consume(row);
    }, rows);

sqlconduit::common::ParamBatch batch{
    {std::int64_t(1), std::string("a")},
    {std::int64_t(2), std::string("b")}
};
sqlconduit::common::BatchResult result;
client.executeBatch("INSERT INTO t(id, name) VALUES(?, ?)", batch, result);
```

**Batch execution is atomic**, with consistent behavior across all four drivers: when the caller has not opened a transaction, the middleware wraps it in one automatically; if any row in the middle fails, the whole batch rolls back and `BatchResult` carries no partial affected-row counts (avoiding a caller mistakenly assuming the earlier rows committed). When the caller is already in a transaction, the outer transaction is reused and the rollback scope is up to the caller.

Execution is tiered by driver capability. PostgreSQL sends bounded chunks through
`pqxx::pipeline` and retrieves every parameter group's result in order. ODBC uses parameter arrays
when the driver reports per-parameter-set row counts through `SQL_PARAM_ARRAY_ROW_COUNTS`, and
falls back to one prepare plus per-group execution otherwise. MySQL sends bounded multi-statement
chunks for a single INSERT/UPDATE/DELETE, using connection-aware escaping and retrieving each
statement's affected count, result, and generated key; ineligible statements fall back to one
prepare. Eligible Oracle batches use array binding and one
`OCIStmtExecute`. Every path preserves exact per-group affected counts and generated keys.

> Implementation note: a driver that overrides `executeBatch` for higher throughput (array binding / COPY)
> must also override `inTransaction()` to return the real transaction state and preserve the same atomicity guarantee.

## Cursors

`query()` borrows a connection, materializes the whole result, and returns it; `queryEach()` streams but still consumes each row in one shot inside the callback. A **cursor** changes the connection lifecycle from "borrow → use → return" into "borrow → pin → fetch N times → close → return": one physical connection (and its transaction on PostgreSQL) is held by the cursor until `close()` or destruction. Suited to "large result set, controlled batch-by-batch consumption, without materializing it all into memory at once."

```cpp
sqlconduit::core::CursorOptions opts;
opts.batch_size = 1000;          // rows prefetched per fetch (or fall back to config default_batch_size)
opts.auto_transaction = true;    // when no transaction is open, the cursor opens its own to back the statement

std::unique_ptr<sqlconduit::core::Cursor> cur;
auto st = client.openCursor("SELECT * FROM large_table WHERE k > ?",
                                 sqlconduit::common::Params{std::int64_t(0)}, opts, cur);
if (!st.ok()) { /* handle error */ }

sqlconduit::common::ResultSet batch;
while (cur->fetch(0, batch).ok() && cur->hasNext()) {  // fetch(0) = take batch_size rows
    consume(batch);
    batch.clear();
}
cur->close();   // explicitly return the connection; if skipped, it is closed + returned on destruction
```

`client.openCursor` has two overloads: default data source, or a named one. Within a transaction/session you can also use `Session::openCursor(...)` (the connection is not additionally occupied and returns with the session). `fetch(n, out)` **appends** at most n rows to `out` (it does not clear, so multiple fetches accumulate the same result set); `n == 0` lets the driver decide by batch_size. `fetchRow` fetches a single row, `close` closes explicitly (idempotent), and `isOpen` / `hasNext` / `rowsFetched` expose state.

### Two binding modes

- **`OwnsHandle` (standalone cursor, default)**: borrows a connection from the pool and pins it until the cursor is closed/destroyed. During that time the connection does not participate in other pool borrows — suited to long-lived, multi-fetch consumption.
- **`BorrowedInSession` (in-session cursor)**: opened inside `transaction` / `withSession`, reusing the session's existing connection (and its transaction snapshot if one is open), without additionally occupying a pool connection; `close()` only closes the server-side cursor and does not return the connection — the connection still belongs to `Session` and returns with its destruction.

### Per-driver behavior

- **PostgreSQL**: server-side cursor `DECLARE CURSOR` + `FETCH FORWARD n` + `CLOSE`. The cursor must live inside a transaction — if already in one it borrows that transaction; otherwise, with `auto_transaction=true`, it opens its own `pqxx::work` as a fallback (committed on close); with `auto_transaction=false` and no transaction it reports `CursorError` directly (no silent degradation). `scrollable=true` only takes effect when the config allows it, otherwise returns `NotSupported`.
- **MySQL**: unbuffered result set (`mysql_stmt_*` and **not** calling `mysql_stmt_store_result`), consuming by batch `mysql_stmt_fetch` in a stream — results do not land in client memory; no transaction requirement.
- **ODBC**: real cursor (`SQL_ATTR_CURSOR_TYPE` + `SQLFetch`); with config `allow_scrollable` it sets `SQL_CURSOR_STATIC` for scrolling; other drivers do not support scrolling (`scrollable=true` returns `NotSupported`).
- **Oracle**: forward-only OCI statement cursor. `openCursor()` owns the statement plus define/LOB
  descriptors, `fetch(n)` advances through `OCIStmtFetch2`, and `close()` releases the statement.
  Regular and LOB parameters are supported; `scrollable=true` still returns `NotSupported`.

### Configuration & resource guard

Per data source, in JSON:

```json
{
  "cursor": {
    "enabled": true,
    "default_batch_size": 256,
    "max_open_cursors": 0,
    "allow_scrollable": false
  }
}
```

- `enabled=false`: opening a cursor on that source returns `NotSupported` directly.
- `default_batch_size`: fallback when the caller uses the driver's default batch_size.
- `max_open_cursors`: per-source concurrent-cursor cap; **when > 0 a resource guard engages** (atomic CAS quota, over the limit returns `CursorLimit`); `0` = unlimited.
- `allow_scrollable`: whether scrollable cursors are allowed (only ODBC honors it).

A cursor passes through `preGate` (audit + rate limit) but **does not enter the query cache** (streamed results are not directly cacheable and may span transaction snapshots). A cursor passes the audit as `OperationType::Select`, and is thereby **exempted from `require_limit_select`** — cursors consume in bounded batches by nature, so forcing a LIMIT would destroy the legitimate "full cursor scan" use case; `enforce_read_only` / `block_no_where_dml` / blacklist-whitelist still apply to cursors (the audit subject is still classified by SQL text).

## Retry, circuit breaker & read-write routing

- Only query errors with `Status::retryable == true` are retried. Backoff carries true random jitter, used to spread out concurrent retries and avoid a thundering herd at the moment of failure recovery.
- Writes and batch writes are not retried by default; only when `retry_writes: true` is set explicitly.
- A streaming query, once it has delivered data to the callback, is never replayed, avoiding duplicate consumption.
- A group's queries round-robin across replicas by weight; writes, sessions, and transactions always go to the primary.
- Within `read_after_write_ms` after a write has occurred, read requests are pinned to the primary.
  A write inside a session (`withSession`) triggers this too — as long as the callback has successfully executed
  `execute` / `executeBatch`, reads within the window will not hit a replica.
- When a replica hits a connection-class error or is open-circuited, it can fall back to the primary automatically.
- **The circuit breaker covers all entry points**: queries, writes, streaming, batch, sessions, and transactions all pass the same gate.
  Sessions and transactions only fail fast and do not auto-retry (the callback content may not be idempotent).

```json
{
  "groups": [{
    "name": "app",
    "primary": "main",
    "replicas": [{"name": "replica_1", "weight": 2}, "replica_2"],
    "read_after_write_ms": 1000,
    "fallback_to_primary": true
  }]
}
```

Call `client.reload(path, grace)` to atomically load a new config and wait for in-flight operations on the old pool to return.

## Rate limiting, auditing, caching & primary failover

These four capabilities are all **off by default, toggled as a whole**, and pass the gate only once at the `DataSource` entry point — group forwarding to leaves goes through the `*Ungated` internal path; deducting tokens twice would halve the configured QPS cap out of nowhere, and auditing twice would emit doubled alarms.

### Primary failover

Group config `failover.primaries` gives an ordered list of writable candidates (primary auto-pinned to top). The write path picks an **un-open-circuited** candidate in order; when none is available:

SQLConduit does not perform leader election, leases, or fencing, so automatic write failover is rejected by default. Set `acknowledge_external_fencing=true` only when an external cluster mechanism already guarantees a single writable leader. This flag is an explicit risk acknowledgement; it does not implement fencing.

- If `failover.write_buffer` is configured, the write enters a bounded in-memory queue and is replayed by a background flush thread after the primary recovers, immediately returning `Buffered` (**soft degradation**: accepted is not committed; a crash can lose writes and replay can duplicate them). Enabling it requires `acknowledge_data_loss_and_duplicates=true`;
- Otherwise it returns `CircuitOpen` (marked retryable, to be handled by the upper layer's retry/circuit-breaker).

Constraint: **neither failover nor the write buffer is used for transactions** — a transaction callback may not be idempotent, and replay could cause duplicate writes, so when the primary is unavailable a transaction simply fails and the caller decides on replay. The write path switches nodes only on connection-class / open-circuit failures; a business failure (e.g. unique-key conflict) returns directly without switching.

```json
{
  "groups": [{
    "name": "app",
    "primary": "main",
    "replicas": [{ "name": "replica_1", "weight": 2 }],
    "read_after_write_ms": 1000,
    "failover": {
      "primaries": ["main_standby"],
      "acknowledge_external_fencing": true,
      "require_healthy": false,
      "write_buffer": {
        "enabled": false,
        "acknowledge_data_loss_and_duplicates": false,
        "max_queue": 1000,
        "ttl_ms": 30000,
        "flush_interval_ms": 1000
      }
    }
  }]
}
```

### Rate limiting & backpressure (rate_limit)

Token-bucket rate limiting, failing fast rather than flooding the pool and then snowballing. Over the limit returns `RateLimited` (`retryable=false` — the caller should queue locally or degrade, not retry, since retrying amplifies traffic).

```json
{
  "rate_limit": {
    "enabled": false,
    "global_qps": 0,
    "per_fingerprint_qps": 0,
    "burst": 0,
    "fingerprint_mode": "off"
  }
}
```

- `global_qps`: per-source total QPS cap (token-bucket refill rate); `per_fingerprint_qps`: single-SQL-fingerprint QPS (protects hot statements).
- `burst`: burst capacity, 0 = equal to the corresponding qps.
- `fingerprint_mode`: `off` (no fingerprint) / `template` (structured template) / `full` (template + params). Fingerprints are computed only when fingerprint limiting is enabled; a pure total-volume scenario pays no such cost.

### Pluggable rate limiter (custom algorithm)

The built-in `RateLimiter` is the default implementation of `core::IRateLimiter`
(`acquire(fingerprint)` uses a token bucket). To swap the algorithm — sliding window,
Redis-backed centralized limiting, per-tenant quota, constant allow, etc. — just implement
this interface and mount it on the middleware; no call site changes are required:

```cpp
#include "sqlconduit/sqlconduit.h"
#include "sqlconduit/core/rate_limiter.h"

class SlidingWindowLimiter : public sqlconduit::core::IRateLimiter {
public:
    bool acquire(std::uint64_t fingerprint) override {
        // return true=allow; false=throttled (middleware turns it into RateLimited, retryable=false)
        return window_.allow(fingerprint);
    }
    // if you don't limit per fingerprint, keep the default usesFingerprint()==false
};
```

Two ways to mount it:

- **Global default**: `client.setDefaultRateLimiter(std::make_shared<SlidingWindowLimiter>());`
  Any data source that does not explicitly specify a limiter falls back to this default when
  `rate_limit` is not enabled in config.
  It may be called before or after `client.init()`; a later call immediately updates every existing
  source and group that inherits the default.
- **Per-source override**: pass a `shared_ptr<IRateLimiter>` to `DataSourceOptions::rate_limiter`
  (or `GroupOptions::rate_limiter`); that source uses your implementation, **taking priority over
  the global default**.

```cpp
client.init("datasources.json");

// global default: every source without an explicit limiter uses the sliding window
client.setDefaultRateLimiter(std::make_shared<SlidingWindowLimiter>());

// a specific source gets a high-throughput allow implementation (tests / allowlist)
sqlconduit::core::DataSourceOptions opts;
opts.rate_limiter = std::make_shared<sqlconduit::core::RateLimiter>(100000.0, 0.0, 100000, "off");
mgr.addDataSource(cfg, opts);
```

Priority (high → low): `opts.rate_limiter` (per source) > config `rate_limit` (a `RateLimiter`
created when either `global_qps` or `per_fingerprint_qps` is enabled) >
`client.setDefaultRateLimiter` (global default).
The call sites `preGate` / `gateSession` only call `acquire`, so swapping the algorithm is
completely transparent and non-intrusive to upper layers.

### SQL auditing & interception (sql_audit)

Lightweight static analysis of SQL before execution (heuristic classification, not a full parser — may misjudge dynamic SQL / stored procedures). On a policy hit, `action` decides:

- `block`: intercept, return `SqlBlocked`;
- `warn`: only log a warning and let it through (**the default in the canary phase**, used to gauge "how much traffic this policy would block"; use `SqlAuditor::stats()` counts to decide when to switch to `block`).

```json
{
  "sql_audit": {
    "enabled": false,
    "action": "warn",
    "block_no_where_dml": false,
    "require_limit_select": false,
    "enforce_read_only": false,
    "log_blocked": true,
    "blacklist_fingerprints": [],
    "whitelist_fingerprints": []
  }
}
```

- `block_no_where_dml`: intercept UPDATE/DELETE without WHERE (prevents full-table accidental modify/delete).
- `require_limit_select`: intercept SELECT without LIMIT (prevents pulling a whole table at once). **Cursors (`openCursor`) are exempt from this rule**,
  see the "Cursors" section above.
- `enforce_read_only`: together with the group's `read_only`, intercepts any write on a read-only source.
- `blacklist_fingerprints`: hit = intercept; `whitelist_fingerprints`: when non-empty, "allow-list only" — everything else is intercepted (allow-list mode).

Auditing runs at the `DataSource` entry point for single `query`/`execute` calls; `withSession`/`transaction` statements are assembled temporarily by the user callback and are not visible at the entry point, so they sink down to the `Session` for per-statement checks, and only run on a `Session` that explicitly enabled auditing (never double-audited).

### Custom interceptors (mount and use)

`ISqlInterceptor` is a globally pluggable SPI covering the full lifecycle of one SQL statement:

- `onRoute(dataSource, sql, type, ctx)`: before/after routing decisions; can read/rewrite `SqlContext` (traceId, tenantId, shadow…).
- `beforeExecution(view)`: the final gate before execution; returning a non-`ok()` `Status` intercepts directly (e.g. tenant quota, canary switch).
- `afterExecution(view)`: post-execution callback (success or failure); record metrics, emit spans, redact.
- `onRow(view, row)`: per-row callback (empty by default); handy for row-level redaction or sampling.
- `onCompletion(view)`: end of the whole statement, fired regardless of success; concurrent top-level calls each trigger it independently once.

Mounting takes one line and is globally effective — no call site changes:

```cpp
class TenantQuotaInterceptor : public sqlconduit::core::ISqlInterceptor {
public:
    void onRoute(const std::string &, const std::string &, common::OperationType,
                 common::SqlContext &ctx) override {
        // e.g. stamp a canary flag based on ctx.tenantId
    }
    common::Status beforeExecution(const sqlconduit::core::ExecutionView &view) override {
        if (overQuota(view.ctx.tenantId))
            return common::Status::error(common::ErrorCode::SqlBlocked, "tenant over quota");
        return common::Status::OK();
    }
    void afterExecution(const sqlconduit::core::ExecutionView &view) override { /* metrics */ }
    void onCompletion(const sqlconduit::core::ExecutionView &view) override { /* cleanup */ }
};

client.addInterceptor(std::make_shared<TenantQuotaInterceptor>());
```

- Global registry: `core::InterceptorRegistry::add / clear / snapshot / enabled / setEnabled`.
  Operate the registry directly when you need low-level control; `setEnabled(false)` turns the
  whole interceptor chain off without deleting instances.
- Robustness: exceptions thrown inside an interceptor are swallowed by the middleware (a SPI error
  must not take down the business); the interceptor chain has a recursion-depth guard per thread
  (cap 64) to avoid infinite recursion if `beforeExecution` triggers more SQL.
- Gate-separation invariant (I1): interception runs only at the `DataSource` entry point (`preGate`)
  and per-statement inside `Session`; group forwarding to leaves goes through the `*Ungated` internal
  path and **does not re-trigger** interception or rate limiting, so a per-source limiter is never
  charged twice.

### Query result cache (query_cache)

Caches only non-transactional, non-session reads on the `DataSource::query` path. Key = **raw SQL + a type-tagged, length-prefixed parameter sequence** (not a structural template — a template folds literals into `?` so different values collide on one key; not `valueToString` — it loses type info so `1` and `"1"` collide on a key).

```json
{
  "query_cache": {
    "enabled": false,
    "ttl_ms": 60000,
    "max_entries": 1000,
    "max_memory_bytes": 0,
    "cache_on_replica_only": false
  }
}
```

- LRU eviction + TTL expiry + memory cap (a single result set larger than `max_memory_bytes` is simply not cached, otherwise caching it would flush the whole cache to make room).
- `cache_on_replica_only=true` caches only reads that hit a replica; the primary's strongly-consistent reads are not cached.
- Invalidated per source name on write (`markWrite`), avoiding a read-after-write hitting a stale result.
- Hit/eviction/invalidation counts are exposed via `QueryCache::stats()`; these counts keep accumulating even when the cache is off and are not cleared on hot reload.

## Caching internals

The middleware has **two real KV caches**, plus a statistics LRU (slow-SQL aggregation) and two TTL lifecycle reclamations (connection pool, write buffer). The two KV caches each have an independent top-level config block in `datasources.json` (`query_cache` and `prepared_cache`) and are **independent — do not conflate them**:

- `query_cache` caches **result data**; its key is `(SQL + parameter values)`.
- `prepared_cache` caches **statement handles**; its key is `(SQL + parameter type signature)`.

### 1. Query result cache (QueryCache, scoped to a Client runtime)

Applies only to the leaf read path of `DataSource::query` (non-transactional, non-session reads). A group-forwarded leaf uses its own data-source name as a key prefix, so the same SQL hitting the primary vs. a replica becomes two independent entries — that is what lets write-invalidation clear exactly the right node.

Implementation (`src/core/query_cache.cpp`): each `Client` runtime owns an independent state containing `std::unordered_map<std::string, Entry> store_` + `std::list<std::string> lru_` (most-recently-used at the head), guarded by one `std::mutex mtx_`. The `enabled_` / `replicaOnly_` flags are mirrored in `std::atomic`s — **the hot path reads the atomic flags lock-free, and never touches mtx_ when the cache is off**. Hit, eviction, and invalidation counters belong to that instance as well; clearing the cache on hot reload does not reset them.

**KV contents:**
- **key** = `data-source name + '\0' + cacheKey(sql, params)`, where `cacheKey` = raw SQL + `\x1e` + param count + per-param (`\x1f` + type tag + length-prefixed value). NULL, bool, int64, uint64, double, Decimal, string, Date, Time, Timestamp, UUID, JSON, and Blob each have a distinct tag; doubles are serialized bitwise and text/binary values carry length prefixes, **so different types or values cannot collide**.
- **value** = `Entry { ResultSet rs; expire; list::iterator lru; bytes; }`: a **deep copy** of the result set + its TTL timestamp + an approximate byte size.

**Expiry policy (three-fold):**
1. **TTL**: `expire = now + ttl_ms`; on `get()`, an expired entry is `eraseLocked` and counts as a miss; `ttl_ms<=0` disables the whole cache.
2. **LRU capacity eviction**: `evictLocked` enforces both `max_entries` (count) and `max_memory_bytes` (approx bytes via `approxBytes`, which estimates column names + per-column values), evicting from the `lru_` tail; a single entry larger than the memory cap is simply not cached.
3. **Write-invalidation**: `markWrite()` → `QueryCache::invalidate(data-source name)`, which clears every entry for that source by the `name\0` prefix. `configure()` clears all old data on config change, avoiding mixing old and new TTL/caps.

**Why**: saves repeated DB round-trips for read-heavy, repeat-heavy queries (lookup/config tables); the cost is eventual consistency, so it is **off by default**; `cache_on_replica_only=true` caches only replica reads, never the primary's strongly-consistent reads.

### 2. Prepared-statement cache (PreparedCache, per-connection handle cache)

All four drivers (`MySQLConnection` / `PostgresConnection` / `OracleConnection` / `OdbcConnection`) maintain their own per-connection handle cache inside `prepare()`. `Session::runPreparedQuery` / `runPreparedExec`, when `preparedPathUsable()`, calls `conn->prepare`, which looks up the "current connection" cache internally — that is the **transparent auto-cache** behind `DataSource::query/execute(params)` (usage in the section "Prepared statements" above). The generated-keys path does NOT use this (see caveats below).

Implementation: each connection keeps an SQL-to-handle cache, an LRU list, and a handle-ID-to-cache-key index. The latter validates in O(1) that an explicit handle still belongs to this connection and has not been evicted. The cache survives a return to the pool; `close()` → `closeAllPrepared()` releases native handles and clears every index.

**KV contents:**
- **key** = `sql + common::paramTypeSignature(typesSample)`, using the **parameter type signature**, not values — the same SQL with different parameter types must be treated as a different statement at prepare time.
- **value** = `PreparedStatementHandle { uint64_t id; void* native; }`: `native` is `MYSQL_STMT*` for MySQL, `nullptr` for PG (name stored separately in `preparedNames_`), `SQLHSTMT` for ODBC. What is stored is the **native server-side prepared statement handle**, not a result.

**Expiry policy:**
- **LRU capacity eviction**: each connection keeps at most `128` handles by default. When `max_per_connection > 0`, the least-recently-used entry is evicted and its native handle is released; `0` = unlimited (reclaimed on connection close). Hits move to the LRU tail in O(1) through a stored iterator.
- On connection close: `closeAllPrepared()` releases every handle of that connection.

**Why**: prepare-once / execute-many for hot statements, saving the server-side hard-parse + type-inference round-trip; it **changes no query result** and is a pure performance optimization, so it is **on by default**.

> After an explicit handle is evicted by LRU, executing it returns `QueryError` deterministically. Drivers validate the handle ID against the current connection cache before touching any native handle, so released native pointers are never dereferenced.

### 3. Slow-SQL aggregation cache (Observer LRU, non-business data)

In `observer.cpp`, slow-SQL aggregation: when a statement is judged slow it is aggregated by `sqlFingerprint` into `g_slowStats` (a low-frequency path with its own lock, not blocking the high-frequency snapshot reads). KV: key = fingerprint (structural-template hash), value = aggregate stats (count/duration/histogram). Evicted by the `aggregate_capacity` cap (O(1) LRU); when `histogramBucketsMs` buckets change (old samples cannot be re-bucketed losslessly) the whole set is cleared. Fully independent of the two caches above; purely observational.

### Caching and consistency boundaries (important)

- **`StreamParams` (large-parameter streaming) and cursors deliberately bypass the result cache**: streamed content is not a fixed value and cannot participate in `cacheKey` (which requires identical params → identical result); auditing still classifies by SQL text and streamed content never enters logs.
- **The generated-keys path bypasses the prepared cache**: `executePrepared` cannot capture the `RETURNING` result set; saving one prepare at the cost of silently hiding the primary key from the caller would be putting the cart before the horse.
- **Write buffer / connection-pool TTL** are object-lifecycle expiries, not KV caches.

## Dynamic data sources (v0.4.0 M4: add/remove at runtime)

After `client.init` starts, you can still add and remove data sources and groups at runtime — the config is no longer a one-shot snapshot:

| Method | Purpose |
| --- | --- |
| `client.addDataSource(cfg, opts)` | Register a new leaf data source (build pool + start heartbeat + insert DataSource) |
| `client.removeDataSource(name, grace=5s)` | Unregister a leaf data source; refused if referenced by a group |
| `client.addGroup(cfg, opts)` | Register a read-write group (primary + replicas + failover + optional write buffer) |
| `client.removeGroup(name, grace=5s)` | Unregister a group; stops its write-buffer thread |

`opts` uses `core::DataSourceOptions` / `core::GroupOptions`, which control `retry` / `circuit_breaker` / `rate_limiter` / `cursor` / `attach_heartbeat` and `acknowledge_external_fencing` / `acknowledge_data_loss_and_duplicates`. The latter two ack flags mirror `init()` semantics — `addGroup` never silently enables automatic write failover or write buffering; the caller must explicitly opt in.

**Safety guarantees**:

- **Duplicate-name refusal**: `addDataSource` / `addGroup` return `ConfigError` on existing names — they **never overwrite** the existing pool (same non-destructive semantics as `init`).
- **Reference integrity**: `removeDataSource` refuses to unregister a leaf referenced by a group; the error message clearly identifies the conflicting group. You must `removeGroup` first, then `removeDataSource`.
- **All network I/O happens outside the lock**: validation, insertion, and teardown happen inside the `mtx_` critical section; pool construction and `WriteBuffer::start()` are kicked off outside the lock — never hold the lock while doing I/O.
- **`addDataSource` does not replace — it appends**: a failed concurrent insert shuts down the just-built pool with grace=0 to avoid leaks; the existing pool is untouched.
- **Grace period**: the grace parameter of `removeDataSource` / `removeGroup` follows the same semantics as `shutdown` — wait for in-flight connections to return, force-close on timeout. `grace=0` returns immediately (the pool is marked closed) — useful for "I want to take it down but don't want to wait".

```cpp
client.init("datasources.json");                  // startup snapshot

sqlconduit::core::DataSourceOptions leafOpts;
client.addDataSource(cfg, leafOpts);              // add a pool at runtime

sqlconduit::core::GroupOptions grpOpts;
grpOpts.acknowledge_external_fencing = true;          // mandatory: explicit opt-in for write failover
client.addGroup(grp, grpOpts);                    // wire a read-write group at runtime

client.removeGroup("legacy_grp");                 // remove the group first
client.removeDataSource("legacy_leaf");           // then remove the leaf
```

Concurrency safety is provided by `mtx_` — multiple threads calling `addDataSource` with different names do not interfere; concurrent same-name calls let the later caller fail gracefully with `ConfigError` — **neither caller** believes it succeeded. See `tests/sqlconduit_dynamic_test.cpp` for the full concurrent-behavior matrix (79 assertions across 16 scenarios covering add/remove/group/ack/concurrency/grace).

## Idempotency declaration (v0.4.0 M5: let the caller decide whether writes may retry)

Retries were previously guessed by the engine **from the statement type**: whether `execute` retries depended on the `retry_writes` config. The problem is the engine can only guess — the caller knows. An `UPDATE ... SET balance = balance - 100` is an `Execute` (looks retryable) but is non-idempotent; an `UPDATE ... SET status='paid' WHERE id=?` is idempotent. M5 hands the decision back to the caller via the three-state `SqlContext::idempotency`:

| Declaration | Meaning | Effect on write retries |
| --- | --- | --- |
| `Unspecified` (default) | not declared | existing logic: `retry_writes` config + Single/Multi |
| `Idempotent` | declared idempotent | retries writes on connection-class errors, **even if** `retry_writes=false` |
| `NonIdempotent` | declared non-idempotent | never retries writes, **even if** `retry_writes=true` |

Using an **enum instead of `bool`** is deliberate: `bool idempotent=false` cannot distinguish "not declared" from "explicitly declared non-idempotent". `Unspecified` guarantees **no declaration = status quo** — adding this feature changes no existing behavior.

```cpp
// Wrap one request entry point in a ContextScope; the whole call chain
// (sync / async / transaction) inherits it:
{
    sqlconduit::common::ContextScope scope({.idempotency = sqlconduit::common::Idempotency::Idempotent});
    ds->execute("UPDATE accounts SET status='paid' WHERE id=?", affected); // retries on failure
}

{
    sqlconduit::common::ContextScope scope({.idempotency = sqlconduit::common::Idempotency::NonIdempotent});
    ds->execute("UPDATE accounts SET balance=balance-100 WHERE id=?", affected); // never retries
}
```

**Decision priority (high→low)**: `NonIdempotent` > `Idempotent` > `Unspecified`. The declaration only affects "whether writes retry" — it does not change:

- **Read paths**: reads are replayable, so `query` still retries per `retry_writes`/max_attempts as before;
- **The no-retry-inside-transactions invariant (I4)** — transactional statements never enter the retry loop;
- **Non-retryable errors** (business / constraint violations) still don't retry — the declaration only overrides the "connection-class retryable error" tier.

`Client::*Async` captures the stack-top `ContextScope` at submission. Its worker uses the captured `idempotency` and the same retry-priority table as the synchronous path. See `tests/sqlconduit_idempotency_test.cpp` for the behavior matrix.

## Shadow routing (v0.4.0 M6: cut all traffic for a group to a shadow data source)

Replay production traffic for full-stack load testing: redirect reads and writes to a shadow database to validate a new version under real load without polluting production data. Shadow routing is decided by **the M1 SPI `onRoute`** (any rule works — by `tenantId`, by canary percentage, by HTTP header…) — at the routing layer it is just `ctx.shadow = true`.

**Configuration**: declare the shadow target on the group — it must be a **plain leaf data source**; it cannot be a member of the same group, and it cannot collide with another group name (to avoid reference ambiguity):

```json
{
  "datasources": [
    { "name": "prod",      "type": "mysql",  "host": "primary.db" },
    { "name": "prod_repl", "type": "mysql",  "host": "replica.db" },
    { "name": "shadow_db", "type": "mysql",  "host": "shadow.db" }
  ],
  "groups": [{
    "name": "order_svc",
    "primary": "prod",
    "replicas": [{ "name": "prod_repl", "weight": 1 }],
    "shadow": "shadow_db"
  }]
}
```

**Triggering**: via SPI (most common — switch by tenant / canary percentage):

```cpp
client.addInterceptor({
    .onRoute = [](const std::string&, const std::string&,
                  sqlconduit::common::OperationType,
                  sqlconduit::common::SqlContext &ctx) {
        // e.g. cut 1% of traffic to shadow
        if (shouldReplayToShadow(ctx.tenantId)) ctx.shadow = true;
    }
});
```

Or directly via thread-local `ContextScope` (applies throughout the same call chain):

```cpp
sqlconduit::common::ContextScope scope({.shadow = true});
ds->execute("INSERT INTO orders ...", affected);   // lands in shadow_db
ds->query("SELECT * FROM products ...", rs);        // lands in shadow_db (primary/replica per routing)
```

**Core invariants when shadow mode is active**:

| Behavior | Rule | Why |
| --- | --- | --- |
| Read / write routing | `readTarget()` / `writeTargets()` return `shadow_` when `ctx.shadow == true` | Whole group traffic cut together |
| **Shadow writes never enter the write buffer** (I12) | `dispatchWrite` shadow short-circuit: attempt shadow, fail returns error directly, no buffered lambda constructed | Buffer replay would write load-test data back to production — data-pollution incident |
| **Shadow reads never enter the query cache** (I10) | `cacheEligible()` returns `false` when `ctx.shadow == true` | Avoid mixing load-test results into production tenants' cache |
| Shadow failure | Short-circuit returns error, **no** primary fallback appended to candidates | If shadow is down, stop the load test — do not silently degrade to polluting production |
| Async path | `entryCtx` snapshots `routeCtx` at submit; `ctx.shadow` read by I12 / I10 guards is identical | Same source of truth across both paths |

**Configuration validation** (run by `addGroup`; any failure returns `ConfigError`):

- The shadow source must exist (already `addDataSource`'d);
- The shadow source **must not** be the group's primary (self-shadowing);
- The shadow source **must not** be a replica of the group;
- The shadow source **must not** collide with any group name.

Validation runs in `resolveShadows` (after `init()` / `addGroup()`, before externally visible). See `tests/sqlconduit_shadow_test.cpp` for the full behavior matrix (39 assertions across 10 scenarios covering sync / async / cache / write-buffer / validation branches).

## Read-after-write consistency, enhanced (v0.4.0 M8: session-pinned reads)

`read_after_write_ms` (datasource-level timestamp window) only approximates "I probably just wrote this" — what business semantics actually want is "I just wrote this row; the very next read must return my own write." M8 layers a **session-level (ContextScope-frame-level) sticky read** on top of the timestamp window, via `SqlContext.wroteInThisRequest` (a.k.a. `wIRT`):

| Priority | Condition | Route |
|---|---|---|
| 1 (strongest) | current SqlContext `wroteInThisRequest=true` | primary (write-then-read consistency) |
| 2 | within `read_after_write_ms` window on DataSource | primary (timestamp fallback) |
| 3 | replica round-robin | `replicas[]` |

`wIRT` is set by `DataSource::markWrite` on the leaf write-success path, calling `pinRequestWrite()` — zero changes required on the caller side.

### Usage

```cpp
{
    common::ContextScope scope({.traceId = req.header("x-trace-id")});
    g_->execute("UPDATE users SET name=? WHERE id=?", name, id); // markWrite → wIRT=true
    auto rs = g_->query("SELECT name FROM users WHERE id=?", id); // auto-routed to primary
}
// frame destructed → wIRT gone; next read goes to replica (unless still in RAW window)
```

### Invariants

- **Frame targeting**: business ContextScope is a single frame; sync `runWithInterceptors` pushes one more internal frame (a copy of view.ctx), so the top of stack is the internal frame and the business frame is `[size-2]`. `pinRequestWrite` writes to the business frame so that wIRT survives the internal frame's pop.
- **Empty-stack early return**: when no business `ContextScope` is in scope, `pinRequestWrite()` is a no-op (the default instance is treated as const).
- **Async isolation**: `entryCtx` is snapshotted at submit time; worker mutates `entryCtx.wroteInThisRequest=true` after a successful write; a new submit re-snapshots from the top of stack, so cross-op contamination is structurally impossible.
- **Shadow orthogonality**: shadow writes don't enter `markWrite` on the production group, so they can't pollute production's wIRT — independent of M6.
- **Idempotency orthogonality**: `Idempotency=NonIdempotent` forbids retry but the write still triggers `markWrite` → wIRT pins normally.

### Configuration advisory

Replicas + `read_after_write_ms=0` ⇒ **stale-read risk**. `ConfigLoader` emits a stderr WARN at load time but does not block:

```
sqlconduit WARN: datasource group 'g' has 1 replica(s) but read_after_write_ms=0;
writes-then-reads may be served by replicas and return stale data.
Set read_after_write_ms > 0 (e.g. 1000) to pin post-write reads to the primary.
```

Full behavior matrix in `tests/sqlconduit_raw_session_test.cpp` (26 assertions / 6 scenarios: sync / async / frame isolation / timestamp fallback / shadow / idempotency / ConfigLoader WARN).

## Result redaction (v0.4.0 M7: mask result sets per role / tenant)

Compliance scenarios (phone, ID, bank card) require masking result-set fields per role / tenant before the data leaves sqlconduit. **sqlconduit ships no masking rules** — that would be making compliance decisions on behalf of the caller. The framework only provides the SPI hook and the I10 guard (redacted results must never enter the cache).

**Where to mutate**: SPI `afterExecution` (M1 §3.3) receives `view.result` as a mutable `common::ResultSet*`. After your interceptor finishes its redaction, set `view.result->transformed = true` — this is the only signal the framework uses to detect "this row has been redacted".

**Example** (business implements their own `ISqlInterceptor`):

```cpp
class MaskingInterceptor : public sqlconduit::core::ISqlInterceptor {
public:
    void onRoute(const std::string&, const std::string&,
                 sqlconduit::common::OperationType, sqlconduit::common::SqlContext&) override {}

    sqlconduit::common::Status beforeExecution(const sqlconduit::core::ExecutionView&) override {
        return sqlconduit::common::Status::OK();
    }

    void afterExecution(const sqlconduit::core::ExecutionView &view) override {
        if (!view.result) return;                  // not a query (write / batch / cursor) — skip
        // Your masking logic: detect sensitive fields by column name / index / value pattern
        for (auto &row : view.result->mutableRows()) {
            // Example: row.set("phone", "***");
        }
        // Critical: signal that the row has been rewritten. The framework will
        // hard-block this result from entering the query cache.
        view.result->transformed = true;
    }

    void onRow(const sqlconduit::core::ExecutionView&, sqlconduit::common::Row &row) override {
        // queryEach/cursors do not materialize a full ResultSet; mask before delivery.
        if (row.has("phone")) row.set("phone", "***");
    }

    void onCompletion(const sqlconduit::core::ExecutionView&) override {}
};

// Register before client.init:
client.addInterceptor(std::make_shared<MaskingInterceptor>());
sqlconduit::core::InterceptorRegistry::setEnabled(true);
```

**The I10 guard's hard constraint**: synchronous queries cache the driver's raw result before applying `afterExecution` to the returned copy; asynchronous cache insertion rejects transformed results:

| Location | Guard |
|---|---|
| `DataSource::queryUngated` (sync) | stores the raw result before top-level `afterExecution` |
| `DataSource::cacheStore` (sync) | `if (rows.transformed) return;` |
| `Client::queryAsync` (async) | the worker caches only the raw pre-interceptor result, and `cacheStore` still runs the transformed guard |

**Why redacted results must not enter the cache**: the cache stores raw results, but redaction is per-role / per-tenant view. Putting a redacted result into the cache means the next user with different permissions will read the previous user's view — **cross-user data leak**.

**The cache-hit path still has to run `afterExecution`** (§9.4 risk row): the cache stores raw data (the guard ensures no `transformed=true` entry ever lands there), so a cache hit must still re-run `afterExecution` to produce the *current* user's view. Sync paths are wrapped by `runWithInterceptors`; async submit constructs a view manually and calls `detail::runAfterExecution(view)` once.

Use `mutableRows()` to rewrite regular query results. Implement `onRow` for `queryEach` and cursors; SQLConduit does not materialize the entire stream just to apply redaction.

Preserved invariant: **data in interceptor → data out interceptor → cache guard** all hinges solely on the `transformed` flag. See `tests/sqlconduit_redaction_test.cpp` for the full behavior matrix (38 assertions across 5 scenarios covering sync / async / cache hit / I10 guard / redaction flag).

## Async API (Client futures)

Asynchronous work starts from an explicit `Client` and shares that instance's data-source topology, cache, audit policy, interceptors, and observability state. Enable its executor in configuration:

```json
{ "async": { "enabled": true, "threads": 4, "queue_size": 4096 } }
```

`threads` is the worker count (0 means `hardware_concurrency`); a full queue rejects new work with `Overloaded`. `shutdown()` rejects new operations, drains submitted work, then closes this client's executor and pools.

```cpp
auto query = client.queryAsync(
    "SELECT id FROM users WHERE age > ?",
    {sqlconduit::common::Value(std::int64_t(18))});
auto qr = query.get();
if (qr.status.ok()) useRows(std::move(qr.rows));

auto update = client.executeAsync(
    "UPDATE users SET active = 1 WHERE id = ?",
    {sqlconduit::common::Value(std::int64_t(7))});
auto er = update.get(); // er.status / er.affected
```

The available methods are `queryAsync()`, `queryAllAsync()`, `executeAsync()`, `executeKeysAsync()`, `queryEachAsync()`, `executeBatchAsync()`, and `transactionAsync()`. They return standard `std::future` objects; destroying an unconsumed future is valid.

Every async result carries an execution `mode`. `Native` means the driver completed through a
driver-native asynchronous path. `CompatibilityFallback` means the operation used SQLConduit's
compatibility executor because the selected driver has not exposed native async execution yet.
`client.asyncStats()` reports `nativeOperations`, `fallbackOperations`, and `timedOutOperations` so
applications can verify which path they are actually exercising.

Eligible leaf-data-source paths borrow connections asynchronously. When the pool is full, the request
is parked in `asyncWaiting` and does not occupy an executor worker; it is resumed by direct handoff
when a connection returns, or by an active pool-wait deadline. Leaf query-cache hits complete
without borrowing a connection; misses may continue into a native driver and cache the raw result
before transforming interceptors run. Query/execute group routing, retry, replica-to-primary
fallback, fenced primary failover, and shadow paths use asynchronous topology state machines, so an
eligible selected leaf can retain native driver I/O. PostgreSQL `queryAsync` and
`executeAsync` on eligible leaf data sources now use a shared libpq socket reactor and report
`Native`. MySQL 8.0.16+ also uses its official nonblocking C API and a shared polling reactor for
parameter-free, single-statement SELECT and DML/DDL. Parameterized MySQL operations deliberately
retain prepared-statement fallback. SQLConduit 1.0.1 adds OCI nonblocking query/execute
for eligible Oracle operations and ODBC polling query/execute when the selected driver reports
`SQL_AM_STATEMENT` or `SQL_AM_CONNECTION`. FreeTDS reports no native async and remains on fallback;
Microsoft ODBC Driver 18 native polling is live-tested on Linux, including cancellation and
post-cancel connection reuse. Oracle temporary-LOB input binding, and all
drivers' transaction, cursor, batch, multi-result, and generated-key paths still use compatibility execution.
A driver extension may return `Native` only after implementing the
`IDatabaseConnection::queryAsync` / `executeAsync` callback contract and reporting
`AsyncCapability::Native`.

For native reads, `async.statement_timeout_ms` is an active deadline: SQLConduit resolves the
future with `QueryTimeout`, invokes the driver's cancellation primitive once, and keeps the
connection borrowed until the native completion callback arrives. This prevents a timed-out
operation from returning a still-busy connection to the pool. Native writes are not rewritten after
their deadline because the server-side commit outcome may already be ambiguous.

The public async boundary deliberately has no global callback facade, cancellation `Handle`,
custom-executor injection, or coroutine wrapper. Per-statement timeout comes from this client's
`async.statement_timeout_ms`. Compatibility fallback can only classify a late read as
`QueryTimeout` after the driver call returns; write, batch, and transaction fallbacks preserve a
successful completion instead of rewriting a committed result to timeout. Transaction callbacks run
on workers and should use synchronous `Session` methods directly rather than nesting asynchronous
pool borrows.

## Entity mapping (v0.5.0: row <-> business entity, read and write)

`include/sqlconduit/mapping.h` is a **header-only** adapter layer: it moves `ResultSet` rows into/out of business structs following a **field declaration the business writes by hand**. This is not an ORM — SQL stays in business code, there is no dirty tracking or lazy loading, and `sqlconduit.h` plus the engine core stay **untouched**.

### Declare once

```cpp
#include "sqlconduit/mapping.h"

struct User {
    std::int64_t id;
    std::string  name;
    std::optional<std::string> email;   // optional receives SQL NULL
    sqlconduit::common::Decimal balance;      // high precision preserved, never narrowed to double
    std::int64_t created_at;
};

template <> struct sqlconduit::mapping::RowMapper<User> {
    static auto describe() {
        return sqlconduit::mapping::Mapping<User>()
            .field(&User::id,         "id")
            .field(&User::name,       "name")
            .field(&User::email,      "email")
            .field(&User::balance,    "balance")
            .field(&User::created_at, "created_at",
                   sqlconduit::mapping::FieldFlags::PrimaryKey);
    }
};
```

### Read

```cpp
auto r = sqlconduit::queryAs<User>(client, "SELECT id,name,email,balance,created_at FROM users WHERE age > ?",
                             {sqlconduit::common::Value(std::int64_t(18))});
if (r.status.ok()) for (auto &u : r.items) use(u);      // r.items: std::vector<User>

auto one = sqlconduit::queryOneAs<User>(client, "SELECT * FROM users WHERE id = ?",
                                  {sqlconduit::common::Value(std::int64_t(1))});
// one.value: std::optional<User>; **more than one row is an error**, not a silent first row

sqlconduit::queryEachAs<User>(client, "SELECT * FROM users", [](User &&u) { use(u); return true; });
```

Cursors and in-transaction use work the same way: `sqlconduit::fetchAs<T>(cursor)`, `sqlconduit::queryAs<T>(session, sql)`.

### Write

```cpp
User u{0, "alice", "a@x.com", sqlconduit::common::Decimal{"12.50"}, now()};

auto p = sqlconduit::paramsOf(u);                       // entity -> Params (skips Generated/ReadOnly columns)
auto ins = sqlconduit::insertSql<User>("users");        // "INSERT INTO \"users\" (...) VALUES (?, ...)"
auto insM = sqlconduit::insertSql<User>("users",
                                  sqlconduit::common::util::Dialect::MySQL);
                                                 // "INSERT INTO `users` (...) VALUES (?, ...)"
auto upd = sqlconduit::updateSql<User>("users");        // "UPDATE \"users\" SET ... WHERE \"id\" = ?"

auto k = sqlconduit::insertAs(client, "users", u);              // executes + back-fills the generated key
auto n = sqlconduit::updateAs(client, "users", u);              // located by PrimaryKey
auto b = sqlconduit::insertBatchAs(client, "users", std::vector<User>{...});
```

**Identifiers are quoted per dialect.** `insertSql<T>(table)` / `updateSql<T>(table)` without a
`Dialect` argument are *dialect-neutral* builders and always use double quotes (PG / SQL Server
style); pass `Dialect::MySQL` explicitly to get backticks. The *executing* helpers
`insertAs` / `updateAs` / `insertBatchAs` resolve the dialect from the session's data source (or the
default data source when no session is involved) and pick the right quote automatically — so MySQL
gets backticks with no extra work. Running a bare `insertSql` string against MySQL fails with a
syntax error, because MySQL treats `"x"` as a string literal, not an identifier.

Generated-key back-fill takes two paths: column-name match plus a `lastInsertId()` fallback — MySQL synthesises the column name `insert_id`, while PG/ODBC `RETURNING` is matched by column name.

**Back-fill is handled per dialect** in `insertAs` / `insertBatchAs`:

| Dialect | Approach | Back-filled |
|---|---|---|
| MySQL | nothing appended | ✅ `mysql_insert_id` synthesises `insert_id`, matched via the `lastInsertId()` fallback |
| PostgreSQL | `RETURNING <generated columns>` appended to the INSERT | ✅ matched by column name |
| Oracle | `RETURNING <generated columns> INTO :<n+1>` appended | ✅ driver parses `RETURNING ... INTO` and reads the output binds |
| SQL Server | `OUTPUT INSERTED.*` is **not** appended yet | ❌ `item.id` stays unset |

SQL Server is deliberately left out for two reasons: `OUTPUT` sits in a different position than
`RETURNING` (after the column list, before `VALUES`), and on a table with an enabled trigger a
bare `OUTPUT` (without `INTO`) fails outright with error 334 — there is no graceful fallback.
It will be enabled once verified against a real SQL Server instance.

Batched inserts: `insertBatchAs` back-fills only when you pass a **named non-const
`std::vector<T>`** (the entities must be mutable); a temporary or const vector selects the
non-back-filling overload. Under the hood PostgreSQL collects one `RETURNING` result set per row,
Oracle reads back one `RETURNING ... INTO` output bind per row, while MySQL reads
`mysql_stmt_insert_id` after each execution of the batch's reused prepared statement.

### Lenient / strict (missing columns configurable; type mismatch and NULL always error)

A type mismatch or NULL landing in a non-`optional` member is an **error** (`ErrorCode::MappingError`): no default values, no half-built objects. Missing and extra columns are lenient by default and can each be tightened:

| Case | Default behaviour | Tighten with |
|---|---|---|
| Declared column missing from the result set | **Skipped** (member keeps its default-constructed value) | `.missingColumns(MissingColumns::Error)` |
| Undeclared extra column in the result set | **Ignored** (keeps `SELECT *` working) | `.extraColumns(ExtraColumns::Error)` |
| NULL into a non-`optional` member | Error | — |
| Narrowing such as `int64 -> int32` | Range-checked; overflow is an error | — |
| Lossy/textual conversions (`Decimal -> double`, `Blob -> string`) | Rejected by default | explicit `FieldFlags::Lossy` / `Textual` |
| `queryOneAs` matched more than one row | Error | — |

> A missing column is not the same as NULL: the former is skipped, the latter errors. The implementation must
> test presence with `row.data().find()`, never `Row::at()` — `at()` returns a static NULL for a missing column,
> disguising "you forgot to SELECT this column" as "this column is NULL".

### Boundaries with existing features

- **Query cache**: only the raw `ResultSet` is cached, mapping runs after a hit — entities never enter the cache.
- **Redaction**: mapping happens after `afterExecution`, so entities see redacted values.
- **Async**: call `client.queryAsync()` first, then pass its `ResultSet` to `mapping::fromRows<T>()`; use synchronous `queryEachAs(client, ...)` to stream large results.

## PostgreSQL arrays / composites / geometric types

Previously PostgreSQL `ANYARRAY`, row types, and geometric types all degraded to raw strings in the
driver (`{1,2,3}` / `(a,b)` / `(1,2)`). `common::Value` now carries two more alternatives for them;
geometric types ride on `Json` holding the **canonical PG text**.

### The two new Value alternatives

```cpp
struct Array     { std::vector<Value> items; };                          // may nest
struct Composite { std::vector<std::pair<std::string, Value>> fields; }; // ordered + lookup by name

using ValueBase = std::variant<..., Blob, Array, Composite>;
struct Value : ValueBase { using ValueBase::ValueBase; };
```

`Value` changed from a `variant` **alias into a derived struct** — the only workable shape for a
recursive variant (since C++17 `std::vector<T>` allows an incomplete `T`). The existing
`std::get_if<T>(&v)` / `std::holds_alternative<T>(v)` / `std::get<T>(v)` all keep working; **the one
exception is `std::visit`**, whose support for derived variants differs across standard library
implementations, so use `common::visitValue(visitor, v)` uniformly.

`Composite::find(name)` returns `const Value *`, or `nullptr` on a miss (defined in `types.cpp`,
because instantiating `std::pair<std::string, Value>` requires `Value` to be complete).

### Read side

| Column type | Before | Now |
|---|---|---|
| `INT4[]` / `TEXT[]` | `"{1,2,3}"` string | `Array`, each element restored per its own OID (`int64` / `string` …) |
| `INT4[][]` multidimensional | `"{{1,2},{3,4}}"` | `Array` nesting `Array` |
| Named composite type (`CREATE TYPE ... AS` / table row type) | `"(a,b)"` string | `Composite`, field names and types read from `pg_attribute` |
| `RECORD` (anonymous `ROW(...)`) | string | **still a string** — the server exposes no field metadata, so it cannot be split |
| `point` / `lseg` / `path` / `box` / `polygon` / `line` / `circle` | `"(1,2)"` string | `Json{ canonical PG text }`, parsed by the 7 structs such as `PgPoint` |
| NULL array element | folded into the string | `nullptr` (so `{NULL,a}` stays distinguishable from the empty string in `{,a}`) |

Geometric values ride on `Json` rather than gaining a new alternative so that they can be **written
back verbatim**: a PG `point` column does not accept `{"x":1,"y":2}`, only `(1,2)`. Call
`common::pgGeometryToJson(...)` yourself when you want structured JSON.

### Write side (parameter binding)

```cpp
common::Array tags;  tags.items = {Value{"red"}, Value{"blue"}};
common::Composite addr; addr.fields = {{"city", Value{"Shanghai"}}, {"zip", Value{"200000"}}};

client.execute("INSERT INTO t (tags, addr, pt) VALUES (?, ?, ?)",
              Params{ Value{tags}, Value{addr},
                      Value{common::Json{common::pgFormatPoint(common::PgPoint{1, 2})}} }, n);
```

The driver renders `Array` / `Composite` into PG array / row text and sends them as a **text
parameter**, leaving the target column type to be inferred by the server — so do **not** add a manual
`::text[]` cast in the SQL. A bare `SELECT $1` with no column context will be treated as `text` by
PG. MySQL, Oracle, and ODBC return `NotSupported` for `Array` / `Composite` parameters instead of
silently binding NULL.

### Mapping-layer binding

| Member type | Bind target |
|---|---|
| `std::vector<int>` / `std::vector<std::string>` / … | `Array` (each element goes through the element converter) |
| `std::vector<std::vector<int>>` | nested `Array` |
| `std::optional<std::vector<T>>` | NULL → `nullopt` |
| `common::Array` / `common::Composite` | passed through unchanged |
| `common::PgPoint` / `PgLine` / `PgLseg` / `PgBox` / `PgPath` / `PgPolygon` / `PgCircle` | `Json` (PG text), both directions |

The 7 geometric structs live in `include/sqlconduit/common/pg_types.h`, with matching
`pgParseXxx` / `pgFormatXxx`, and are usable without a driver (`src/common/pg_types.cpp` does not
link libpqxx).

### OID metadata cache

A composite type's OID is **assigned at runtime**, so the driver must consult `pg_type` /
`pg_attribute` to learn how many fields that OID has and of what types. On the **first result set a
connection produces**, the driver lazily loads the full `pg_type` plus composite field tables and
caches them:

- Type changes made afterwards are not automatically visible. After creating a type, call
  `PostgresConnection::refreshTypeCache()` (a method outside `IDatabaseConnection`, so you need the
  concrete type in hand);
- Fallback: reading an unknown type in the user range (OID ≥ 16384) marks the cache stale and
  **reloads once on the next statement**;
- A load failure never fails the query — it degrades to raw strings, exactly as before.

The text codecs in `pg_types.h` (array/composite element splitting, quote escaping, the 7 geometric
grammars) do not depend on libpqxx, which is why `tests/sqlconduit_pg_types_test.cpp` can unit-test
them without a live database.

## Oracle driver (OCI)

Oracle uses the official **OCI** (Oracle Call Interface) rather than ODBC, gated by
`SQLCONDUIT_ENABLE_ORACLE`. Identifiers are quoted with **double quotes** like PostgreSQL, and are
**not case-folded** — Oracle folds unquoted identifiers to upper case, so sqlconduit always quotes them,
meaning you must write the same casing in SQL that you used at `CREATE TABLE` time.

### Dependency & build

OCI is not distributed through system package managers: install the **Oracle Instant Client**
(Basic or Basic Lite + SDK) manually.

```bash
# Linux example (Debian / Ubuntu; official zip or rpm both work)
unzip instantclient-basiclite-linux.x64-*.zip -d /opt/oracle
unzip instantclient-sdk-linux.x64-*.zip      -d /opt/oracle
echo /opt/oracle/instantclient_* > /etc/ld.so.conf.d/oracle-instantclient.conf && ldconfig

cmake .. -DSQLCONDUIT_ENABLE_ORACLE=ON \
  -DOCI_INCLUDE_DIR=/opt/oracle/instantclient_21_12/sdk/include \
  -DOCI_LIBRARY=/opt/oracle/instantclient_21_12/libclntsh.so
```

CMake runs `find_path(oci.h)` + `find_library(clntsh oci)`; when auto-detection fails it issues
**`FATAL_ERROR`** (it will not silently disable the driver) and tells you to pass the two variables
above.

### Connection & session setup

Prefer the Oracle-specific block so that service names, SIDs, wallets, and generic database fields
do not have overlapping meanings:

```yaml
datasources:
  - name: ora
    type: oracle
    host: db.example.com
    port: 1521
    user: app
    password_env: ORACLE_PASSWORD
    connection_timeout_ms: 5000
    query_timeout_ms: 30000
    tls:
      enabled: true
      verify_peer: true
    oracle:
      service_name: APP_PDB       # mutually exclusive with sid
      wallet_location: /opt/oracle/wallet
      server_cert_dn: CN=db.example.com,O=Example
      charset_id: 873             # AL32UTF8
      lob_max_bytes: 4194304
      blob_bind: auto             # auto / raw / lob
```

Connection targets have a fixed precedence: `extra.connection_string` > `dsn` > a generated Oracle
Net descriptor. The first two are passed to OCI unchanged, so SQLConduit cannot safely add `tls` settings;
put TCPS and certificate verification in that value or the Oracle Net client configuration. Combining
either form with a `tls` block is rejected instead of silently ignoring security settings. Generated
descriptors require exactly one of `oracle.service_name` and `oracle.sid`. The legacy `database` field
remains a service-name alias, and the old `extra.service_name / sid / charset_id / lob_max_bytes /
blob_bind` keys remain compatible, but new configurations should use the `oracle` block.

`connection_timeout_ms` is emitted as both `CONNECT_TIMEOUT` and `TRANSPORT_CONNECT_TIMEOUT`, so it
applies before `OCILogon2` completes. `tls.enabled=true` selects TCPS; `verify_peer` controls
`SSL_SERVER_DN_MATCH`, `server_cert_dn` can pin the server certificate DN, and `wallet_location`
selects the wallet. For Oracle, `tls.ca` is accepted only as a compatibility alias for
`oracle.wallet_location`. OCI does not consume `tls.cert / tls.key` directly, so those fields are
rejected; import the client certificate and key into the wallet instead.

The environment handle is created with `OCIEnvNlsCreate` and **pins the client character set to
AL32UTF8 (charset id 873)** instead of depending on `NLS_LANG`. Without `NLS_LANG`, OCI assumes the
client buffer is US7ASCII, so multi-byte data such as Chinese is silently mangled. To use a
different character set (for example `UTF8` = 871 on a legacy database), set
`oracle.charset_id` on the data source.

Right after connecting, the driver runs **four
`ALTER SESSION` statements** pinning `NLS_DATE_FORMAT`, `NLS_TIMESTAMP_FORMAT`,
`NLS_TIMESTAMP_TZ_FORMAT`, and `NLS_NUMERIC_CHARACTERS='.,'`. Result sets are fetched **as text**,
so without pinning these four the client environment (e.g. `NLS_LANG`) would decide how the same
SQL parses on different machines.

### Type mapping

| Oracle type | `common::Value` | Notes |
|---|---|---|
| `CHAR` / `VARCHAR2` / `CLOB` / `LONG` | `string` / `Clob` | |
| `NUMBER(p, 0)` with p ≤ 18 | `int64` | no fractional part and no overflow |
| `NUMBER` beyond the int64 range | `uint64` / `Decimal` | original decimal text preserved |
| `NUMBER(p, s)` with scale, `BINARY_FLOAT/DOUBLE` | `double` / `Decimal` | `Decimal` wins when scale > 0 |
| `DATE` / `TIMESTAMP` / `TIMESTAMP WITH TZ` | `Timestamp` | Oracle `DATE` carries a time component, so it is not narrowed to `Date` |
| `RAW` / `BLOB` | `Blob` | round-trips through hex |
| `ROWID` / `UROWID` | `string` | |
| `INTERVAL DS` / `INTERVAL YM` | `IntervalDaySecond` / `IntervalYearMonth` | preserves canonical text while distinguishing both interval classes |

LOBs are read via `OCILobRead2` into a `Blob`; anything past `oracle.lob_max_bytes` (default 4 MB)
returns `NotSupported` rather than being silently truncated.

**Writes use one of two binds**, because Oracle's `RAW` and `BLOB` columns accept different parameter
types and the target column is not known at bind time:

| Condition | Bind | Works with |
|---|---|---|
| `Blob` ≤ 4000 bytes (default) | `SQLT_BIN` raw | `RAW` (and small `BLOB` values via server-side implicit conversion) |
| `Blob` > 4000 bytes | temporary `BLOB` locator (`OCILobCreateTemporary` + `OCILobWrite2` + `SQLT_BLOB`) | `BLOB` |
| `oracle.blob_bind=lob` | always locator | `BLOB` |
| `oracle.blob_bind=raw` | always raw | `RAW` |

Staying on `SQLT_BIN` past 4000 bytes hits ORA-01461 / ORA-22835, so the driver switches to a
locator automatically. Past 32767 bytes with an explicit `blob_bind=raw` it returns `NotSupported`.

### Placeholders & generated keys

`?` in SQL is rewritten to `:n` (1-based) before `OCIBindByPos`; the rewriter skips `?` inside
strings, identifiers, and comments, and leaves PL/SQL `:=` alone.

Oracle's `RETURNING` **requires `INTO`**, so hand-written SQL must be:

```cpp
ds->execute("INSERT INTO t(name) VALUES(?) RETURNING id INTO :2", n, keys);
```

`:1` is taken by `VALUES(?)`, so returned columns start at `:2`. The driver parses the
`RETURNING ... INTO` column list and bind positions, binds them as output buffers, and reads them
back after execution. The entity-mapping `insertAs` / `insertBatchAs` helpers **append
`RETURNING <generated columns> INTO :<n+1>` automatically**, so you do not write it by hand.

### Transactions & savepoints

`begin()` only sets an internal flag (OCI has no explicit BEGIN — the transaction opens implicitly
on the first DML); with `TransactionOptions` it issues `SET TRANSACTION READ ONLY` /
`ISOLATION LEVEL ...`. Savepoints map to `SAVEPOINT` / `ROLLBACK TO SAVEPOINT`; Oracle has **no
`RELEASE SAVEPOINT`**, so `releaseSavepoint()` is a no-op. `cancel()` issues `OCIBreak`.

### Errors and SQLSTATE

OCI's `OCIErrorGet` does not populate its sqlstate argument, so the driver maintains its own
`ORA-xxxxx -> SQLSTATE` table (`common::oracleSqlState()`). This is not cosmetic:
`Status::databaseError()` **derives `ErrorCode` from the SQLSTATE**, so without it the error
classification and retryability flags are lost:

| ORA | SQLSTATE | Derived result |
|---|---|---|
| ORA-00001 unique constraint | `23000` | `ConstraintViolation` |
| ORA-01400 NOT NULL | `23502` | `ConstraintViolation` |
| ORA-02290 / 02291 / 02292 check / foreign key | `23514` / `23503` | `ConstraintViolation` |
| ORA-00060 / 00054 / 08177 | `40001` | `Deadlock`, `retryable=true` |
| ORA-01013 cancellation | `57014` | `Cancelled` |
| ORA-03113 / 03114 / 03135 connection lost | `08S01` | `connectionBroken=true` |
| ORA-00942 / 00904 / 00933 | `42S02` / `42S22` / `42000` | caller's fallback code |

An ORA code that is not in the table yields an empty SQLSTATE and falls back to the caller's code —
the driver **never invents a SQLSTATE**.

### Procedures, OUT parameters, and named types

The public call model uses `common::CallParam` to describe `In` / `Out` / `InOut`, the expected
`ValueType`, output capacity, and database type name. `common::CallOutput` returns scalar outputs and
REF CURSOR result sets together:

```cpp
using namespace sqlconduit::common;
CallParams params{
    CallParam{Value{std::int64_t(7)}},
    CallParam::out(ValueType::String, 1024),
    CallParam::refCursor()
};
CallOutput result;
auto status = client.call("BEGIN report_pkg.run(?, ?, ?); END;", params, result);
// result.outParams[0] is the scalar OUT; result.sets[0] is the REF CURSOR
```

For Oracle procedures, `util::call()` generates the PL/SQL block and uses the same bind path. A pure
OUT, or a null INOUT, must declare its `ValueType`; string capacity is controlled with `maxBytes`, so
the driver never guesses the output type.

Named collections and objects use `TypedArray{typeName, items}` and
`TypedComposite{typeName, fields}`. For procedure IN parameters, the driver safely expands them into
Oracle type constructors and binds every member; type names are restricted to dotted identifiers,
and object fields are passed in declaration order. OCI named-object OUT/INOUT and BLOB OUT are not
implemented yet and return `NotSupported` instead of degrading to strings or NULL.

### Capability status and development boundaries

The following items are grouped by cause; `NotSupported` no longer ambiguously means "will never
be developed":

- **Public API extension completed**: `TypedArray` / `TypedComposite` carry database type names, two
  strongly typed interval values are part of `common::Value`, and `CallParam` / `CallOutput` express
  OUT, INOUT, and REF CURSOR. Oracle now supports scalar outputs, REF CURSOR, and named-type
  constructors in procedure IN parameters.
- **OCI object descriptors still pending**: named-object OUT/INOUT and BLOB OUT return
  `NotSupported`. This is now a driver object-lifetime/type-description concern, not a limitation of
  the public API.
- **Driver capabilities now implemented**: `openCursor()` uses a pausable OCI statement, while
  `queryAll()` reads Oracle 12c+ implicit results in order through `OCIStmtGetNextResult`.
  `supportsMultipleResultSets()` returns true when the client OCI exposes that interface.
- **Native batch optimization now implemented**: batches without `RETURNING`, Blob/LOB values, or
  oversized text use `OCIBindArrayOfStruct` plus one `OCIStmtExecute`, with per-iteration counts from
  `OCI_ATTR_DML_ROW_COUNT_ARRAY`. Generated-key, LOB, oversized-value, and older-client cases safely
  fall back to the transactional per-row implementation. A failure rolls back the whole array DML
  when SQLConduit owns the transaction; caller-owned transactions remain under caller control.
- **Now implemented**: `makeDropRoutineSql(..., ifExists=true)` uses an anonymous PL/SQL block and
  suppresses only ORA-04043 (object does not exist); every other error is re-raised. With
  `ifExists=false`, it emits a strict plain `DROP`.
- `connection_timeout_ms` constrains connection and transport establishment in the Oracle Net
  descriptor, while `query_timeout_ms` maps to `OCI_ATTR_CALL_TIME`; TCPS, the wallet, and server DN
  verification are represented explicitly in generated descriptors;
- `escapeLiteral`'s Blob path uses `HEXTORAW`, but `allowsLiteralInterpolation()` returns false, so it
  is never actually invoked.

The type layer in `oracle_types.h` does not depend on the OCI headers, so
`tests/sqlconduit_oracle_types_test.cpp` runs as a pure unit test with no Instant Client. Only
`tests/sqlconduit_oracle_integration_test.cpp` needs a real database (connect info via the
`SQLCONDUIT_TEST_ORACLE_*` environment variables).

## Routines and indexes (v0.5.1: lifecycle and call protocol for functions / procedures / indexes)

`sqlconduit/util.h` provides `sqlconduit::common::util`. It owns the **call protocol** and the **lifecycle**;
it does **not** translate SQL dialects — routine bodies (`BEGIN ... END` / `$$ ... $$` / `AS ...`)
are written by the application in the target dialect.

### Dialects

```cpp
enum class Dialect { Auto, MySQL, Postgres, SqlServer, Oracle };
```

`Auto` is inferred from the data source driver type (`mysql*` -> MySQL, `postgres*` -> Postgres,
`oracle*` / `ora*` / `oci*` -> Oracle, `odbc*` / `mssql*` -> SQL Server). When detection fails it returns `Auto`, and every entry point
that must generate SQL then answers `NotSupported` — the middleware **never guesses a dialect**.
Pass an explicit `Dialect` for custom or mock drivers.

### Call protocol (`makeCallSql`)

| Dialect | No result set | With result set |
|---|---|---|
| MySQL | `CALL p(?, ?)` | `CALL p(?, ?)` |
| PostgreSQL | `CALL p(?, ?)` (procedure) | `SELECT * FROM f(?, ?)` (function) |
| SQL Server | `EXEC p ?, ?` | `{CALL p(?, ?)}` |
| Oracle | `BEGIN p(?, ?); END;` | `SELECT * FROM TABLE(f(?, ?))` (table function)<br>`SELECT f(?) FROM DUAL` (scalar function) |

Asking a PostgreSQL procedure for a result set yields `NotSupported` (PG procedures return no
result set; use a function). Oracle procedures with a result set or OUT parameters also yield
`NotSupported` (they need `REF CURSOR` / `DBMS_OUTPUT` binding, which does not line up with the
other dialects); scalar functions go through `DUAL`, table functions through `TABLE()`.
Oracle has no native `CREATE ... IF EXISTS`. For a drop with `ifExists=true`, sqlconduit wraps `DROP` in
anonymous PL/SQL and suppresses only ORA-04043; every other database error is returned normally.

### Create / drop

```cpp
util::CreateRoutineOptions o;
o.dataSource = "main";
o.stripDelimiter = true;          // default: strip DELIMITER directives from scripts and log it
util::createRoutine(client, "CREATE PROCEDURE p() BEGIN SELECT 1; SELECT 2; END", o);

util::RoutineRef ref{"public.p", util::RoutineKind::Procedure, "pg"};
util::DropRoutineOptions d;
d.cascade = true;                 // PostgreSQL only; other dialects -> NotSupported
util::dropRoutine(client, ref, d);
```

`replace` (`CREATE OR REPLACE`) is PostgreSQL only and `ifNotExists` is supported by no dialect in
this matrix — both answer `NotSupported`.

### Indexes

```cpp
util::IndexSpec spec{"t", "idx_t_a", {"a", "b"}};
spec.unique = true;
spec.usingMethod = "BTREE";       // MySQL: after the column list; PG: after ON; SQL Server: rejected
util::createIndex(client, spec);
util::dropIndex(client, "t", "idx_t_a");
```

`ifNotExists` / `concurrent` are PostgreSQL only, and `CONCURRENTLY` inside a transaction block
returns `TxError` (PG semantics). The column list is passed through verbatim, so expressions such
as `lower(name)` are allowed.

### Structured calls: multiple result sets and OUT / INOUT

```cpp
util::RoutineRef proc{"p", util::RoutineKind::Procedure, "my"};

// IN only — the pool path is enough, every result set comes back in one call
util::CallParams params;
params.emplace_back(common::Value(std::int64_t(7)));
util::CallResult r;
util::call(client, proc, params, r);
// r.sets: every result set produced; r.rowCount(): rows across all of them

// OUT / INOUT — the Session overload is required
params.emplace_back(util::CallParam{util::ParamDirection::Out, common::Value(std::int64_t(0))});
client.transaction("my", [&](core::Session &s) { return util::call(client, s, proc, params, r); });
// r.outParams[0] is the OUT value

// affected rows only: returnsRows = false
util::CallOptions o;
o.returnsRows = false;
util::call(client, proc, params, r, o);
```

| Dialect | OUT | INOUT | Mechanism / limit |
|---|---|---|---|
| MySQL | ✅ needs `Session` | ✅ needs `Session` | `CALL p(?, @sqlconduit_out_1)` then `SELECT @sqlconduit_out_1` on the same connection; INOUT also runs `SET @sqlconduit_out_0 = ?` first |
| PostgreSQL (function) | ✅ pool path | ✅ pool path | The values are the leading N columns of the `SELECT * FROM f(...)` result row |
| PostgreSQL (procedure) | ❌ | ❌ | PG's `CALL` does not hand OUT values to the client → `NotSupported` |
| SQL Server | ❌ | ❌ | Requires `DECLARE @var <type>` first; SQLConduit cannot infer the type → `NotSupported` |

The asynchronous util wrappers were removed. Use synchronous `util::call(client, ...)` for multiple
result sets and its `Session` overload when OUT / INOUT parameters require connection affinity.

Multiple result sets depend on driver capability: MySQL implements real `mysql_next_result`
collection; other drivers fall back to a single result set. MySQL's `query` / `execute` now drain
the remaining result sets (otherwise the connection is stuck in `Commands out of sync`); dropped
sets are logged as WARN with a hint to use `queryAll()`.

### Script execution (directory / file list / in-memory)

`util` also offers bulk script execution: `runScriptsInDir` (recursive / flat `.sql` collection),
`runScripts` (explicit file list) and `runScriptText` (in-memory script). Statement splitting via
`splitSqlScript` runs three passes — first masking string literals and line/block comments, then the
whole `BEGIN/CASE/IF/LOOP/WHILE/REPEAT … END` compound block, then splitting on unmasked `;` and
dropping blank fragments — so semicolons inside a MySQL procedure body are never split by mistake.

- Governance: each statement goes through `detail::runDdl`, the same path as `createRoutine` / `createIndex` (pinned to primary, `shadow` cleared, `NonIdempotent` by default, cache invalidated).
- Errors: a `readSqlFile` failure or missing directory yields `ErrorCode::IoError`; with `stopOnError=true` (default) it stops at the first error, with `false` it runs everything and the last error wins; per-file `ScriptResult` carries `path/status/statements/executed`.

### Governance (invariants)

| # | Behaviour |
|---|---|
| I1 | DDL / index operations are pinned to the primary: the request's `shadow` flag is cleared, so they never land on a shadow database |
| I2 | Defaults to `Idempotency::NonIdempotent` — no retries on failure; declare `Idempotent` explicitly to retry per `max_attempts` |
| I3 | A structural change invalidates that data source's query cache (guaranteed by core `markWrite()`) |
| I4 | Auditing still applies: allow/deny lists, read-only and `require_limit_select` all stay — only "semicolons inside a routine body" is exempt |
| I5 | Unsupported dialect combinations answer `NotSupported`; never a silent downgrade |
| I7 | Every util operation receives an explicit `Client&` and shares that client's governance state and error codes |

### Auditing and routine bodies (the core bug fixed in v0.5.1)

MySQL / SQL Server routine bodies contain top-level semicolons (`BEGIN SELECT 1; SELECT 2; END`),
and the old "multiple statements" rule treated that as two statements, **hard-blocking** it when
`action=block`. PostgreSQL `$$ ... $$` bodies were already masked as literals, so the bug only ever
surfaced on MySQL / Oracle / ODBC.

`hasMultipleStatements(sql, allowRoutineBody=true)` now masks the whole `BEGIN ... END` region
(including nested `IF` / `CASE` / `LOOP` blocks) before judging the remainder. Routine bodies pass,
while `CREATE PROCEDURE ... END; DROP TABLE t` is **still blocked**.

### Known limitations

1. **Multiple result sets**: MySQL / SQL Server `CALL` now collects every result set; other drivers fall back to one.
2. **OUT / INOUT parameters**: supported for MySQL (needs `Session`) and postgres functions; postgres procedures and SQL Server return `NotSupported`.
3. **DDL inside a transaction**: MySQL commits implicitly and cannot roll back; util cannot change that, so DDL runs outside transactions by default.
4. **No dialect translation for routine bodies**: keep one script per dialect and let util manage and run them.

## Observability

Full SQL, slow SQL, and pool metrics are configured via `observability`; full parameter values are off by default:

```json
{
  "observability": {
    "sql_log": {
      "enabled": false,
      "mode": "template",
      "level": "debug",
      "slow_only": false,
      "sample_rate": 1.0,
      "max_sql_length": 8192,
      "max_param_length": 256,
      "include_string_values": false,
      "include_blob_values": false
    },
    "slow_sql": {
      "enabled": true,
      "threshold_ms": 500,
      "aggregate_capacity": 1000,
      "recent_capacity": 200,
      "retain_rendered_sql": false,
      "max_sql_length": 4096,
      "histogram_buckets_ms": [10, 50, 100, 200, 500, 1000, 3000, 10000]
    },
    "pool_metrics": { "enabled": true },
    "stats_report": {
      "enabled": true,
      "interval_ms": 60000,
      "file": "logs/sqlconduit_stats.log",
      "format": "text",
      "include_pool": true,
      "include_slow_sql": true,
      "slow_sql_limit": 10
    }
  }
}
```

`stats_report` is sampled on the `interval_ms` cadence by a background thread and appended to `file` (parent directory auto-created; if `file` is empty it only goes to the logger). `format` supports `text` (multi-line, human-readable) and `json` (one object per line). `interval_ms` below 1000 is silently raised to 1000 to avoid high-frequency file writes slowing the business in turn. The persisted content matches the口径 of `allPoolStats()` / `slowSqlStats()`. A stats failure always only swallows the exception and never affects the business.

`sql_log.mode="full"` renders parameters in the actual driver dialect, but is still for diagnostics only — database execution continues to use native parameter binding. Strings and BLOBs may contain passwords, tokens, or personal data, and only enter the log after the corresponding `include_*_values` is explicitly turned on; both SQL and individual parameters have length caps.

```cpp
client.setObserver([](const sqlconduit::common::OperationEvent& event) {
    // event: data source, operation type, duration, structured status, row count, and SQL fingerprint.
    // When neither SQL logging nor slow SQL is enabled, by default it still carries no SQL or parameters.
});

auto topSlow = client.slowSqlStats(20, "main");       // sorted by average duration
auto recent = client.recentSlowSql(50, "main");      // sorted by most recent
client.clearSlowSqlStats();

sqlconduit::core::ConnectionPool::Stats stats;
if (client.poolStats(stats, "app")) {
    // min/max, utilization(), idle/borrowed/waiting, high-water marks, borrow-wait duration, eviction counts, etc.
}

auto physicalPools = client.allPoolStats();
```

Slow SQL uses parameterized-template fingerprint aggregation, with fixed capacity and a duration histogram to bound memory. Observer exceptions are isolated and do not change the database operation result. A group's `poolStats` aggregates its members, while `allPoolStats` returns every physical pool — handy for locating a specific primary or replica.

### Trace context (traceId / spanId)

`OperationEvent` and `SlowSqlRecord` carry two fields `traceId` and `spanId` (W3C `traceparent` shape: 32 / 16 lowercase hex), auto-injected by `Observability::emitSql` from `ContextScope::current()` as the very first thing it does:

```cpp
#include "sqlconduit/common/context.h"
sqlconduit::common::SqlContext ctx;
ctx.traceId = "4bf92f3577b34da6a3ce929d0e0e4736";     // 32 hex
ctx.spanId  = "00f067aa0ba902b7";                       // 16 hex (optional)
sqlconduit::common::ContextScope scope(ctx);

ds.execute("UPDATE t SET v = ? WHERE id = ?", ...);
// When the event hits the observer / sql_log / slow-Sql path, event.traceId / spanId are already filled.
```

**Key contracts**:
- **`traceId` is never generated** — when there's no caller-side context, both fields stay empty;
  "phantom trace" is never emitted (same source as the "no phantom span" rule for `nextSpanId`).
- **`spanId` follows the caller when available**, otherwise it is auto-generated as 16 hex per
  statement (a thread-local counter — not unique across threads, but never repeated inside one trace)
  so the natural "one HTTP request = many SQL statements" granularity is preserved.
- **`emit` outside `emitSql` doesn't read ctx** — `Begin` / `Commit` / `Rollback` and other
  non-SQL operations keep their trace empty, never faking a trace for a non-existent SQL chain.
- **Log format** — when `sql_log.mode == "full"` and trace is non-empty, the line ends with
  `trace=... span=...` so you can pull a window by trace, without polluting legacy no-trace links.
- **Async propagation is automatic** — `Client::*Async` snapshots the context at submission, so
  worker threads restore it with `ContextScope` before executing; the caller
  never has to thread the context manually.

**W3C `traceparent` parse and format**:

```cpp
auto ctxOpt = sqlconduit::common::parseTraceparent(
    "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
// Validation: length must be exactly 55; version must be `00`; trace-id must not be all 0;
// trace-id / span-id must be valid hex. Invalid returns std::nullopt; business decides
// whether to drop or fall back.

auto parent = sqlconduit::common::formatTraceparent(traceId, spanId);
// Strict 55 bytes: `00-<32 hex>-<16 hex>-<01 flags>` (flags default to 01 = sampled).
```

`parseTraceparent` and `formatTraceparent` follow W3C Trace Context §3.2's fixed 55-byte shape
and are interoperable with OpenTelemetry / Jaeger. The flags segment is the sampling bit,
parsed independently from trace/span fields, and cannot reverse-contaminate them.

### Traffic / redaction tags (shadow / transformed)

Two extra booleans on `OperationEvent` let monitoring / alerting / billing separate
production vs shadow traffic and original vs redacted results without introducing a
second event stream:

| Field | Data source | When `true` | Key invariant |
|---|---|---|---|
| `shadow`     | emitSql reads the top `SqlContext.shadow` | This SQL ran against a shadow data source | Shadow failures should alert separately; do not share thresholds with production |
| `transformed`| observeSql forwards `ResultSet*`; emitSql reads `result->transformed` | SPI mutated / clipped / redacted the result set | Even failures must be flagged — compliance asks "did the redaction path itself misbehave" |

```cpp
sqlconduit::common::SqlContext ctx;
ctx.tenantId = "t-acme";
ctx.shadow   = true;            // this tenant routes to the shadow DB
sqlconduit::common::ContextScope scope(ctx);

// SPI afterExecution sets view.result->transformed = true above
client.setObserver([](const sqlconduit::common::OperationEvent &event) {
    if (event.shadow && event.status.ok()) {
        shadowQps[event.dataSource]++;
    }
    if (event.transformed && !event.status.ok()) {
        // failure + redaction: alert — redaction logic itself may be misbehaving
        alert("redaction-failure", event.sqlFingerprint);
    }
});
```

**Key conventions**:

- **Synchronous shadow marking**: `runWithInterceptors` pushes the `onRoute` decision
  as a `ContextScope` onto the thread stack, then `emitSql` reads from the top of the
  stack as its very first action — so the marking uses the same decision as
  `readTarget` / `writeTargets`. No "marked shadow but routed to primary" inconsistency.
- **Asynchronous shadow marking**: `Client::*Async` snapshots the context at submission,
  and the worker restores it with `ContextScope` before execution — the marking crosses
  threads with the op and cannot leak into the next submission.
- **`transformed` only comes from queries**: write / batch / stream / executePrepared
  don't carry a `ResultSet`; `observeSql` passes `nullptr` for them and
  `event.transformed` stays default-false — failed writes are NOT counted as
  "redaction failures"; the semantics stay unambiguous for callers.
- **Alerting thresholds**: separate alerts for shadow traffic (high QPS, looser error
  tolerance) vs production; redaction failures deserve a dedicated alert, because part
  of the data may already have hit logs / the network even when the transaction failed.

Tests: `tests/sqlconduit_observer_event_test.cpp` (22 assertions / 8 scenarios — incl.
failed events must still carry both flags, because alert attribution needs them).

### Metrics export (Prometheus text adapter)

M3 exposes pool metrics and slow SQL statistics as Prometheus text format (0.0.4).
**The library does not embed an HTTP server** — the `/metrics` endpoint is the application's
or sidecar's responsibility. This section shows how to feed the data source to them.

#### 1. Register a pool metrics observer

```cpp
#include "sqlconduit/common/observer.h"

// DatabaseManager::init() already calls setPoolMetricsCollector(this { return allPoolStats(); }),
// so the collector is normally already in place. Override it only if you have a different source.
sqlconduit::common::Observability::setPoolMetricsObserver(
    [](const sqlconduit::common::PoolMetricsEvent &e) {
        // e is delivered every StatsReportConfig.interval_ms (or call samplePoolMetrics() on demand).
        const auto text = sqlconduit::exporters::toPrometheusText(e, {});
        // text feeds your Prometheus scraper (pushgateway / HTTP handler).
    });
```

Alternatively, skip the observer and pull on demand:

```cpp
const auto pools = sqlconduit::common::Observability::samplePoolMetrics();
```

#### 2. Prometheus text format

```cpp
const auto pools = sqlconduit::common::Observability::samplePoolMetrics();
const auto slow  = sqlconduit::common::Observability::slowSqlStats(100);
const auto text  = sqlconduit::exporters::toPrometheusText(pools, slow);

// Key metric names (default prefix="sqlconduit"):
//   sqlconduit_pool_connections{data_source="app",state=...}
//   sqlconduit_pool_connections_idle / _borrowed / _max / _min
//   sqlconduit_pool_utilization_ratio{data_source="..."}
//   sqlconduit_pool_waiting{data_source="..."}
//   sqlconduit_pool_borrow_requests_total / _successes / _timeouts / _wait_seconds_total
//   sqlconduit_pool_connections_created_total / _closed_total
//   sqlconduit_pool_validation_failures_total / _leak_warnings_total
//   sqlconduit_slow_sql_count{data_source="...",fingerprint="..."}
//   sqlconduit_slow_sql_errors / _timeouts / _duration_seconds_sum / _max
//   sqlconduit_slow_sql_duration_seconds_bucket{...,le="0.01|0.1|1|+Inf"}
```

#### 3. Important constraints

- **fingerprint is a high-cardinality label** that can blow up a TSDB. Pass
  `maxFingerprintLabels` to `toPrometheusText` to cap the number of slow SQL entries
  (truncated in input order). A reasonable cap like 50 is strongly recommended. Even `0` remains
  subject to the hard `kPrometheusFingerprintSeriesHardLimit=1000`. See the
  [metrics contract](metrics.md) for stable names, types, labels, and compatibility rules.
- **All label values are Prometheus-escaped**: `\\` `\"` `\n` and other control characters
  will not break parsing.
- **The `+Inf` bucket always equals `count`**: the cumulative count terminates at the last
  finite bucket, then writes `le="+Inf"` = total samples — the Prometheus histogram convention.
- **Observer exceptions never affect business**: a callback throwing is swallowed, the
  library keeps running; but the exception means the exporter misses this snapshot —
  logging and retries are the caller's responsibility.
- **StatsReporter reuses the existing period**: when `cfg.include_pool=true`,
  `StatsReporter::writeOnce` also calls `samplePoolMetrics()` and drives the observer —
  no need for a separate exporter thread.

## Error codes

`common::Status` carries an `ErrorCode`, convertible to a string via `common::errorCodeToString()`.

| Error code | Meaning |
| --- | --- |
| `Ok` | Success |
| `ConfigError` | Config parse/validation failure |
| `ConnectionFailed` | Connection establishment failure |
| `QueryError` | Query failure / parameter count mismatch |
| `QueryTimeout` | Query or transaction exceeded its deadline |
| `Cancelled` | Operation cancelled |
| `ConstraintViolation` | Unique-key, foreign-key, not-null, etc. constraint conflict |
| `Deadlock` | Deadlock or serialization failure; combine with `retryable` to decide retry |
| `PingFailed` | Heartbeat failed |
| `TxError` | Transaction failure (including callback throwing) |
| `PoolExhausted` | Connection pool exhausted (including borrow-wait timeout) |
| `PoolClosed` | Connection pool already closed (borrowing after `shutdown()`) |
| `CircuitOpen` | Data source is open-circuited, database not reached |
| `RateLimited` | Rate-limited (token bucket empty); not retryable — queue locally or degrade |
| `SqlBlocked` | SQL intercepted by audit policy (e.g. read-only, WHERE-less DML) |
| `Buffered` | Write entered the write buffer, not yet committed (soft degradation; lost on crash; not retried) |
| `NotConnected` | Connection not established / already broken |
| `DriverDisabled` | Driver not enabled at compile time |
| `UnknownDriver` | Unknown data source type |
| `NotSupported` | Driver has not implemented this capability |
| `CursorClosed` | Cursor already closed or called fetch/close after move-from |
| `CursorLimit` | Exceeded per-source concurrent-cursor cap (max_open_cursors != 0) |
| `CursorError` | Cursor operation failed (DECLARE/FETCH/CLOSE or driver row fetch error) |

## Installation & downstream integration

SQLConduit can be installed as a CMake package; downstream uses `find_package(sqlconduit)` directly:

```bash
mkdir -p build && cd build
cmake .. -DSQLCONDUIT_ENABLE_POSTGRES=ON   # enable drivers as needed
cmake --build .
cmake --install . --prefix /usr/local
```

### CMake downstream project

```cmake
cmake_minimum_required(VERSION 3.16)
project(my_app LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)

find_package(sqlconduit REQUIRED COMPONENTS Postgres)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE sqlconduit::postgres)
```

Register the selected driver before initialization:

```cpp
#include <sqlconduit/client.h>
#include <sqlconduit/drivers/postgres.h>

sqlconduit::Client client;
auto status = client.addDriver(sqlconduit::drivers::postgres());
if (status.ok()) status = client.init("database.json");
```

The core target is `sqlconduit::core`; optional targets are `sqlconduit::mysql`,
`sqlconduit::postgres`, `sqlconduit::odbc`, and `sqlconduit::oracle`. Only requested components
resolve their database client libraries. nlohmann/json is a purely build-time private dependency — it is
neither installed nor exported, so it cannot conflict with a system or sibling `nlohmann_json` header.
Be sure to call `client.shutdown()` before exit, to reclaim the pool and heartbeat threads. When
embedding SQLConduit as a subproject, pass `-DSQLCONDUIT_INSTALL=OFF` so it adds no install rules to
the parent project.

### Non-CMake projects (pkg-config)

Installation generates `sqlconduit.pc` for core and one file per built driver, such as
`sqlconduit-mysql.pc`:

```bash
g++ main.cpp $(pkg-config --cflags sqlconduit-postgres) \
    $(pkg-config --libs --static sqlconduit-postgres) -o my_app
```

### Driver client libraries (must read)

The package contains `libsqlconduit_core.a` and separate archives for enabled drivers, but not the database client libraries. `sqlconduitDriverDeps.cmake` discovers a client library only when the downstream requests its matching component. Requesting `Core` alone requires no database SDK.

The downstream machine only needs the matching client development packages:

- Enable MySQL → `apt install default-libmysqlclient-dev`
- Enable PG → install `libpqxx-dev libpq-dev`
- Enable ODBC → install `unixodbc-dev`
- Enable Oracle → install Instant Client (Basic + SDK)

If a library is missing, `find_package` fails during configuration and names the driver it could not satisfy. The Oracle client is usually not on the default search path, so either:

- pass `-DSQLCONDUIT_OCI_LIBRARY_DIR=/path/to/instantclient/lib` in the **downstream** project;
- or set the `ORACLE_HOME` / `LD_LIBRARY_PATH` environment variables (both are honoured);
- or point `CMAKE_PREFIX_PATH` / `CMAKE_LIBRARY_PATH` at the client directory.

> **Expected behavior (out-of-the-box notes)**
> - `SQLCONDUIT_ENABLE_*` are all OFF by default; requesting a component not built into the package fails clearly during CMake configuration.
> - Call `client.shutdown()` before process exit to reclaim the pool and heartbeat threads.

## Extending a new database type

1. Implement `IDatabaseConnection` and `IDriver`, with a lightweight factory header returning `DriverRegistration`.
2. Give the driver its own static CMake target, linked only to `sqlconduit::core` and its client library.
3. Pass its registration to `Client::addDriver()` before `Client::init()`.
4. Match the JSON `type` to `DriverRegistration::type`.

The base connection methods stay minimal; a production driver should additionally override the parameterized `query`/`execute` and make `supportsParams()` return `true`. When native binding is not implemented it returns `NotSupported` explicitly. `queryEach`, `executeBatch`, transaction options, savepoints, and cancellation all have optional extension points; the streaming and batch methods have compatible default implementations, but a large-data driver should override them as cursor / row-by-row fetch and array binding.

Two easy-to-trip contracts:

- **A driver with transaction state must override `inTransaction()`.** The base default returns `false`, which would make `executeBatch`'s default implementation wrap another `begin` inside the caller's already-open transaction — on MySQL that equals an implicit `COMMIT` of the caller's first half.
- **`cancel()` must never let an exception escape.** It is called cross-thread by the transaction-timeout watchdog; an uncaught exception would `std::terminate` the whole process. Wrap it in `try/catch` inside the driver.

## Configuration reference (JSON / YAML)

`ConfigLoader` selects JSON, `.yaml`, or `.yml` from the file extension. Both formats use the same
field mapping, defaults, and safety validation. YAML supports nested mappings, object/scalar
sequences, flow sequences, single/double quotes, and trailing comments.

### JSON Schema and error contract

The formal contract is `config/sqlconduit.schema.json`, using JSON Schema 2020-12. Installed
packages place it at `${prefix}/share/sqlconduit/sqlconduit.schema.json`; CMake consumers can obtain
its absolute path from `sqlconduit_SCHEMA_FILE` after `find_package(sqlconduit)`. Associate a JSON
file with it using `"$schema": "./sqlconduit.schema.json"`. YAML files use the same schema through
the first-line directive `# yaml-language-server: $schema=./sqlconduit.schema.json`, avoiding a
second contract that could drift.

- omitted optional fields use defaults documented in the schema;
- unknown fields, wrong types, invalid enums, and out-of-range values fail instead of being ignored
  or silently clamped;
- runtime validation covers constraints the schema cannot express conveniently, including
  `pool.min <= pool.max`, retry backoff ordering, strictly increasing histogram buckets, unique
  datasource names, valid group references, Oracle connection-mode conflicts, and failover risk
  acknowledgements;
- `password_env` is resolved while loading; a missing variable is a configuration error and
  diagnostics do not reveal password contents;
- YAML uses the same fields, schema, and runtime constraints; the repository template already
  includes the language-server association.

The stable error-code boundary is: syntax, structure, value, environment, and reference failures
return `ConfigError`; a valid configuration whose driver is not registered on the current Client
returns `UnknownDriver`; a registered driver that cannot connect returns `ConnectionFailed`.
Structural diagnostics use `config error [category] at /JSON/Pointer: explanation`. Applications
should branch on `ErrorCode` and treat message text as a human diagnostic rather than parsing it.

| Field | Meaning |
| --- | --- |
| `default_datasource` | Default data source name |
| `heartbeat_interval_ms` | Heartbeat interval; `0` disables periodic heartbeat since 1.2 |
| `pool.enabled` | Whether to enable the connection pool (default `true`); when off, no reuse, no warm-up, not bound by min/max |
| `pool.min` / `pool.max` | Per-source pool min/max connections |
| `pool.borrow_timeout_ms` | Max wait when borrowing a connection; timeout returns `PoolExhausted` (0 = no wait) |
| `pool.idle_timeout_ms` | Reclaim idle connections beyond this to `min` |
| `pool.max_lifetime_ms` | Physical connection max lifetime, rotated on expiry |
| `pool.leak_detection_threshold_ms` | Warn on a borrow exceeding this duration (0 = off) |
| `retry.*` | Max attempts, exponential-backoff bounds, whether to retry writes |
| `circuit_breaker.*` | Consecutive-failure threshold and open duration |
| `rate_limit.*` | Rate limiting: per-source total QPS / per-SQL-fingerprint QPS / burst capacity / fingerprint mode (off by default) |
| `sql_audit.*` | SQL audit: action (block/warn, default warn), WHERE-less DML, LIMIT-less SELECT, read-only interception, fingerprint black/whitelist (off by default) |
| `query_cache.*` | Query result cache: TTL, entry cap, memory cap, replica-only caching (off by default) |
| `prepared_cache.*` | Prepared-statement cache: max handles per connection (default 128; 0 = unlimited), enabled flag (default true) |
| `datasources[].name` | Data source name (unique) |
| `datasources[].oracle.service_name` / `sid` | Oracle service name or SID (mutually exclusive) |
| `datasources[].oracle.wallet_location` / `server_cert_dn` | Oracle TCPS wallet and optional server certificate DN |
| `datasources[].oracle.charset_id` | OCI client character-set ID; defaults to AL32UTF8 (873) |
| `datasources[].oracle.lob_max_bytes` / `blob_bind` | LOB read cap and Blob bind strategy (`auto` / `raw` / `lob`) |
| `datasources[].type` | `mysql` / `postgres` / `oracle` / `odbc` / custom |
| `datasources[].host/port/user/password/database` | Connection parameters |
| `datasources[].dsn` | ODBC data source name |
| `datasources[].extra.unicode_binding` | ODBC string binding: `auto` (default; UTF-8 C buffers for FreeTDS and `SQL_C_WCHAR` for other drivers), `wide`, or `utf8`; strings that are not valid UTF-8 retain legacy narrow binding. FreeTDS narrow binding requires `ClientCharset=UTF-8` in the connection string (or the equivalent DSN setting). Unicode result columns are read as wide characters and converted to UTF-8 independently of the binding option. |
| `datasources[].password_env` | Read password from an environment variable, takes precedence over plaintext `password` |
| `datasources[].query_timeout_ms` | Per-statement execution deadline |
| `datasources[].max_result_rows` | Max rows `query()` may materialize at once; over the limit errors and suggests `queryEach()` (0 = unlimited) |
| `datasources[].tls` | TLS toggle, cert verification, CA / client cert & key |
| `datasources[].extra` | Driver-specific extension parameters |
| `groups[]` | Primary, replica weights, read-after-write window, fallback and failover; automatic promotion requires `acknowledge_external_fencing`, and volatile buffering requires `acknowledge_data_loss_and_duplicates` |

See `config/datasources.json.example` and `config/datasource.yaml.example` for complete templates.

## License

This project is released under the **Apache License 2.0**. The full license text is in the
[`LICENSE`](../LICENSE) file at the repository root.

- Using, modifying, or distributing this project must comply with the terms of that license.
- When referencing this project in source or docs, please keep the copyright and license notices.
- By contributing code, you agree to license your contribution under the Apache-2.0 terms.
