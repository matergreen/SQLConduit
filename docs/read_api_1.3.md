# Bounded reads and pagination (1.3 development)

[中文版](read_api_1.3_zh.md). Include `sqlconduit/sqlconduit.h`, or `query_batches.h` and
`query_page.h`. Existing offset pages retain their defaults. See [pagination](pagination.md)
for raw SQL validation and COUNT rules.

## Typed batches

```cpp
struct User { std::int64_t id; std::string name; };
SQLCONDUIT_ENTITY(User, "users", id, name)
sqlconduit::BatchOptions options;
options.batchSize = 256;
options.operation.timeout = std::chrono::seconds(30);
auto result = client.queryBatches<User>(
    "SELECT id, name FROM users WHERE id >= ? ORDER BY id", {1},
    [](const std::vector<User> &users) {
        for (const auto &user : users) { /* consume */ }
        return true; // false stops after this batch
    }, options);
if (!result.ok()) return result.status;
// result.rows / result.batches / result.stoppedEarly
```

Client and Session support `(sql, Params, consumer, options)`, Statement and BuildResult.
`queryBatchesNamed<T>` accepts named parameters. `withOptions` also supports these calls.
`batchSize` must be positive and the callback nonempty. `options.cursor` forwards driver cursor
options including prefetch settings. The synchronous helper maps one streaming batch at a time;
vendor buffers and application-retained data also consume memory. The callback's vector reference
expires on return. A cursor occupies its connection until close; callbacks must not execute another
command on the occupied Session. Use a different connection for additional work.

The cursor closes on completion, early stop, fetch/mapping errors, cancellation and exceptions.
User callback/mapper exceptions propagate after cleanup. Counters cover successfully delivered
batches; later failure does not roll back prior callback effects. Close errors are reported when
no earlier error exists. Cancellation/deadlines are checked between fetches and callbacks and may
not immediately interrupt a synchronous vendor call. No async batch callback API is introduced.

```cpp
auto consume = [](const std::vector<User> &users) { /* consume users */ return true; };
auto named = client.queryBatchesNamed<User>(
    "SELECT id, name FROM users WHERE id>=:start ORDER BY id", {{"start", 1}}, consume, options);
auto built = sqlconduit::sql::select<User>(sqlconduit::Dialect::Postgres).orderByAsc(&User::id).build();
auto mapped = client.queryBatches<User>(built, consume, options); // Statement also accepted
auto status = client.withSession([&](sqlconduit::core::Session &session) {
    return session.queryBatches<User>(built, consume, options).status;
});
```

## Keyset continuation

```cpp
auto query = sqlconduit::sql::select<User>(sqlconduit::Dialect::Postgres)
    .orderByDesc(&User::id);
sqlconduit::KeysetOptions options;
options.pageSize = 100;
sqlconduit::common::Params after;
for (;;) {
    auto page = client.queryKeyset<User>(query, after, options);
    if (!page.ok()) return page.status;
    for (const auto &user : page.items) { /* consume */ }
    if (!page.hasNext) break;
    after = std::move(page.nextKey);
}
// Async: client.queryKeysetAsync<User>(query, after, options).get()
```

Client supports sync/async and Session supports sync. Both ordinary and typed Builders work.
`buildKeyset(after)` exposes a PageQuery for inspection/execution through page helpers without
totals. KeysetResult contains status, items, hasNext, nextKey, mode, ok() and itemsOrThrow().

Empty `after` starts at the beginning; otherwise its values must match ORDER BY count, order
and types. Mixed directions generate bound lexicographic predicates, e.g.
`(created > ?) OR (created = ? AND id < ?)`. One extra row probes hasNext. nextKey comes from
the last delivered row, never the probe row. Empty results have an empty key: check hasNext
before continuing because an empty key means restart.

Ordering columns must be distinct, unqualified and projected. NULL continuation values are
rejected; **rows with NULL in any ordering column are excluded on every page**, including the
first. Prefer NOT NULL columns. The ordering tuple must be unique, usually by ending with a
primary key; the library cannot verify schema uniqueness. Add a matching composite index.
Do not reuse keys after changing filters, ordering, tenant or collation. Keys are plain owned
values; applications own validation/access control for any externally exposed continuation token.

Keyset has no total or arbitrary page-number jump and avoids a growing OFFSET. It does not
create a cross-request snapshot; concurrent sorting-key updates can still skip/repeat rows.
Use a Session transaction with suitable isolation when a consistent snapshot is required.

## Automatically traverse Keyset pages

