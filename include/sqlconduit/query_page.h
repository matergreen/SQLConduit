#ifndef SQLCONDUIT_QUERY_PAGE_H
#define SQLCONDUIT_QUERY_PAGE_H

#include "sqlconduit/pagination.h"
#include "sqlconduit/mapping.h"
#include "sqlconduit/typed_sql_builder.h"

namespace sqlconduit::detail {
    inline sql::PageQuery pageQuery(const sql::BuildResult &built) {
        sql::PageQuery query; query.status = built.status; query.statement = built.statement;
        return query;
    }
    inline sql::PageQuery namedPageQuery(const std::string &sql, const common::NamedParams &params) {
        auto bound = common::bindNamed(sql, params);
        sql::PageQuery query; query.status = std::move(bound.status);
        query.statement = {std::move(bound.sql), std::move(bound.params)};
        return query;
    }
    template<class T> PageResult<T> mapPage(PageRows raw) {
        PageResult<T> result;
        result.status = std::move(raw.status); result.page = raw.page; result.pageSize = raw.pageSize;
        result.mode = raw.mode; result.hasNext = raw.hasNext; result.total = raw.total;
        result.nextKey = std::move(raw.nextKey);
        if (result.ok()) result.status = mapping::fromRows<T>(raw.rows, result.items);
        if (!result.ok()) { result.items.clear(); result.hasNext = false; result.total.reset(); result.nextKey.clear(); }
        return result;
    }

    template<class T> KeysetResult<T> mapKeyset(PageRows raw) {
        auto page = mapPage<T>(std::move(raw));
        return {std::move(page.status), std::move(page.items), page.hasNext, std::move(page.nextKey), page.mode};
    }
    inline PageOptions keysetPageOptions(const KeysetOptions &options) {
        PageOptions page;
        page.pageSize = options.pageSize;
        page.dialect = options.dialect;
        return page;
    }
}

