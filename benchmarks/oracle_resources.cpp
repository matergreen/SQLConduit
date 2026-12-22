#include "sqlconduit/sqlconduit.h"
#include "sqlconduit/drivers/oracle.h"
#include <sys/resource.h>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

struct ResourceRow { std::int64_t id = 0; std::string payload; };
SQLCONDUIT_ENTITY(ResourceRow, "unused", id, payload)

int main(int argc, char **argv) {
    try {
        const std::string mode = argc > 1 ? argv[1] : "rows";
        const int count = argc > 2 ? std::stoi(argv[2]) : 10000;
        const int concurrency = argc > 3 ? std::stoi(argv[3]) : 8;
        if (count < 1 || concurrency < 1 || concurrency > 64)
            throw std::runtime_error("positive row count and concurrency in 1..64 required");
        sqlconduit::config::GlobalConfig config;
        config.default_datasource = "oracle";
        config.heartbeat_interval_ms = 0;
        config.pool.min = 0;
        config.pool.max = 4;
        config.pool.borrow_timeout_ms = 30000;
        config.async.threads = 2;
        sqlconduit::config::DataSourceConfig source;
        source.name = "oracle"; source.type = "oracle";
        source.host = "127.0.0.1"; source.port = 1521; source.user = "system";
        const char *password = std::getenv("SQLCONDUIT_TEST_ORACLE_PASSWORD");
        if (!password || !*password) throw std::runtime_error("SQLCONDUIT_TEST_ORACLE_PASSWORD is required");
        source.password = password;
        source.oracle.service_name = "FREEPDB1";
        config.datasources.push_back(source);
        sqlconduit::Client client;
        sqlconduit::common::throwIfError(client.addDriver(sqlconduit::drivers::oracle()));
        sqlconduit::common::throwIfError(client.init(config));
        const std::string sql = "SELECT LEVEL AS \"id\", RPAD('x',1024,'x') AS \"payload\" "
                                "FROM DUAL CONNECT BY LEVEL<=? ORDER BY \"id\"";
        const auto start = std::chrono::steady_clock::now();
        std::uint64_t rows = 0;
        int peakWaiting = 0;
        if (mode == "rows") {
            auto result = client.query(sql, {count});
            sqlconduit::common::throwIfError(result.status);
            rows = result.rows.rowCount();
        } else if (mode == "cursor") {
            std::unique_ptr<sqlconduit::core::Cursor> cursor;
            sqlconduit::common::throwIfError(client.openCursor(sql, {count}, {}, cursor));
            while (cursor->hasNext()) {
                sqlconduit::common::ResultSet batch;
                sqlconduit::common::throwIfError(cursor->fetch(256, batch));
                rows += batch.rowCount();
            }
            sqlconduit::common::throwIfError(cursor->close());
        } else if (mode == "pages") {
            for (int batch = 0; batch < 4; ++batch) {
                std::vector<std::future<sqlconduit::PageResult<ResourceRow>>> pending;
                for (int i = 0; i < concurrency; ++i) {
                    sqlconduit::PageOptions options;
                    options.pageSize = 100;
                    options.includeTotal = true;
                    options.countQuery = sqlconduit::sql::Statement{
                        "SELECT COUNT(*) FROM DUAL CONNECT BY LEVEL<=?", {count}};
                    pending.push_back(client.queryPageAsync<ResourceRow>(sql, {count}, options));
                }
                for (auto &future : pending) {
                    sqlconduit::core::ConnectionPool::Stats stats;
                    if (client.poolStats(stats)) peakWaiting = std::max(peakWaiting, static_cast<int>(stats.asyncWaiting));
                    auto result = future.get();
                    sqlconduit::common::throwIfError(result.status);
                    if (result.total != count || result.items.size() != static_cast<std::size_t>(std::min(count,100)))
                        throw std::runtime_error("page/count mismatch under load");
                    rows += result.items.size();
                }
            }
        } else throw std::runtime_error("mode must be rows, cursor or pages");
        if (mode != "pages" && rows != static_cast<std::uint64_t>(count))
            throw std::runtime_error("result row count mismatch");
        client.shutdown();
        struct rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        long peakRssKiB = usage.ru_maxrss;
#ifdef __APPLE__
        peakRssKiB /= 1024;
#endif
        const auto cpuMilliseconds = usage.ru_utime.tv_sec * 1000 + usage.ru_utime.tv_usec / 1000
            + usage.ru_stime.tv_sec * 1000 + usage.ru_stime.tv_usec / 1000;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        std::cout << "{\"mode\":\"" << mode << "\",\"input_rows\":" << count
                  << ",\"concurrency\":" << concurrency << ",\"returned_rows\":" << rows
                  << ",\"elapsed_ms\":" << elapsed << ",\"peak_rss_kib\":" << peakRssKiB
                  << ",\"cpu_ms\":" << cpuMilliseconds
                  << ",\"sampled_peak_async_waiters\":" << peakWaiting << "}\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
