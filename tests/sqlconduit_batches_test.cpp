#include "sqlconduit/query_batches.h"
#include "sqlconduit/driver/idriver.h"
#include <iostream>
#include <stdexcept>

using namespace sqlconduit;
struct BatchItem { std::int64_t id = 0; };
SQLCONDUIT_ENTITY(BatchItem, "items", id)

namespace {
    int activeCursors = 0;
    int fetches = 0;
    bool closeFails = false;
    bool mappingFails = false;
    bool stalls = false;
    void require(bool value, const char *message) {
        if (!value) throw std::runtime_error(message);
    }
    class Cursor final : public core::ICursor {
        std::int64_t position = 0;
        bool open = true;
    public:
        Cursor() { ++activeCursors; }
        ~Cursor() override { if (open) --activeCursors; }
        common::Status fetch(std::size_t size, common::ResultSet &rows) override {
            ++fetches;
            rows.clear(); rows.setFields({"id"});
            if (stalls) return {};
            for (std::size_t i = 0; i < size && position < 5; ++i) {
                common::Row row;
                row.set("id", mappingFails ? common::Value{nullptr} : common::Value{++position});
                rows.addRow(std::move(row));
            }
            return {};
        }
        common::Status fetchRow(common::Row &, bool &) override { return {}; }
        common::Status close() override {
            if (open) --activeCursors;
            open = false;
            return closeFails ? common::Status::error(common::ErrorCode::QueryError, "close failed") : common::Status{};
        }
        bool isOpen() const override { return open; }
        bool hasNext() const override { return open && position < 5; }
        std::uint64_t rowsFetched() const override { return static_cast<std::uint64_t>(position); }
    };
    class Connection final : public core::IDatabaseConnection {
        bool open = false;
    public:
        common::Status connect(const config::DataSourceConfig &) override { open = true; return {}; }
        common::Status ping() override { return {}; }
        common::Status query(const std::string &, common::ResultSet &) override { return {}; }
        common::Status execute(const std::string &, std::int64_t &) override { return {}; }
        common::Status begin() override { return {}; }
        common::Status commit() override { return {}; }
        common::Status rollback() override { return {}; }
        common::Status openCursor(const std::string &, const common::Params &, const core::CursorOptions &,
                                   std::unique_ptr<core::ICursor> &out) override {
            out = std::make_unique<Cursor>(); return {};
        }
        void close() override { open = false; }
        bool isOpen() const override { return open; }
    };
    class Driver final : public driver::IDriver {
    public:
        const char *name() const override { return "batch-test"; }
        std::unique_ptr<core::IDatabaseConnection> createConnection() override { return std::make_unique<Connection>(); }
    };
}

int main() {
    try {
        Client client;
        require(client.addDriver({"batch-test", [] { return std::make_unique<Driver>(); }}).ok(), "register driver");
        config::GlobalConfig config;
        config.default_datasource = "db"; config.heartbeat_interval_ms = 0; config.pool.min = 0; config.pool.max = 1;
        config::DataSourceConfig source; source.name = "db"; source.type = "batch-test";
        config.datasources.push_back(source);
        require(client.init(config).ok(), "init");
        BatchOptions options; options.batchSize = 2;
        std::vector<std::size_t> sizes;
        auto result = client.queryBatches<BatchItem>("SELECT id FROM items", {}, [&](const std::vector<BatchItem> &items) {
            sizes.push_back(items.size()); return true;
        }, options);
        require(result.ok() && result.rows == 5 && result.batches == 3 && !result.stoppedEarly &&
                sizes == std::vector<std::size_t>{2,2,1} && activeCursors == 0, "bounded batches and cleanup");
        result = client.queryBatches<BatchItem>("SELECT id FROM items", {}, [](const auto &) { return false; }, options);
        require(result.ok() && result.rows == 2 && result.batches == 1 && result.stoppedEarly && activeCursors == 0, "early stop closes cursor");
        mappingFails = true;
        result = client.queryBatches<BatchItem>("SELECT id FROM items", {}, [](const auto &) { throw std::runtime_error("must not deliver bad mapping"); return true; }, options);
        require(result.status.code == common::ErrorCode::MappingError && result.rows == 0 && activeCursors == 0, "mapping failure is atomic per batch");
        mappingFails = false;
        bool threw = false;
        try {
            (void)client.queryBatches<BatchItem>("SELECT id FROM items", {}, [](const auto &) -> bool { throw std::runtime_error("consumer"); }, options);
        } catch (const std::runtime_error &) { threw = true; }
        require(threw && activeCursors == 0, "consumer exception closes cursor");
        common::CancellationSource cancel;
        options.operation.cancellation = cancel.token();
        result = client.queryBatches<BatchItem>("SELECT id FROM items", {}, [&](const auto &) { cancel.requestCancellation(); return true; }, options);
        require(result.status.code == common::ErrorCode::Cancelled && result.rows == 2 && activeCursors == 0, "cancel between batches");
        const int before = fetches;
        result = client.queryBatches<BatchItem>("SELECT id FROM items", {}, [](const auto &) { return true; }, options);
        require(result.status.code == common::ErrorCode::Cancelled && fetches == before, "pre-cancel performs no fetch");
        options.operation = {};
        stalls = true;
        result = client.queryBatches<BatchItem>("SELECT id FROM items", {}, [](const auto &) { return true; }, options);
        require(!result.ok() && activeCursors == 0, "stalled cursor fails instead of spinning");
        stalls = false; closeFails = true;
        result = client.queryBatches<BatchItem>("SELECT id FROM items", {}, [](const auto &) { return true; }, options);
        require(!result.ok() && result.rows == 5 && activeCursors == 0, "close error retained after delivery");
        closeFails = false; options.batchSize = 0;
        result = client.queryBatches<BatchItem>("SELECT id FROM items", {}, [](const auto &) { return true; }, options);
        require(!result.ok(), "zero batch rejected");
        options.batchSize = 2;
        require(client.withSession([&](core::Session &session) {
            return session.withOptions({}).queryBatchesNamed<BatchItem>("SELECT id FROM items WHERE id>:start", {{"start",0}},
                [](const auto &) { return true; }, options).status;
        }).ok(), "named Session batches");
        core::ConnectionPool::Stats stats;
        require(client.poolStats(stats) && stats.borrowed == 0, "connection returned");
        std::cout << "Typed batch consumption passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
