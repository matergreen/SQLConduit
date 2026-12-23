#include "sqlconduit/query_page.h"
#include "sqlconduit/driver/idriver.h"
#include <atomic>
#include <iostream>
#include <limits>
#include <mutex>
#include <thread>

using namespace sqlconduit;
using namespace std::chrono_literals;
struct PageUser { std::int64_t id = 0; std::string name; };
SQLCONDUIT_ENTITY(PageUser, "users", id, name)

namespace {
    std::atomic<int> dataCalls{0}, countCalls{0};
    std::atomic<bool> hold{false};
    std::atomic<bool> declineCount{false};
    std::mutex tasksMutex;
    std::vector<std::function<void()>> tasks;
    void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
    template<class Predicate> void waitFor(Predicate test, const char *message) {
        const auto end = std::chrono::steady_clock::now() + 3s;
        do {
            if (test()) return;
            std::this_thread::sleep_for(1ms);
        } while (std::chrono::steady_clock::now() < end);
        require(false, message);
    }
    template<class T> T await(std::future<T> future) {
        require(future.wait_for(3s) == std::future_status::ready, "page future resolves without waiting threads or pool deadlock");
        return future.get();
    }
    void flush() {
        hold = false;
        std::vector<std::function<void()>> ready;
        { std::lock_guard<std::mutex> lock(tasksMutex); ready.swap(tasks); }
        for (auto &task : ready) task();
    }
    class Connection final : public core::IDatabaseConnection {
        bool open = false, native = true;
    public:
        common::Status connect(const config::DataSourceConfig &cfg) override { open = true; native = cfg.database != "fallback"; return {}; }
        common::Status ping() override { return {}; }
        bool supportsParams() const override { return true; }
        common::Status query(const std::string &sql, common::ResultSet &rows) override { return query(sql, {}, rows); }
        common::Status query(const std::string &sql, const common::Params &params, common::ResultSet &rows) override {
            rows.clear();
            if (sql.find("COUNT") != std::string::npos) {
                ++countCalls;
                if (sql.find("fail_count") != std::string::npos)
                    return common::Status::databaseError(common::ErrorCode::QueryError, "count failed", "42000", 7);
                rows.setFields({"total"}); common::Row row;
                row.set("total", sql.find("bad_count") != std::string::npos ? common::Value{nullptr} : common::Value{std::int64_t{5}});
                rows.addRow(std::move(row)); return {};
            }
            ++dataCalls;
            if (sql.find("fail_data") != std::string::npos) return common::Status::error(common::ErrorCode::QueryError, "data failed");
            require(params.size() >= 2, "pagination binds limit and offset");
            const bool limitFirst = sql.find("LIMIT") != std::string::npos;
            const auto limit = std::get<std::int64_t>(params[params.size() - (limitFirst ? 2 : 1)]);
            const auto offset = std::get<std::int64_t>(params[params.size() - (limitFirst ? 1 : 2)]);
            const auto seekOffset = sql.find("\"id\" > ?") != std::string::npos
                ? std::get<std::int64_t>(params.front()) : offset;
            if (sql.find("fail_later") != std::string::npos && seekOffset >= 2)
                return common::Status::error(common::ErrorCode::QueryError, "later page failed");
            rows.setFields({"id", "name"});
            if (sql.find("empty_keyset") != std::string::npos) return {};
            const auto start = sql.find("stalled_keyset") != std::string::npos ? 0 : seekOffset;
            for (auto id = start + 1; id <= 5 && id <= start + limit; ++id) {
                common::Row row; row.set("id", id);
                row.set("name", sql.find("bad_mapping") == std::string::npos ? common::Value{std::string("Ada")} : common::Value{nullptr});
                rows.addRow(std::move(row));
            }
            return {};
        }
        core::AsyncCapability asyncCapability() const override { return native ? core::AsyncCapability::Native : core::AsyncCapability::ThreadPoolFallback; }
        bool queryAsync(const std::string &sql, const common::Params &params, AsyncQueryCompletion complete) override {
            if (!native || (declineCount && sql.find("COUNT") != std::string::npos)) return false;
            auto task = [this, sql, params, complete = std::move(complete)]() mutable {
                common::ResultSet rows; auto status = query(sql, params, rows); complete(std::move(status), std::move(rows));
            };
            if (hold) { std::lock_guard<std::mutex> lock(tasksMutex); tasks.push_back(std::move(task)); }
            else task();
            return true;
        }
        common::Status execute(const std::string &, std::int64_t &) override { return {}; }
        common::Status begin() override { return {}; }
        common::Status commit() override { return {}; }
        common::Status rollback() override { return {}; }
        void close() override { open = false; }
        bool isOpen() const override { return open; }
    };
    class Driver final : public driver::IDriver {
    public:
        const char *name() const override { return "page-test"; }
        std::unique_ptr<core::IDatabaseConnection> createConnection() override { return std::make_unique<Connection>(); }
    };
    void init(Client &client, bool native = true) {
        require(client.addDriver({"page-test", [] { return std::make_unique<Driver>(); }}).ok(), "driver registration");
        config::GlobalConfig cfg; cfg.default_datasource = "db"; cfg.pool.min = 0; cfg.pool.max = 1;
        cfg.heartbeat_interval_ms = 0; cfg.async.threads = 1; cfg.retry.max_attempts = 1;
        config::DataSourceConfig ds; ds.name = "db"; ds.type = "page-test"; ds.database = native ? "native" : "fallback";
        cfg.datasources.push_back(ds); require(client.init(cfg).ok(), "client init");
    }
}

