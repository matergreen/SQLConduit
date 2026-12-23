#ifndef SQLCONDUIT_PAGINATION_H
#define SQLCONDUIT_PAGINATION_H

#include "sqlconduit/sql_builder.h"
#include "sqlconduit/async/async_types.h"
#include "sqlconduit/common/operation_options.h"
#include <optional>

namespace sqlconduit {
    enum class PageExecution { Concurrent = 0, Sequential = 1 };

    struct PageOptions {
        std::int64_t page = 1;
        std::int64_t pageSize = 20;
        bool includeTotal = false;
        common::util::Dialect dialect = common::util::Dialect::Auto;
        // Explicit COUNT for arbitrary SQL, or an override of Builder's generated COUNT.
        std::optional<sql::Statement> countQuery;
        PageExecution execution = PageExecution::Concurrent;
    };

    struct KeysetOptions {
        std::int64_t pageSize = 20;
        common::util::Dialect dialect = common::util::Dialect::Auto;
    };

    struct KeysetBatchOptions {
        KeysetOptions page;
        common::Params after;
        common::OperationOptions operation;
    };

    struct KeysetBatchResult {
        common::Status status;
        std::uint64_t rows = 0, batches = 0;
        bool stoppedEarly = false, hasNext = false;
        common::Params nextKey;
        async::ExecutionMode mode = async::ExecutionMode::CompatibilityFallback;
        [[nodiscard]] bool ok() const { return status.ok(); }
    };

    template<class T> struct KeysetResult {
        common::Status status;
        std::vector<T> items;
        bool hasNext = false;
        common::Params nextKey;
        async::ExecutionMode mode = async::ExecutionMode::CompatibilityFallback;
        [[nodiscard]] bool ok() const { return status.ok(); }
        std::vector<T> &itemsOrThrow() & { common::throwIfError(status); return items; }
        const std::vector<T> &itemsOrThrow() const & { common::throwIfError(status); return items; }
        std::vector<T> itemsOrThrow() && { common::throwIfError(status); return std::move(items); }
    };

    template<class T> struct PageResult {
        common::Status status;
        std::vector<T> items;
        std::int64_t page = 1;
        std::int64_t pageSize = 20;
        bool hasNext = false;
        std::optional<std::int64_t> total;
        async::ExecutionMode mode = async::ExecutionMode::CompatibilityFallback;
        common::Params nextKey;
        [[nodiscard]] bool ok() const { return status.ok(); }
        std::vector<T> &itemsOrThrow() & { common::throwIfError(status); return items; }
        const std::vector<T> &itemsOrThrow() const & { common::throwIfError(status); return items; }
        std::vector<T> itemsOrThrow() && { common::throwIfError(status); return std::move(items); }
    };
}

namespace sqlconduit::detail {
    struct PreparedPage {
        common::Status status;
        sql::Statement data;
        std::optional<sql::Statement> count;
    };
    struct PageRows {
        common::Status status;
        common::ResultSet rows;
        std::int64_t page = 1, pageSize = 20;
        bool hasNext = false;
        std::optional<std::int64_t> total;
        async::ExecutionMode mode = async::ExecutionMode::CompatibilityFallback;
        std::vector<std::string> keyColumns;
        common::Params nextKey;
    };
    PreparedPage preparePage(const sql::PageQuery &, const PageOptions &, common::util::Dialect);
    void finishPageRows(PageRows &);
    common::Status readPageTotal(const common::ResultSet &, std::int64_t &);
}
#endif
