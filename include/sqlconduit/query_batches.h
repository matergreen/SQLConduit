#ifndef SQLCONDUIT_QUERY_BATCHES_H
#define SQLCONDUIT_QUERY_BATCHES_H

#include "sqlconduit/mapping.h"

namespace sqlconduit {
#define SQLCONDUIT_BATCH_METHODS(Owner) \
    template<class T> BatchReadResult Owner::queryBatches(const sql::Statement &statement, \
        const std::function<bool(const std::vector<T> &)> &consumer, const BatchOptions &options) const { \
        if (!consumer) { BatchReadResult result; result.status = common::Status::error(common::ErrorCode::ConfigError, "batch consumer is empty"); return result; } \
        return queryBatchesRaw(statement, options, [&consumer](const common::ResultSet &rows, bool &more) { \
            std::vector<T> items; \
            auto status = mapping::fromRows<T>(rows, items); \
            if (status.ok()) more = consumer(items); \
            return status; \
        }); \
    } \
    template<class T> BatchReadResult Owner::queryBatches(const std::string &sql, const common::Params &params, \
        const std::function<bool(const std::vector<T> &)> &consumer, const BatchOptions &options) const { \
        return queryBatches<T>(sql::Statement{sql, params}, consumer, options); \
    } \
    template<class T> BatchReadResult Owner::queryBatches(const sql::BuildResult &query, \
        const std::function<bool(const std::vector<T> &)> &consumer, const BatchOptions &options) const { \
        if (!query.ok()) { BatchReadResult result; result.status = query.status; return result; } \
        return queryBatches<T>(query.statement, consumer, options); \
    } \
    template<class T> BatchReadResult Owner::queryBatchesNamed(const std::string &sql, const common::NamedParams &params, \
        const std::function<bool(const std::vector<T> &)> &consumer, const BatchOptions &options) const { \
        auto bound = common::bindNamed(sql, params); \
        if (!bound.ok()) { BatchReadResult result; result.status = std::move(bound.status); return result; } \
        return queryBatches<T>(sql::Statement{std::move(bound.sql), std::move(bound.params)}, consumer, options); \
    }
    SQLCONDUIT_BATCH_METHODS(Client)
    SQLCONDUIT_BATCH_METHODS(core::Session)
#undef SQLCONDUIT_BATCH_METHODS
}
#endif