int main() {
    try {
        PageOptions options; options.page = 2; options.pageSize = 2;
        auto builder = sql::select<PageUser>(common::util::Dialect::Postgres).ge(&PageUser::id, 1).orderByAsc(&PageUser::id);
        const auto plan = builder.buildPage();
        const auto serverPlan = sql::Builder::select("users", common::util::Dialect::SqlServer).orderBy("id").buildPage();
        require(serverPlan.ok() && serverPlan.countQuery && serverPlan.countQuery->sql.find("COUNT_BIG(*)") != std::string::npos,
                "SQL Server generated totals use bigint COUNT_BIG");
        require(plan.ok() && plan.countQuery && plan.countQuery->sql == "SELECT COUNT(*) FROM \"users\" WHERE \"id\" >= ?" &&
                plan.countQuery->params == common::Params{std::int64_t{1}}, "Builder COUNT is structural and independently bound");
        for (auto dialect : {common::util::Dialect::MySQL, common::util::Dialect::Postgres,
                             common::util::Dialect::SqlServer, common::util::Dialect::Oracle}) {
            options.dialect = dialect;
            auto prepared = detail::preparePage(plan, options, common::util::Dialect::Auto);
            require(prepared.status.ok() && prepared.data.params.front() == common::Value{std::int64_t{1}}, "preserve original parameters");
            const bool limit = dialect == common::util::Dialect::MySQL || dialect == common::util::Dialect::Postgres;
            require(prepared.data.sql.find(limit ? "\nLIMIT ? OFFSET ?" : "\nOFFSET ? ROWS FETCH NEXT ? ROWS ONLY") != std::string::npos,
                    "dialect pagination syntax");
            require(prepared.data.params[1] == common::Value{std::int64_t{limit ? 3 : 2}} &&
                    prepared.data.params[2] == common::Value{std::int64_t{limit ? 2 : 3}}, "dialect parameter order");
        }
        options.dialect = common::util::Dialect::Postgres;
        Client client; init(client);
        {
            auto seek = sql::select<PageUser>(common::util::Dialect::Postgres).orderByAsc(&PageUser::id);
            KeysetBatchOptions scan; scan.page.pageSize = 2; scan.page.dialect = common::util::Dialect::Postgres;
            std::vector<std::int64_t> ids;
            auto consume = [&](const std::vector<PageUser> &items) {
                for (const auto &item : items) ids.push_back(item.id);
                return true;
            };
            auto all = client.queryKeysetBatches<PageUser>(seek, consume, scan);
            require(all.ok() && all.rows == 5 && all.batches == 3 && !all.hasNext &&
                ids == std::vector<std::int64_t>{1,2,3,4,5}, "automatic keyset traversal");
            auto mutableSeek = seek;
            all = client.queryKeysetBatches<PageUser>(mutableSeek, [&](const auto &) {
                mutableSeek.orderByDesc(&PageUser::id); return true;
            }, scan);
            require(all.ok() && all.rows == 5, "traversal freezes its Builder against callback mutations");
            ids.clear();
            all = await(client.withOptions({}).queryKeysetBatchesAsync<PageUser>(seek, consume, scan));
            require(all.ok() && all.rows == 5 && ids.size() == 5 && all.mode == async::ExecutionMode::Native,
                "async keyset traversal on one connection and worker");
            auto stopped = client.queryKeysetBatches<PageUser>(seek, [](const auto &) { return false; }, scan);
            require(stopped.ok() && stopped.stoppedEarly && stopped.rows == 2 && stopped.hasNext,
                "automatic traversal stops after a delivered page");
            scan.after = stopped.nextKey;
            auto resumed = client.queryKeysetBatches<PageUser>(seek, [](const auto &) { return true; }, scan);
            require(resumed.ok() && resumed.rows == 3 && !resumed.hasNext, "automatic keyset resumes from last delivered key");
            scan.after.clear();
            auto failed = await(client.queryKeysetBatchesAsync<PageUser>(
                sql::Builder::select("fail_later").orderBy("id"), consume, scan));
            require(!failed.ok() && failed.rows == 2 && failed.batches == 1 && failed.nextKey == common::Params{std::int64_t{2}},
                "later page failure retains prior delivery checkpoint");
            require(!client.queryKeysetBatches<PageUser>(sql::Builder::select("stalled_keyset").orderBy("id"),
                consume, scan).ok(), "nonadvancing keyset cannot loop forever");
            auto empty = client.queryKeysetBatches<PageUser>(sql::Builder::select("empty_keyset").orderBy("id"),
                [](const auto &) { throw std::runtime_error("empty callback"); return true; }, scan);
            require(empty.ok() && empty.rows == 0 && empty.batches == 0, "empty traversal does not invoke consumer");
            require(!client.queryKeysetBatches<PageUser>(seek, {}, scan).ok(), "empty keyset consumer rejected");
            bool threw = false;
            try { (void)await(client.queryKeysetBatchesAsync<PageUser>(seek,
                [](const auto &) -> bool { throw std::runtime_error("scan consumer"); }, scan)); }
            catch (const std::runtime_error &) { threw = true; }
            require(threw, "async traversal propagates consumer exception through future");
            common::CancellationSource cancelScan;
            scan.operation.cancellation = cancelScan.token();
            all = await(client.queryKeysetBatchesAsync<PageUser>(seek, [&](const auto &) {
                cancelScan.requestCancellation(); return true;
            }, scan));
            require(all.status.code == common::ErrorCode::Cancelled && all.rows == 2 && all.batches == 1,
                "cancellation after delivery skips the next page");
            scan.operation = {};
            common::OperationOptions expired; expired.deadline = std::chrono::steady_clock::now() - 1ms;
            const int before = dataCalls;
            all = client.withOptions(expired).queryKeysetBatches<PageUser>(seek, consume, scan);
            require(all.status.code == common::ErrorCode::QueryTimeout && dataCalls == before,
                "operation view budget covers the complete traversal");
            require(client.withSession([&](core::Session &session) {
                return session.queryKeysetBatches<PageUser>(seek, [](const auto &) { return true; }, scan).status;
            }).ok(), "Session automatic traversal reuses its pinned connection");
            Client movedFrom; init(movedFrom);
            hold = true;
            auto pending = movedFrom.queryKeysetBatchesAsync<PageUser>(seek, [](const auto &) { return true; }, scan);
            waitFor([] { std::lock_guard<std::mutex> lock(tasksMutex); return !tasks.empty(); }, "traversal first page held");
            Client moved(std::move(movedFrom));
            flush();
            require(await(std::move(pending)).rows == 5, "async traversal survives Client move");
            Client fallbackScan; init(fallbackScan, false);
            all = await(fallbackScan.queryKeysetBatchesAsync<PageUser>(seek, [](const auto &) { return true; }, scan));
            require(all.ok() && all.rows == 5 && all.mode == async::ExecutionMode::CompatibilityFallback,
                "automatic traversal reports fallback accurately");
            common::OperationOptions nativeOnly; nativeOnly.allowCompatibilityFallback = false;
            all = await(fallbackScan.withOptions(nativeOnly).queryKeysetBatchesAsync<PageUser>(seek,
                [](const auto &) { return true; }, scan));
            require(all.status.code == common::ErrorCode::NotSupported && all.rows == 0,
                "automatic traversal preserves native-only restrictions");
        }
        {
            auto seek = sql::select<PageUser>(common::util::Dialect::Postgres).orderByAsc(&PageUser::id);
            KeysetOptions keyset;
            keyset.pageSize = 2;
            auto first = client.queryKeyset<PageUser>(seek, {}, keyset);
            require(await(client.withOptions({}).queryKeysetAsync<PageUser>(seek, {}, keyset)).ok(),
                    "operation view accepts braced keyset values");
            require(first.ok() && first.items.size() == 2 && first.hasNext && first.nextKey == common::Params{std::int64_t{2}},
                    "first keyset page returns retained last key");
            auto second = await(client.queryKeysetAsync<PageUser>(seek, first.nextKey, keyset));
            require(second.ok() && second.items.front().id == 3 && second.nextKey == common::Params{std::int64_t{4}},
                    "async continuation uses key instead of offset");
            auto last = client.queryKeyset<PageUser>(seek, second.nextKey, keyset);
            require(last.ok() && last.items.size() == 1 && !last.hasNext, "keyset final page");
            require(!seek.buildKeyset({nullptr}).ok() && !seek.buildKeyset({1,2}).ok(), "invalid key values rejected");
            auto mixed = sql::Builder::select("users").orderBy("name").orderBy("id", sql::SortDirection::Descending)
                .buildKeyset({std::string("Ada"), std::int64_t{7}});
            require(mixed.ok() && mixed.statement.params == common::Params{std::string("Ada"),std::string("Ada"),std::int64_t{7}} &&
                    mixed.statement.sql.find("\"id\" < ?") != std::string::npos, "mixed direction lexicographic predicate");
            auto duplicate = sql::Builder::select("users").orderBy("id").orderBy("id").buildKeyset();
            require(!duplicate.ok(), "duplicate key columns rejected");
            require(!sql::Builder::select("users").columns({"name"}).orderBy("id").buildKeyset().ok(), "key absent from projection rejected");
        }
        auto page = client.queryPage<PageUser>(builder, options);
        require(page.ok() && page.items.size() == 2 && page.items[0].id == 3 && page.hasNext && !page.total && countCalls == 0,
                "probe one extra row, no default COUNT");
        options.includeTotal = true;
        page = client.queryPage<PageUser>(plan, options);
        require(page.ok() && page.total == 5 && page.hasNext && page.items.size() == 2, "optional total");
        {
            Client sequential; init(sequential);
            auto sequentialOptions = options;
            sequentialOptions.execution = PageExecution::Sequential;
            const int beforeCount = countCalls;
            hold = true;
            auto pending = sequential.queryPageAsync<PageUser>(plan, sequentialOptions);
            waitFor([] { std::lock_guard<std::mutex> lock(tasksMutex); return !tasks.empty(); }, "sequential data started");
            require(countCalls == beforeCount, "COUNT not submitted before data completes");
            Client moved(std::move(sequential));
            flush();
            auto result = await(std::move(pending));
            require(result.ok() && result.total == 5 && result.mode == async::ExecutionMode::Native, "sequential completion survives Client move");
            const int failedBefore = countCalls;
            auto failed = await(moved.queryPageAsync<PageUser>("SELECT id FROM fail_data ORDER BY id", {}, sequentialOptions));
            require(!failed.ok() && countCalls == failedBefore, "failed data skips sequential COUNT");
            Client fallbackSequential; init(fallbackSequential, false);
            require(await(fallbackSequential.queryPageAsync<PageUser>(plan, sequentialOptions)).ok(), "sequential fallback on one worker");
            common::OperationOptions nativeOnly;
            nativeOnly.allowCompatibilityFallback = false;
            require(await(fallbackSequential.withOptions(nativeOnly).queryPageAsync<PageUser>(plan, sequentialOptions)).status.code ==
                common::ErrorCode::NotSupported, "sequential policy preserves native-only restriction");
            Client cancelSequential; init(cancelSequential);
            hold = true;
            common::CancellationSource stop;
            common::OperationOptions budget; budget.cancellation = stop.token();
            const auto beforeCancelCount = countCalls.load();
            auto cancelledPage = cancelSequential.withOptions(budget).queryPageAsync<PageUser>(plan, sequentialOptions);
            waitFor([] { std::lock_guard<std::mutex> lock(tasksMutex); return !tasks.empty(); }, "sequential data held before cancellation");
            stop.requestCancellation();
            const auto stopped = await(std::move(cancelledPage));
            flush();
            require(stopped.status.code == common::ErrorCode::Cancelled && countCalls == beforeCancelCount,
                "cancelled sequential data skips COUNT and releases callback state");
        }
        options.page = 3; page = client.queryPage<PageUser>(plan, options);
        require(page.ok() && page.items.size() == 1 && page.items[0].id == 5 && !page.hasNext, "last page");
        options.page = 4; page = client.queryPage<PageUser>(plan, options);
        require(page.ok() && page.items.empty() && page.total == 5 && !page.hasNext, "beyond last page retains total");
        options.page = 1;
        auto native = await(client.queryPageAsync<PageUser>(plan, options));
        require(native.ok() && native.mode == async::ExecutionMode::Native && native.total == 5 && native.hasNext,
                "native async page and COUNT work with one connection and one executor worker");
        declineCount = true;
        const auto mixedMode = await(client.queryPageAsync<PageUser>(plan, options));
        declineCount = false;
        require(mixedMode.ok() && mixedMode.mode == async::ExecutionMode::CompatibilityFallback,
                "combined page never claims native when COUNT fell back");
        require(client.withSession([&](core::Session &session) {
            auto sessionPage = session.queryPage<PageUser>(builder, options);
            require(sessionPage.ok() && sessionPage.total == 5, "Session reuses transaction connection for both statements");
            return common::Status{};
        }).ok(), "session page");
        options.includeTotal = false;
        options.pageSize = 5;
        require(!client.queryPage<PageUser>(plan, options).hasNext, "exactly full final page has no next page");
        options.pageSize = 2;
        require(client.queryPage<PageUser>("SELECT id, name, 'FOR UPDATE; LIMIT ?' AS note FROM users ORDER BY id -- tail ?", {}, options).ok(),
                "quoted clauses stay opaque and trailing comment cannot swallow pagination");
        require(client.queryPageNamed<PageUser>("SELECT id, name FROM users WHERE id>=:id ORDER BY id", {{"id", 1}}, options).ok(),
                "named page query");
        require(await(client.withOptions({}).queryPageNamedAsync<PageUser>("SELECT id, name FROM users WHERE id>=:id ORDER BY id", {{"id", 1}}, options)).ok(),
                "options view accepts named page braced parameters");
        const int before = dataCalls + countCalls;
        for (const auto &sql : {"SELECT id FROM users", "DELETE FROM users ORDER BY id", "SELECT id FROM users ORDER BY id LIMIT 1",
             "SELECT id FROM users ORDER BY id;", "SELECT id FROM users ORDER BY id FOR UPDATE", "SELECT TOP 1 id FROM users ORDER BY id",
             "SELECT id FROM users ORDER BY id OFFSET 1 ROWS", "SELECT id INTO t FROM users ORDER BY id", "SELECT 'bad ORDER BY id"})
            require(!client.queryPage<PageUser>(sql, {}, options).ok(), "unsafe or already paginated SQL rejected before execution");
        require(!client.queryPageNamed<PageUser>("SELECT id, name FROM users WHERE id=:id ORDER BY id", {}, options).ok(),
                "missing named parameter rejected before SQL");
        const std::string nulSql = "SELECT id, name, 'a" + std::string(1, '\0') + "b' FROM users ORDER BY id";
        require(!client.queryPage<PageUser>(nulSql, {}, options).ok(), "NUL inside a literal cannot bypass validation");
        require(!client.queryPage<PageUser>("SELECT * FROM (SELECT id FROM users ORDER BY id) nested", {}, options).ok(),
                "inner ORDER BY does not count as page ordering");
        options.page = 0; require(!client.queryPage<PageUser>(plan, options).ok(), "zero page rejected");
        options.page = (std::numeric_limits<std::int64_t>::max)(); require(!client.queryPage<PageUser>(plan, options).ok(), "offset overflow rejected");
        options.page = 1; options.pageSize = 0; require(!client.queryPage<PageUser>(plan, options).ok(), "zero page size rejected");
        options.pageSize = 2; options.includeTotal = true;
        require(!client.queryPage<PageUser>(builder.build(), options).ok(), "raw built SQL requires explicit COUNT when requested");
        require(dataCalls + countCalls == before, "invalid pagination performs no SQL");
        options.countQuery = sql::Statement{"SELECT COUNT(*) FROM users /* fail_count */", {}};
        auto failed = await(client.queryPageAsync<PageUser>(plan, options));
        require(!failed.ok() && failed.status.sqlState == "42000" && failed.items.empty() && !failed.total && !failed.hasNext,
                "COUNT failure is atomic and retains driver error");
        options.countQuery = sql::Statement{"SELECT COUNT(*) FROM users /* bad_count */", {}};
        require(!client.queryPage<PageUser>(plan, options).ok(), "invalid COUNT value rejected");
        options.countQuery = sql::Statement{"SELECT COUNT(*) FROM users", {}};
        require(client.queryPage<PageUser>(builder.build(), options).ok(), "explicit COUNT supports raw SQL");
        require(!client.queryPage<PageUser>("SELECT id, name FROM bad_mapping ORDER BY id", {}, options).ok(), "mapping errors propagate");
        common::ResultSet decimalCount; decimalCount.setFields({"n"}); common::Row row; row.set("n", common::Decimal{"5.00"});
        decimalCount.addRow(std::move(row)); std::int64_t total = 0;
        require(detail::readPageTotal(decimalCount, total).ok() && total == 5, "Oracle exact aggregate NUMBER supported");
        for (auto value : {common::Value{common::Decimal{"5.10"}}, common::Value{std::string("5")},
                           common::Value{std::int64_t{-1}}, common::Value{nullptr},
                           common::Value{(std::numeric_limits<std::uint64_t>::max)()}}) {
            common::ResultSet bad; common::Row badRow; badRow.set("n", std::move(value)); bad.addRow(std::move(badRow));
            require(!detail::readPageTotal(bad, total).ok(), "COUNT is exact, nonnegative and nonnullable");
        }
        auto failedData = await(client.queryPageAsync<PageUser>("SELECT id, name FROM fail_data ORDER BY id", {}, options));
        require(!failedData.ok() && failedData.items.empty() && !failedData.total, "data failure is atomic");

        // Cancellation resolves the combined result while a driver callback is still held.
        // A failed earlier page can still have a submitted sibling cleaning up. Use
        // an independent pool rather than treating its ready future as pool idleness.
        Client cancelClient; init(cancelClient);
        hold = true; common::CancellationSource cancel;
        common::OperationOptions operation; operation.cancellation = cancel.token();
        auto pending = cancelClient.withOptions(operation).queryPageAsync<PageUser>(plan, options);
        waitFor([] { std::lock_guard<std::mutex> lock(tasksMutex); return !tasks.empty(); }, "native driver callback held");
        waitFor([&] { core::ConnectionPool::Stats stats; return cancelClient.poolStats(stats) && stats.asyncWaiting == 1; },
                "second page statement queues nonblockingly on the single-connection pool");
        cancel.requestCancellation();
        const auto cancelled = await(std::move(pending)); flush();
        require(cancelled.status.code == common::ErrorCode::Cancelled && cancelled.items.empty(), "page cancellation is atomic");
        Client fallback; init(fallback, false);
        const auto compatible = await(fallback.queryPageAsync<PageUser>(plan, options));
        require(compatible.ok() && compatible.total == 5 && compatible.mode == async::ExecutionMode::CompatibilityFallback,
                "fallback mode preserved for both statements");
        std::cout << "Pagination dialects, boundaries, totals, mapping, async, Session and cancellation passed\n";
        return 0;
    } catch (const std::exception &error) { flush(); std::cerr << error.what() << '\n'; return 1; }
}
