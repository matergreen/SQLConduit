#include "sqlconduit/client.h"
#include "common/operation_state.h"

namespace sqlconduit {
    namespace {
        template<class Open>
        BatchReadResult readBatches(const BatchOptions &options,
            const std::function<common::Status(const common::ResultSet &, bool &)> &consumer, Open open) {
            BatchReadResult result;
            if (options.batchSize == 0) {
                result.status = common::Status::error(common::ErrorCode::ConfigError, "batch size must be positive");
                return result;
            }
            const common::OperationScope scope(options.operation);
            result.status = common::detail::operationStatus();
            if (!result.ok()) return result;
            std::unique_ptr<core::Cursor> cursor;
            result.status = open(cursor);
            if (!result.ok()) return result;
            if (!cursor) {
                result.status = common::Status::error(common::ErrorCode::QueryError, "driver returned an empty cursor");
                return result;
            }
            try {
                while (cursor->hasNext()) {
                    result.status = common::detail::operationStatus();
                    if (!result.ok()) break;
                    common::ResultSet rows;
                    result.status = cursor->fetch(options.batchSize, rows);
                    if (!result.ok()) break;
                    result.status = common::detail::operationStatus();
                    if (!result.ok()) break;
                    if (rows.rowCount() == 0) {
                        if (cursor->hasNext()) result.status = common::Status::error(
                            common::ErrorCode::QueryError, "cursor made no progress");
                        break;
                    }
                    bool more = true;
                    result.status = consumer(rows, more);
                    if (!result.ok()) break;
                    result.rows += rows.rowCount();
                    ++result.batches;
                    result.status = common::detail::operationStatus();
                    if (!result.ok()) break;
                    if (!more) { result.stoppedEarly = true; break; }
                }
                auto closed = cursor->close();
                if (result.ok()) result.status = std::move(closed);
            } catch (...) {
                try { (void)cursor->close(); } catch (...) {}
                throw;
            }
            return result;
        }
    }

    BatchReadResult Client::queryBatchesRaw(const sql::Statement &statement, const BatchOptions &options,
                                           const BatchConsumer &consumer) const {
        return readBatches(options, consumer, [&](std::unique_ptr<core::Cursor> &cursor) {
            return openCursor(statement.sql, statement.params, options.cursor, cursor);
        });
    }

    BatchReadResult core::Session::queryBatchesRaw(const sql::Statement &statement, const BatchOptions &options,
        const std::function<common::Status(const common::ResultSet &, bool &)> &consumer) const {
        return readBatches(options, consumer, [&](std::unique_ptr<core::Cursor> &cursor) {
            return openCursor(statement.sql, statement.params, options.cursor, cursor);
        });
    }
}