```cpp
sqlconduit::KeysetBatchOptions scan;
scan.page.pageSize = 256;
scan.operation.timeout = std::chrono::seconds(30); // whole traversal, including callbacks
auto consume = [](const std::vector<User> &users) {
    for (const auto &user : users) { /* consume */ }
    return true; // false stops after this page; no next query is submitted
};
auto result = client.queryKeysetBatches<User>(query, consume, scan);
if (!result.ok()) return result.status;
// result.rows / batches / stoppedEarly / hasNext / nextKey / mode

auto future = client.queryKeysetBatchesAsync<User>(query, consume, scan);
auto asynchronous = future.get(); // wait outside callbacks
scan.after = result.nextKey; // use this checkpoint when resuming a stopped traversal
```

Client offers sync/async traversal; Session offers sync traversal. Ordinary and typed Builders
are supported, as is withOptions. Both forms snapshot the Builder so callback mutations cannot
change subsequent queries. Empty consumers and invalid plans are rejected before SQL.
An empty result never calls the consumer. Result counters and nextKey cover successfully delivered
pages, including a page whose callback returns false. On later error they preserve that checkpoint;
check status before interpreting hasNext. Prior callback effects are not rolled back. A repeated or
missing continuation key fails instead of looping. The unique, non-NULL ordering rules above apply.

The async path chains one page at a time, owns its Builder/callback and retains the datasource,
without retaining Client, blocking on futures or adding a waiting thread. Callback pages are
delivered serially in order. Callbacks run on completion workers and must return promptly; offload
slow work to an application queue. Both forms retain only the current page and mapping buffers.
References to the callback vector expire on return. Client traversal releases each query's connection;
Session traversal keeps the Session connection pinned. Cancellation/deadline checks bracket page
requests and callbacks. No new page starts after stop/failure/cancellation. Callback exceptions
propagate synchronously or through the async future. mode combines all submitted page modes.

## Page execution policy

```cpp
sqlconduit::PageOptions options;
options.includeTotal = true;
options.execution = sqlconduit::PageExecution::Sequential;
auto pending = client.queryPageAsync<User>(query, options);
```

| Policy | Async data / COUNT behavior |
| --- | --- |
| Concurrent (default) | Submit both; potentially use two connections to reduce latency |
| Sequential | Submit COUNT only after successful data completion; reduce simultaneous pool demand |

Sequential chains completions without waiting threads or synchronous pool acquisition on the
submitter. One worker/one connection is supported. Data failure/cancellation skips COUNT. Both
statements retain the topology and share operation budgets/native-only restrictions. Unresolved
concurrent siblings cause conservative failure-mode reporting. Without totals only one SQL runs.
Sync Client/Session pages already run sequentially. Client sequential pages need not reuse the
same physical connection; neither policy provides an atomic data/COUNT snapshot. Use a Session
transaction for that requirement.

## Reproduce live/resource validation

See [local validation results](read_validation_1.3.md) for the recorded environment and measurements.

`scripts/read-validation.Dockerfile` provides compatible MySQL/PostgreSQL/ODBC SDKs. Mount
the repository read-only at `/source`, attach the test database network and provide existing
`SQLCONDUIT_TEST_MYSQL_*`, `SQLCONDUIT_TEST_PG_*`, `SQLCONDUIT_TEST_ODBC_*` integration
variables. The entrypoint builds, runs all tests and then probes all three databases.
[Oracle validation](oracle_validation.md) describes the OCI runner, which also runs this probe.
Test accounts need create/drop table permissions. Do not target production data.

```sh
python3 scripts/read_probe_config.py /tmp/probe.json postgres
build/benchmarks/sqlconduit_read_resources /tmp/probe.json batches 10000
build/benchmarks/sqlconduit_read_resources /tmp/probe.json keyset 10000
build/benchmarks/sqlconduit_read_resources /tmp/probe.json keyset_batches 10000
build/benchmarks/sqlconduit_read_resources /tmp/probe.json pages 10000 32 4 sequential
```

Build with SQLCONDUIT_BUILD_BENCHMARKS and the relevant driver enabled. The UNIX-only probe
creates an isolated table with 1 KiB payloads, checks results and drops the table on success/failure.
Generated config uses four connections and two workers. Compare rows/batches/keyset in separate
processes and both page policies at 32 requests × 4 rounds. JSON reports read elapsed time,
process peak RSS (including setup), observed p95/p99 completion latency (1 ms polling), sampled
async waiters and native/fallback counts. Sampling can miss short peaks. Local measurements are
observations, not CI thresholds or portable performance claims.
