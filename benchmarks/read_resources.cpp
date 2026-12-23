#include "sqlconduit/sqlconduit.h"
#include "sqlconduit/config/config_loader.h"
#ifdef SQLCONDUIT_PROBE_MYSQL
#include "sqlconduit/drivers/mysql.h"
#endif
#ifdef SQLCONDUIT_PROBE_POSTGRES
#include "sqlconduit/drivers/postgres.h"
#endif
#ifdef SQLCONDUIT_PROBE_ODBC
#include "sqlconduit/drivers/odbc.h"
#endif
#ifdef SQLCONDUIT_PROBE_ORACLE
#include "sqlconduit/drivers/oracle.h"
#endif
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <sys/resource.h>

struct ReadProbeRow { std::int64_t id = 0; std::int64_t bucket = 0; std::string payload; };
SQLCONDUIT_ENTITY(ReadProbeRow, "unused", id, bucket, payload)

namespace {
    void check(const sqlconduit::common::Status &status) { sqlconduit::common::throwIfError(status); }
    void require(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
}

int main(int argc, char **argv) {
    using namespace sqlconduit;
    Client client;
    std::string drop;
    try {
        require(argc >= 3, "usage: read_resources CONFIG MODE [rows=10000] [concurrency=8] [rounds=4] [concurrent|sequential]");
        const std::string mode = argv[2];
        const int rows = argc > 3 ? std::stoi(argv[3]) : 10000;
        const int concurrency = argc > 4 ? std::stoi(argv[4]) : 8;
        const int rounds = argc > 5 ? std::stoi(argv[5]) : 4;
        const std::string strategy = argc > 6 ? argv[6] : "concurrent";
        require(rows > 0 && rows <= 1000000 && concurrency > 0 && concurrency <= 64 && rounds > 0 && rounds <= 1000, "invalid workload bounds");
        require(mode == "rows" || mode == "batches" || mode == "pages" || mode == "keyset" || mode == "keyset_batches", "unknown mode");
        require(strategy == "concurrent" || strategy == "sequential", "unknown strategy");
#ifdef SQLCONDUIT_PROBE_MYSQL
        check(client.addDriver(drivers::mysql()));
#endif
#ifdef SQLCONDUIT_PROBE_POSTGRES
        check(client.addDriver(drivers::postgres()));
#endif
#ifdef SQLCONDUIT_PROBE_ODBC
        check(client.addDriver(drivers::odbc()));
#endif
#ifdef SQLCONDUIT_PROBE_ORACLE
        check(client.addDriver(drivers::oracle()));
#endif
        config::GlobalConfig config;
        std::string error;
        require(config::ConfigLoader::loadFromFile(argv[1], config, error), "cannot load probe configuration");
        require(config.datasources.size() == 1 && config.groups.empty(), "probe requires one leaf datasource");
        check(client.init(config));
        const auto dialect = common::util::dialectFromDriverType(config.datasources.front().type);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::string table = "sc_read_" + std::to_string(stamp);
        const auto quote = [&](const std::string &name) { return common::util::quoteIdent(name, dialect); };
        auto created = client.execute("CREATE TABLE " + quote(table) + " (" + quote("id") + " INTEGER PRIMARY KEY, " +
            quote("bucket") + " INTEGER NOT NULL, " + quote("payload") + " VARCHAR(1024) NOT NULL)", common::Params{});
        check(created.status);
        drop = "DROP TABLE " + quote(table);
        const auto insert = sql::Builder::insert(table, dialect).value("id",0).value("bucket",0).value("payload","").build();
        check(insert.status);
        for (int first = 1; first <= rows; first += 256) {
            common::ParamBatch batch;
            for (int id = first; id < first + 256 && id <= rows; ++id)
                batch.push_back({std::int64_t{id},std::int64_t{id / 3},std::string(1024,'x')});
            common::BatchResult inserted;
            check(client.executeBatch(insert.statement.sql, batch, inserted));
        }
        auto query = sql::Builder::select(table, dialect).columns({"id","bucket","payload"}).orderBy("id");
        const auto started = std::chrono::steady_clock::now();
        std::uint64_t delivered = 0;
        std::vector<double> latencies;
        std::size_t peakWaiting = 0;
        std::size_t native = 0, fallback = 0;
        if (mode == "rows") {
            auto result = client.query<ReadProbeRow>(query.build());
            check(result.status);
            require(result.items.size() == static_cast<std::size_t>(rows), "materialized count mismatch");
            delivered = result.items.size();
        } else if (mode == "batches") {
            BatchOptions options;
            options.batchSize = 256;
            auto result = client.queryBatches<ReadProbeRow>(query.build(), [&](const auto &items) {
                require(items.size() <= 256, "batch exceeded bound");
                for (const auto &item : items) require(item.id == static_cast<std::int64_t>(++delivered), "batch order mismatch");
                return true;
            }, options);
            check(result.status);
            require(delivered == static_cast<std::uint64_t>(rows), "batch count mismatch");
        } else if (mode == "keyset" || mode == "keyset_batches") {
            auto seek = sql::Builder::select(table, dialect).columns({"id","bucket","payload"})
                .orderBy("bucket").orderBy("id", sql::SortDirection::Descending);
            common::Params key;
            KeysetOptions options;
            options.pageSize = 127;
            std::vector<std::int64_t> seen;
            std::int64_t previousBucket = -1, previousId = -1;
            const auto consume = [&](const std::vector<ReadProbeRow> &items) {
                for (const auto &item : items) {
                    require(item.bucket > previousBucket || (item.bucket == previousBucket && item.id < previousId),
                            "keyset ordering mismatch");
                    previousBucket = item.bucket; previousId = item.id;
                    seen.push_back(item.id);
                }
                return true;
            };
            if (mode == "keyset_batches") {
                KeysetBatchOptions traversal;
                traversal.page = options;
                auto result = client.queryKeysetBatchesAsync<ReadProbeRow>(seek, consume, traversal).get();
                check(result.status);
                require(result.rows == static_cast<std::uint64_t>(rows) && !result.hasNext, "automatic keyset count mismatch");
            } else do {
                auto result = client.queryKeysetAsync<ReadProbeRow>(seek, key, options).get();
                check(result.status);
                consume(result.items);
                key = std::move(result.nextKey);
                if (!result.hasNext) break;
            } while (seen.size() <= static_cast<std::size_t>(rows));
            std::sort(seen.begin(),seen.end());
            require(seen.size() == static_cast<std::size_t>(rows), "keyset count mismatch");
            for (std::size_t i = 0; i < seen.size(); ++i) require(seen[i] == static_cast<std::int64_t>(i+1), "keyset duplicate or omission");
            delivered = seen.size();
        } else {
            PageOptions options;
            options.pageSize = 100;
            options.includeTotal = true;
            options.execution = strategy == "sequential" ? PageExecution::Sequential : PageExecution::Concurrent;
            for (int round = 0; round < rounds; ++round) {
                std::vector<std::future<PageResult<ReadProbeRow>>> pending;
                std::vector<std::chrono::steady_clock::time_point> submitted;
                for (int i = 0; i < concurrency; ++i) {
                    submitted.push_back(std::chrono::steady_clock::now());
                    pending.push_back(client.queryPageAsync<ReadProbeRow>(query, options));
                }
                std::size_t remaining = pending.size();
                while (remaining) {
                    core::ConnectionPool::Stats stats;
                    if (client.poolStats(stats)) peakWaiting = std::max(peakWaiting, static_cast<std::size_t>(stats.asyncWaiting));
                    for (std::size_t i = 0; i < pending.size(); ++i) {
                        if (!pending[i].valid() || pending[i].wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) continue;
                        latencies.push_back(std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-submitted[i]).count());
                        auto result = pending[i].get();
                        check(result.status);
                        require(result.total == rows && result.items.size() == static_cast<std::size_t>(std::min(rows,100)), "pressure result mismatch");
                        delivered += result.items.size();
                        if (result.mode == async::ExecutionMode::Native) ++native; else ++fallback;
                        --remaining;
                    }
                    if (remaining) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
        auto deleted = client.execute(drop, common::Params{});
        check(deleted.status);
        drop.clear();
        client.shutdown();
        struct rusage usage{};
        require(getrusage(RUSAGE_SELF,&usage) == 0, "cannot read process resources");
        long rss = usage.ru_maxrss;
#ifdef __APPLE__
        rss /= 1024;
#endif
        std::sort(latencies.begin(), latencies.end());
        const auto percentile = [&](std::size_t percentage) {
            return latencies.empty() ? 0.0 : latencies[(latencies.size()*percentage+99)/100-1];
        };
        std::cout << "{\"driver\":\"" << config.datasources.front().type << "\",\"mode\":\"" << mode
                  << "\",\"strategy\":\"" << strategy << "\",\"rows\":" << rows << ",\"concurrency\":" << concurrency
                  << ",\"rounds\":" << rounds << ",\"returned_rows\":" << delivered << ",\"elapsed_ms\":" << elapsed
                  << ",\"peak_rss_kib\":" << rss << ",\"observed_p95_ms\":" << percentile(95)
                  << ",\"observed_p99_ms\":" << percentile(99) << ",\"sampled_peak_waiters\":" << peakWaiting
                  << ",\"native\":" << native << ",\"fallback\":" << fallback << "}\n";
    } catch (const std::exception &error) {
        if (!drop.empty()) { try { (void)client.execute(drop, common::Params{}); } catch (...) {} }
        std::cerr << error.what() << '\n';
        return 1;
    }
}