namespace sqlconduit {
#define SQLCONDUIT_KEYSET_BATCH_SYNC(Owner, BuilderType) \
    template<class T> KeysetBatchResult Owner::queryKeysetBatches(const BuilderType &query, \
        const std::function<bool(const std::vector<T> &)> &consumer, const KeysetBatchOptions &options) const { \
        if (!consumer) { KeysetBatchResult result; result.status = common::Status::error(common::ErrorCode::ConfigError, "keyset consumer is empty"); return result; } \
        return queryKeysetBatchesRaw([query](const common::Params &key) { return query.buildKeyset(key); }, options, \
            [&consumer](const common::ResultSet &rows, bool &more) { \
                std::vector<T> items; auto status = mapping::fromRows<T>(rows, items); \
                if (status.ok()) { more = consumer(items); } return status; \
            }); \
    }
    SQLCONDUIT_KEYSET_BATCH_SYNC(Client, sql::Builder)
    SQLCONDUIT_KEYSET_BATCH_SYNC(Client, sql::TypedBuilder<T>)
    SQLCONDUIT_KEYSET_BATCH_SYNC(core::Session, sql::Builder)
    SQLCONDUIT_KEYSET_BATCH_SYNC(core::Session, sql::TypedBuilder<T>)
#undef SQLCONDUIT_KEYSET_BATCH_SYNC
#define SQLCONDUIT_KEYSET_BATCH_ASYNC(BuilderType) \
    template<class T> std::future<KeysetBatchResult> Client::queryKeysetBatchesAsync(const BuilderType &query, \
        const std::function<bool(const std::vector<T> &)> &consumer, const KeysetBatchOptions &options) const { \
        if (!consumer) { std::promise<KeysetBatchResult> promise; auto future = promise.get_future(); \
            KeysetBatchResult result; result.status = common::Status::error(common::ErrorCode::ConfigError, "keyset consumer is empty"); \
            promise.set_value(std::move(result)); return future; } \
        return queryKeysetBatchesRawAsync([query](const common::Params &key) { return query.buildKeyset(key); }, options, \
            [consumer](const common::ResultSet &rows, bool &more) { \
                std::vector<T> items; auto status = mapping::fromRows<T>(rows, items); \
                if (status.ok()) { more = consumer(items); } return status; \
            }); \
    }
    SQLCONDUIT_KEYSET_BATCH_ASYNC(sql::Builder)
    SQLCONDUIT_KEYSET_BATCH_ASYNC(sql::TypedBuilder<T>)
#undef SQLCONDUIT_KEYSET_BATCH_ASYNC
#define SQLCONDUIT_KEYSET_SYNC(Owner, BuilderType) \
    template<class T> KeysetResult<T> Owner::queryKeyset(const BuilderType &query, const common::Params &after, const KeysetOptions &options) const { \
        auto page = queryPage<T>(query.buildKeyset(after), sqlconduit::detail::keysetPageOptions(options)); \
        return {std::move(page.status), std::move(page.items), page.hasNext, std::move(page.nextKey), page.mode}; \
    }
    SQLCONDUIT_KEYSET_SYNC(Client, sql::Builder)
    SQLCONDUIT_KEYSET_SYNC(Client, sql::TypedBuilder<T>)
    SQLCONDUIT_KEYSET_SYNC(core::Session, sql::Builder)
    SQLCONDUIT_KEYSET_SYNC(core::Session, sql::TypedBuilder<T>)
#undef SQLCONDUIT_KEYSET_SYNC
#define SQLCONDUIT_KEYSET_ASYNC(BuilderType) \
    template<class T> std::future<KeysetResult<T>> Client::queryKeysetAsync(const BuilderType &query, const common::Params &after, const KeysetOptions &options) const { \
        auto promise = std::make_shared<std::promise<KeysetResult<T>>>(); \
        auto future = promise->get_future(); \
        queryPageRawAsync({}, query.buildKeyset(after), detail::keysetPageOptions(options), [promise](detail::PageRows raw) { \
            try { promise->set_value(detail::mapKeyset<T>(std::move(raw))); } \
            catch (...) { promise->set_exception(std::current_exception()); } \
        }); \
        return future; \
    }
    SQLCONDUIT_KEYSET_ASYNC(sql::Builder)
    SQLCONDUIT_KEYSET_ASYNC(sql::TypedBuilder<T>)
#undef SQLCONDUIT_KEYSET_ASYNC
    template<class T> PageResult<T> Client::queryPage(const sql::PageQuery &query, const PageOptions &options) const {
        return sqlconduit::detail::mapPage<T>(queryPageRaw(std::string{}, query, options));
    }
    template<class T> PageResult<T> Client::queryPage(const sql::BuildResult &query, const PageOptions &options) const {
        return queryPage<T>(sqlconduit::detail::pageQuery(query), options);
    }
    template<class T> PageResult<T> Client::queryPage(const sql::Builder &query, const PageOptions &options) const {
        return queryPage<T>(query.buildPage(), options);
    }
    template<class T> PageResult<T> Client::queryPage(const sql::TypedBuilder<T> &query, const PageOptions &options) const {
        return queryPage<T>(query.buildPage(), options);
    }
    template<class T> PageResult<T> Client::queryPage(const std::string &sql, const common::Params &params, const PageOptions &options) const {
        sql::PageQuery query; query.statement = {sql, params};
        return queryPage<T>(query, options);
    }
    template<class T> PageResult<T> Client::queryPageNamed(const std::string &sql, const common::NamedParams &params, const PageOptions &options) const {
        return queryPage<T>(sqlconduit::detail::namedPageQuery(sql, params), options);
    }
    template<class T> PageResult<T> core::Session::queryPage(const sql::PageQuery &query, const PageOptions &options) const {
        return sqlconduit::detail::mapPage<T>(queryPageRaw(query, options));
    }
    template<class T> PageResult<T> core::Session::queryPage(const sql::BuildResult &query, const PageOptions &options) const {
        return queryPage<T>(sqlconduit::detail::pageQuery(query), options);
    }
    template<class T> PageResult<T> core::Session::queryPage(const sql::Builder &query, const PageOptions &options) const {
        return queryPage<T>(query.buildPage(), options);
    }
    template<class T> PageResult<T> core::Session::queryPage(const sql::TypedBuilder<T> &query, const PageOptions &options) const {
        return queryPage<T>(query.buildPage(), options);
    }
    template<class T> PageResult<T> core::Session::queryPage(const std::string &sql, const common::Params &params, const PageOptions &options) const {
        sql::PageQuery query; query.statement = {sql, params};
        return queryPage<T>(query, options);
    }
    template<class T> PageResult<T> core::Session::queryPageNamed(const std::string &sql, const common::NamedParams &params, const PageOptions &options) const {
        return queryPage<T>(sqlconduit::detail::namedPageQuery(sql, params), options);
    }
    template<class T> std::future<PageResult<T>> Client::queryPageAsync(const sql::PageQuery &query, const PageOptions &options) const {
        auto promise = std::make_shared<std::promise<PageResult<T>>>();
        auto future = promise->get_future();
        queryPageRawAsync(std::string{}, query, options, [promise](detail::PageRows raw) {
            try { promise->set_value(detail::mapPage<T>(std::move(raw))); }
            catch (...) { promise->set_exception(std::current_exception()); }
        });
        return future;
    }
    template<class T> std::future<PageResult<T>> Client::queryPageAsync(const sql::BuildResult &query, const PageOptions &options) const {
        return queryPageAsync<T>(detail::pageQuery(query), options);
    }
    template<class T> std::future<PageResult<T>> Client::queryPageAsync(const sql::Builder &query, const PageOptions &options) const {
        return queryPageAsync<T>(query.buildPage(), options);
    }
    template<class T> std::future<PageResult<T>> Client::queryPageAsync(const sql::TypedBuilder<T> &query, const PageOptions &options) const {
        return queryPageAsync<T>(query.buildPage(), options);
    }
    template<class T> std::future<PageResult<T>> Client::queryPageAsync(const std::string &sql, const common::Params &params, const PageOptions &options) const {
        sql::PageQuery query; query.statement = {sql, params};
        return queryPageAsync<T>(query, options);
    }
    template<class T> std::future<PageResult<T>> Client::queryPageNamedAsync(const std::string &sql, const common::NamedParams &params, const PageOptions &options) const {
        return queryPageAsync<T>(detail::namedPageQuery(sql, params), options);
    }
}
#endif
