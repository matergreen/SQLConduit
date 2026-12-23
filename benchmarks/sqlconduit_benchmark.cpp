#include "sqlconduit/common/observer.h"
#include "sqlconduit/core/connection_pool.h"
#include "sqlconduit/core/query_cache.h"
#include "sqlconduit/driver/idriver.h"
#include "sqlconduit/mapping.h"
#include "observer_workload.h"
#include "cache_workload.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
    using namespace sqlconduit;

    volatile std::uint64_t benchmarkSink = 0;

    struct BenchEntity {
        std::int64_t id = 0;
        std::string name;
        double score = 0;
        bool active = false;
    };

    class BenchConnection final : public core::IDatabaseConnection {
    public:
        common::Status connect(const config::DataSourceConfig &) override {
            open_ = true;
            return common::Status::OK();
        }

        common::Status ping() override { return common::Status::OK(); }

        common::Status query(const std::string &, common::ResultSet &out) override {
            out.clear();
            return common::Status::OK();
        }

        common::Status execute(const std::string &sql, std::int64_t &affected) override {
            affected = 1;
            benchmarkSink += sql.size();
            return common::Status::OK();
        }

        common::Status begin() override {
            inTransaction_ = true;
            return common::Status::OK();
        }

        common::Status commit() override {
            inTransaction_ = false;
            return common::Status::OK();
        }

        common::Status rollback() override {
            inTransaction_ = false;
            return common::Status::OK();
        }

        void close() override { open_ = false; }

        [[nodiscard]] bool isOpen() const override { return open_; }

        [[nodiscard]] bool inTransaction() const override { return inTransaction_; }

        [[nodiscard]] bool allowsLiteralInterpolation() const override { return true; }

    private:
        bool open_ = false;
        bool inTransaction_ = false;
    };

    class BenchDriver final : public driver::IDriver {
    public:
        [[nodiscard]] const char *name() const override { return "benchmark"; }

        std::unique_ptr<core::IDatabaseConnection> createConnection() override {
            return std::make_unique<BenchConnection>();
        }
    };

    class BenchCursor final : public core::ICursor {
    public:
        explicit BenchCursor(common::Row row) : row_(std::move(row)) {}

        common::Status fetch(const std::size_t n, common::ResultSet &out) override {
            out.clear();
            for (std::size_t i = 0; i < n; ++i) out.addRow(row_);
            fetched_ += n;
            return common::Status::OK();
        }

        common::Status fetchRow(common::Row &out, bool &ok) override {
            out = row_;
            ok = true;
            ++fetched_;
            return common::Status::OK();
        }

        common::Status close() override {
            open_ = false;
            return common::Status::OK();
        }

        [[nodiscard]] bool isOpen() const override { return open_; }
        [[nodiscard]] bool hasNext() const override { return open_; }
        [[nodiscard]] std::uint64_t rowsFetched() const override { return fetched_; }

    private:
        common::Row row_;
        std::uint64_t fetched_ = 0;
        bool open_ = true;
    };

    struct Result {
        std::string name;
        std::uint64_t iterations = 0;
        std::uint64_t repetitions = 0;
        double nanosecondsPerOperation = 0;
        double operationsPerSecond = 0;
        double operationP95Ns = 0;
        double operationP99Ns = 0;
    };

    template<class Fn>
    Result measure(std::string name, const std::uint64_t iterations, Fn &&fn) {
        const std::uint64_t warmup = (std::max<std::uint64_t>)(100, iterations / 20);
        for (std::uint64_t i = 0; i < warmup; ++i) fn();

        constexpr std::uint64_t repetitions = 5;
        std::vector<double> samples;
        samples.reserve(repetitions);
        for (std::uint64_t repetition = 0; repetition < repetitions; ++repetition) {
            const auto start = std::chrono::steady_clock::now();
            for (std::uint64_t i = 0; i < iterations; ++i) fn();
            const auto elapsed = std::chrono::duration<double, std::nano>(
                std::chrono::steady_clock::now() - start).count();
            samples.push_back(elapsed / static_cast<double>(iterations));
        }
        std::sort(samples.begin(), samples.end());
        const double medianNs = samples[samples.size() / 2];
        return {std::move(name), iterations, repetitions, medianNs, 1e9 / medianNs};
    }

    template<class Fn>
    Result measureParallel(std::string name, const std::uint64_t totalIterations,
                           const std::size_t threadCount, Fn &&fn) {
        constexpr std::uint64_t repetitions = 5;
        std::vector<double> samples;
        samples.reserve(repetitions);
        const auto perThread = (std::max<std::uint64_t>)(1, totalIterations / threadCount);
        const auto measuredOperations = perThread * threadCount;
        for (std::uint64_t repetition = 0; repetition < repetitions; ++repetition) {
            std::atomic<bool> start{false};
            std::atomic<std::size_t> ready{0};
            std::vector<std::thread> workers;
            workers.reserve(threadCount);
            for (std::size_t thread = 0; thread < threadCount; ++thread) {
                workers.emplace_back([&] {
                    ready.fetch_add(1, std::memory_order_release);
                    while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
                    for (std::uint64_t i = 0; i < perThread; ++i) fn();
                });
            }
            while (ready.load(std::memory_order_acquire) != threadCount) std::this_thread::yield();
            const auto begin = std::chrono::steady_clock::now();
            start.store(true, std::memory_order_release);
            for (auto &worker: workers) worker.join();
            const auto elapsed = std::chrono::duration<double, std::nano>(
                std::chrono::steady_clock::now() - begin).count();
            samples.push_back(elapsed / static_cast<double>(measuredOperations));
        }
        std::sort(samples.begin(), samples.end());
        const double medianNs = samples[samples.size() / 2];
        return {std::move(name), measuredOperations, repetitions, medianNs, 1e9 / medianNs};
    }

    template<class Fn>
    Result measureLatency(std::string name, const std::uint64_t samplesPerThread,
                          const std::size_t threads, Fn &&fn) {
        std::vector<std::vector<double>> samples(threads);
        std::vector<std::thread> workers;
        std::atomic<bool> start{false};
        std::atomic<std::size_t> ready{0};
        // Short, staggered runs mostly measure thread startup and changing
        // contention. Warm each worker and release them together instead.
        for (std::size_t t = 0; t < threads; ++t) {
            samples[t].reserve(samplesPerThread);
            workers.emplace_back([&, t] {
                for (std::uint64_t i = 0; i < 1000; ++i) fn();
                ready.fetch_add(1, std::memory_order_release);
                while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
                for (std::uint64_t i = 0; i < samplesPerThread; ++i) {
                    const auto begin = std::chrono::steady_clock::now();
                    fn();
                    samples[t].push_back(std::chrono::duration<double, std::nano>(
                        std::chrono::steady_clock::now() - begin).count());
                }
            });
        }
        while (ready.load(std::memory_order_acquire) != threads) std::this_thread::yield();
        start.store(true, std::memory_order_release);
        for (auto &worker : workers) worker.join();
        std::vector<double> sorted;
        for (const auto &thread : samples) sorted.insert(sorted.end(), thread.begin(), thread.end());
        std::sort(sorted.begin(), sorted.end());
        const auto p50 = sorted[sorted.size() / 2];
        return {std::move(name), samplesPerThread * threads, 1, p50, 1e9 / p50,
                sorted[(sorted.size() * 95 - 1) / 100], sorted[(sorted.size() * 99 - 1) / 100]};
    }

    void requireOk(const common::Status &status, const char *operation) {
        if (!status.ok()) throw std::runtime_error(std::string(operation) + ": " + status.message);
    }

    std::uint64_t parseIterations(const char *text) {
        const std::string value(text ? text : "");
        std::size_t used = 0;
        const auto parsed = std::stoull(value, &used);
        if (used != value.size() || parsed < 100) throw std::invalid_argument("iterations must be >= 100");
        return parsed;
    }
}

