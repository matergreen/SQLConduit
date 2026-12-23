#include "sqlconduit/client.h"
#include "sqlconduit/util.h"
#include "common/operation_state.h"

namespace sqlconduit {
    namespace {
        using Consumer = std::function<common::Status(const common::ResultSet &, bool &)>;
        using Plan = std::function<sql::PageQuery(const common::Params &)>;
        using Dispatch = std::function<void(const sql::Statement &, std::function<void(async::QueryResult)>)>;

        PageOptions pageOptions(const KeysetBatchOptions &options) {
            PageOptions page;
            page.pageSize = options.page.pageSize;
            page.dialect = options.page.dialect;
            return page;
        }

        bool consumePage(detail::PageRows page, KeysetBatchResult &result, const Consumer &consumer) {
            if (!result.batches || page.mode == async::ExecutionMode::CompatibilityFallback) result.mode = page.mode;
            result.status = std::move(page.status);
            if (!result.ok()) return false;
            result.status = common::detail::operationStatus();
            if (!result.ok()) return false;
            if (!page.rows.rowCount()) { result.hasNext = false; return false; }
            if (page.nextKey.empty() || page.nextKey == result.nextKey) {
                result.status = common::Status::error(common::ErrorCode::QueryError, "keyset traversal made no progress");
                return false;
            }
            bool more = true;
            result.status = consumer(page.rows, more);
            if (!result.ok()) return false;
            result.rows += page.rows.rowCount();
            ++result.batches;
            result.nextKey = std::move(page.nextKey);
            result.hasNext = page.hasNext;
            result.status = common::detail::operationStatus();
            if (!result.ok()) return false;
            if (!more) { result.stoppedEarly = true; return false; }
            return result.hasNext;
        }

        template<class Query>
        KeysetBatchResult readKeyset(const Plan &plan, const KeysetBatchOptions &options,
                                     const Consumer &consumer, Query query) {
            KeysetBatchResult result;
            result.nextKey = options.after;
            for (;;) {
                result.status = common::detail::operationStatus();
                if (!result.ok()) return result;
                auto page = query(plan(result.nextKey), pageOptions(options));
                if (!consumePage(std::move(page), result, consumer)) return result;
            }
        }

        // Exactly one page is in flight. Each callback finishes all state changes
        // before dispatching its successor; neither Client nor a waiting thread is retained.
        struct PendingKeyset : std::enable_shared_from_this<PendingKeyset> {
            Plan plan;
            Consumer consumer;
            Dispatch dispatch;
            KeysetBatchOptions options;
            common::SqlContext context;
            common::util::Dialect dialect = common::util::Dialect::Auto;
            KeysetBatchResult result;
            std::promise<KeysetBatchResult> promise;

            void next() noexcept {
                const common::ContextScope scope(context);
                try {
                    result.status = common::detail::operationStatus();
                    if (!result.ok()) { promise.set_value(std::move(result)); return; }
                    const auto query = plan(result.nextKey);
                    const auto prepared = detail::preparePage(query, pageOptions(options), dialect);
                    result.status = prepared.status;
                    if (!result.ok()) { promise.set_value(std::move(result)); return; }
                    auto self = shared_from_this();
                    dispatch(prepared.data, [self, columns = query.keyColumns](async::QueryResult raw) {
                        const common::ContextScope callbackScope(self->context);
                        try {
                            detail::PageRows page;
                            page.pageSize = self->options.page.pageSize;
                            page.keyColumns = columns;
                            page.status = std::move(raw.status);
                            page.rows = std::move(raw.rows);
                            page.mode = raw.mode;
                            detail::finishPageRows(page);
                            if (consumePage(std::move(page), self->result, self->consumer)) self->next();
                            else self->promise.set_value(std::move(self->result));
                        } catch (...) { self->promise.set_exception(std::current_exception()); }
                    });
                } catch (...) { promise.set_exception(std::current_exception()); }
            }
        };
    }

    KeysetBatchResult Client::queryKeysetBatchesRaw(const KeysetPlan &plan, const KeysetBatchOptions &options,
                                                    const Consumer &consumer) const {
        common::OperationScope scope(options.operation);
        KeysetBatchResult initial;
        initial.nextKey = options.after;
        initial.status = common::detail::operationStatus();
        if (!initial.ok()) return initial;
        std::shared_ptr<core::DataSource> source;
        initial.status = resolvePageSource({}, source);
        if (!initial.ok()) return initial;
        return readKeyset(plan, options, consumer, [source](const sql::PageQuery &query, const PageOptions &options) {
            detail::PageRows page;
            page.pageSize = options.pageSize;
            page.keyColumns = query.keyColumns;
            const auto prepared = detail::preparePage(query, options, common::util::dialectFromDriverType(source->driverType()));
            page.status = prepared.status;
            if (page.status.ok()) {
                page.mode = async::ExecutionMode::Native;
                page.status = source->query(prepared.data.sql, prepared.data.params, page.rows);
            }
            detail::finishPageRows(page);
            return page;
        });
    }

    KeysetBatchResult core::Session::queryKeysetBatchesRaw(const Plan &plan, const KeysetBatchOptions &options,
                                                          const Consumer &consumer) const {
        common::OperationScope scope(options.operation);
        return readKeyset(plan, options, consumer, [this](const sql::PageQuery &query, const PageOptions &page) {
            return queryPageRaw(query, page);
        });
    }

    std::future<KeysetBatchResult> Client::queryKeysetBatchesRawAsync(KeysetPlan plan, KeysetBatchOptions options,
                                                                     Consumer consumer) const {
        common::OperationScope scope(options.operation);
        auto state = std::make_shared<PendingKeyset>();
        auto future = state->promise.get_future();
        state->options = std::move(options);
        state->plan = std::move(plan);
        state->consumer = std::move(consumer);
        state->context = common::ContextScope::current();
        state->result.nextKey = state->options.after;
        std::shared_ptr<core::DataSource> source;
        state->result.status = resolvePageSource({}, source);
        if (!state->result.ok()) { state->promise.set_value(std::move(state->result)); return future; }
        state->dialect = common::util::dialectFromDriverType(source->driverType());
        state->dispatch = pageDispatcher(source);
        state->next();
        return future;
    }
}