namespace sqlconduit::mapping {
    template<>
    struct RowMapper<::BenchEntity> {
        static Mapping<::BenchEntity> describe() {
            return Mapping<::BenchEntity>()
                .field(&::BenchEntity::id, "id")
                .field(&::BenchEntity::name, "name")
                .field(&::BenchEntity::score, "score")
                .field(&::BenchEntity::active, "active");
        }
    };
}

int main(int argc, char **argv) {
    std::uint64_t iterations = 100000;
    std::string jsonPath;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--iterations" && i + 1 < argc) iterations = parseIterations(argv[++i]);
        else if (arg == "--json" && i + 1 < argc) jsonPath = argv[++i];
        else {
            std::cerr << "usage: sqlconduit_benchmark [--iterations N] [--json FILE]\n";
            return 2;
        }
    }

    using namespace sqlconduit;
    std::vector<Result> results;

    config::DataSourceConfig poolConfig;
    poolConfig.name = "benchmark";
    poolConfig.type = "benchmark";
    auto pool = std::make_shared<core::ConnectionPool>(
        std::make_unique<BenchDriver>(), poolConfig, 1, 1,
        std::chrono::milliseconds(1000), std::chrono::milliseconds(0),
        std::chrono::milliseconds(0), std::chrono::milliseconds(0),
        std::chrono::hours(1), false, true);
    results.push_back(measure("connection_borrow_return", iterations, [&] {
        common::ErrorCode code = common::ErrorCode::Unknown;
        std::string error;
        auto handle = pool->borrow(code, error);
        if (!handle) throw std::runtime_error("borrow: " + error);
        benchmarkSink += (*handle)->isOpen() ? 1 : 0;
    }));
    std::atomic<std::uint64_t> parallelSink{0};
    results.push_back(measureParallel("connection_borrow_return_contended_8t",
                                      iterations, 8, [&] {
        common::ErrorCode code = common::ErrorCode::Unknown;
        std::string error;
        auto handle = pool->borrow(code, error);
        if (!handle) throw std::runtime_error("contended borrow: " + error);
        parallelSink.fetch_add((*handle)->isOpen() ? 1 : 0, std::memory_order_relaxed);
    }));

    BenchConnection connection;
    requireOk(connection.connect(poolConfig), "connect");
    core::IDatabaseConnection &database = connection;
    const common::Params params{
        std::int64_t{42}, std::string("benchmark-user"), 98.5, true, nullptr,
    };
    const std::string statement =
        "UPDATE bench SET name=?, score=?, active=?, note=? WHERE id=?";
    results.push_back(measure("parameter_binding", iterations, [&] {
        std::int64_t affected = 0;
        requireOk(database.execute(statement, params, affected), "parameter binding");
        benchmarkSink += static_cast<std::uint64_t>(affected);
    }));

    results.push_back(measure("sql_builder_build", iterations, [&] {
        const auto built = sql::Builder::select("benchmark_rows")
            .columns({"id", "name", "score"})
            .where(sql::eq("active", true))
            .where(sql::ge("score", 50.0))
            .orderBy("id")
            .build();
        requireOk(built.status, "SQL builder");
        benchmarkSink += built.statement.sql.size() + built.statement.params.size();
    }));

    common::Row row;
    row.set("id", std::int64_t{42});
    row.set("name", std::string("benchmark-user"));
    row.set("score", 98.5);
    row.set("active", true);
    results.push_back(measure("row_mapping", iterations, [&] {
        BenchEntity entity;
        requireOk(mapping::fromRow(row, entity), "row mapping");
        benchmarkSink += static_cast<std::uint64_t>(entity.id + entity.name.size());
    }));

    common::ParamBatch batch(32, params);
    const std::uint64_t batchIterations = (std::max<std::uint64_t>)(100, iterations / 10);
    results.push_back(measure("batch_execute_32_rows", batchIterations, [&] {
        common::BatchResult output;
        requireOk(database.executeBatch(statement, batch, output), "batch execute");
        benchmarkSink += static_cast<std::uint64_t>(output.totalAffected());
    }));

    BenchCursor cursor(row);
    const std::uint64_t cursorIterations = (std::max<std::uint64_t>)(100, iterations / 10);
    results.push_back(measure("cursor_fetch_64_rows", cursorIterations, [&] {
        common::ResultSet output;
        requireOk(cursor.fetch(64, output), "cursor fetch");
        benchmarkSink += output.rowCount();
    }));

    config::ObservabilityConfig observability;
    observability.sql_log.enabled = false;
    observability.slow_sql.enabled = false;
    observability.pool_metrics.enabled = false;
    observability.stats_report.enabled = false;
    common::Observability::configure(observability);
    common::Observability::setObserver({});
    std::uint64_t rendererCalls = 0;
    const common::SqlRenderer renderer = [&](const common::SqlRenderOptions &, std::string &out) {
        ++rendererCalls;
        out = statement;
        return common::Status::OK();
    };
    results.push_back(measure("logging_disabled_emit", iterations, [&] {
        sqlconduit::benchmarks::emitDisabledLogEvent(statement, renderer);
    }));
    if (rendererCalls != 0) throw std::runtime_error("disabled logging invoked SQL renderer");

    core::detail::QueryCacheState disabledCache;
    disabledCache.configure({});
    common::ResultSet cacheOutput;
    results.push_back(measure("query_cache_disabled_get", iterations, [&] {
        if (sqlconduit::benchmarks::getCacheEntry(disabledCache, "missing", cacheOutput))
            throw std::runtime_error("disabled cache returned an entry");
    }));

    config::QueryCacheConfig cacheConfig;
    cacheConfig.enabled = true;
    cacheConfig.ttl_ms = 60000;
    cacheConfig.max_entries = 128;
    core::detail::QueryCacheState queryCache;
    queryCache.configure(cacheConfig);
    common::ResultSet cachedRows;
    cachedRows.setFields({"id", "name"});
    common::Row cachedRow;
    cachedRow.set("id", std::int64_t{42});
    cachedRow.set("name", std::string("benchmark-user"));
    cachedRows.addRow(std::move(cachedRow));
    queryCache.put("benchmark", "hit", cachedRows);
    results.push_back(measure("query_cache_hit", iterations, [&] {
        if (!sqlconduit::benchmarks::getCacheEntry(queryCache, "hit", cacheOutput))
            throw std::runtime_error("cache hit benchmark missed");
        benchmarkSink += cacheOutput.rowCount();
    }));
    results.push_back(measure("query_cache_miss", iterations, [&] {
        if (sqlconduit::benchmarks::getCacheEntry(queryCache, "missing", cacheOutput))
            throw std::runtime_error("cache miss benchmark hit");
    }));
    results.push_back(measure("query_cache_replace", iterations, [&] {
        sqlconduit::benchmarks::putCacheEntry(queryCache, "replace", cachedRows);
    }));

    results.push_back(measureLatency("pool_borrow_latency_contended_8t",
                                     (std::max<std::uint64_t>)(2000, iterations / 8), 8, [&] {
        common::ErrorCode code = common::ErrorCode::Unknown;
        std::string error;
        auto handle = pool->borrow(code, error);
        if (!handle) throw std::runtime_error("latency borrow: " + error);
    }));
    results.push_back(measureParallel("query_cache_hit_contended_8t", iterations, 8, [&] {
        common::ResultSet local;
        if (!sqlconduit::benchmarks::getCacheEntry(queryCache, "hit", local))
            throw std::runtime_error("contended cache hit missed");
        parallelSink.fetch_add(local.rowCount(), std::memory_order_relaxed);
    }));
    common::ResultSet largeResult;
    largeResult.setFields({"id", "payload"});
    for (std::int64_t id = 0; id < 1024; ++id) {
        common::Row row;
        row.set("id", id);
        row.set("payload", std::string(1024, 'x'));
        largeResult.addRow(std::move(row));
    }
    results.push_back(measure("result_copy_1024_rows_1k", (std::max<std::uint64_t>)(100, iterations / 1000), [&] {
        const auto copy = largeResult;
        benchmarkSink += copy.rowCount();
    }));

    pool->shutdown();
    benchmarkSink += parallelSink.load(std::memory_order_relaxed);

    std::cout << std::left << std::setw(30) << "benchmark"
              << std::right << std::setw(14) << "iterations"
              << std::setw(18) << "ns/op"
              << std::setw(18) << "ops/s" << '\n';
    for (const auto &result: results) {
        std::cout << std::left << std::setw(30) << result.name
                  << std::right << std::setw(14) << result.iterations
                  << std::setw(18) << std::fixed << std::setprecision(2)
                  << result.nanosecondsPerOperation
                  << std::setw(18) << std::fixed << std::setprecision(0)
                  << result.operationsPerSecond << '\n';
    }

    if (!jsonPath.empty()) {
        std::ofstream json(jsonPath);
        if (!json) throw std::runtime_error("cannot open benchmark JSON output: " + jsonPath);
        json << "{\n  \"schema_version\": 1,\n  \"results\": [\n";
        for (std::size_t i = 0; i < results.size(); ++i) {
            const auto &result = results[i];
            json << "    {\"name\": \"" << result.name << "\", \"iterations\": "
                 << result.iterations << ", \"repetitions\": " << result.repetitions
                 << ", \"nanoseconds_per_operation_median\": "
                 << std::fixed << std::setprecision(3) << result.nanosecondsPerOperation
                 << ", \"operations_per_second\": " << std::setprecision(3)
                 << result.operationsPerSecond;
            if (result.operationP95Ns > 0)
                json << ", \"operation_p95_ns\": " << result.operationP95Ns
                     << ", \"operation_p99_ns\": " << result.operationP99Ns;
            json << "}";
            if (i + 1 != results.size()) json << ',';
            json << '\n';
        }
        json << "  ],\n  \"sink\": " << benchmarkSink << "\n}\n";
    }

    return 0;
}
