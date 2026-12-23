#ifndef SQLCONDUIT_TEST_SQL_BUILDER_INTEGRATION_H
#define SQLCONDUIT_TEST_SQL_BUILDER_INTEGRATION_H

#include "sqlconduit/client.h"
#include "sqlconduit/sql_builder.h"
#include "sqlconduit/query_page.h"
#include "sqlconduit/query_batches.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct SqlBuilderPageRow { std::string name; std::int64_t qty = 0; };
SQLCONDUIT_MAP(SqlBuilderPageRow, SQLCONDUIT_FIELD(name) SQLCONDUIT_FIELD(qty))

inline sqlconduit::common::Status runReadConveniences(
    sqlconduit::Client &client, const std::string &table, sqlconduit::common::util::Dialect dialect,
    const std::vector<sqlconduit::sql::FieldValue> &baseValues) {
    using namespace sqlconduit;
    const auto fail = [](const char *message) { return common::Status::error(common::ErrorCode::QueryError, message); };
    for (int i = 0; i < 3; ++i) {
        auto values = baseValues;
        for (auto &value : values) {
            if (value.field == "name") value.value = std::string("keyset-") + static_cast<char>('a' + i);
            if (value.field == "qty") value.value = std::int64_t{i / 2};
        }
        auto inserted = client.execute(sql::Builder::insert(table, dialect).values(std::move(values)).build());
        if (!inserted.ok()) return inserted.status;
    }
    auto query = sql::Builder::select(table, dialect).columns({"name", "qty"})
        .where(sql::in("name", {std::string("keyset-a"),std::string("keyset-b"),std::string("keyset-c")}))
        .orderBy("qty").orderBy("name", sql::SortDirection::Descending);
    KeysetOptions keys;
    keys.pageSize = 1;
    common::Params after;
    const std::vector<std::string> expected{"keyset-b","keyset-a","keyset-c"};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        auto result = client.queryKeyset<SqlBuilderPageRow>(query, after, keys);
        if (!result.ok()) return result.status;
        if (result.items.size() != 1 || result.items[0].name != expected[i] || result.hasNext != (i + 1 < expected.size()))
            return fail("mixed-direction keyset page mismatch");
        auto async = client.queryKeysetAsync<SqlBuilderPageRow>(query, after, keys).get();
        if (!async.ok()) return async.status;
        if (async.items.size() != 1 || async.items[0].name != expected[i]) return fail("async keyset mismatch");
        after = std::move(result.nextKey);
    }
    auto empty = client.queryKeyset<SqlBuilderPageRow>(query, after, keys);
    if (!empty.ok()) return empty.status;
    if (!empty.items.empty() || empty.hasNext || !empty.nextKey.empty()) return fail("keyset exhausted page mismatch");
    KeysetBatchOptions traversal;
    traversal.page = keys;
    for (bool asynchronous : {false, true}) {
        std::vector<std::string> names;
        const std::function<bool(const std::vector<SqlBuilderPageRow> &)> consume = [&](const auto &items) {
            for (const auto &item : items) names.push_back(item.name);
            return true;
        };
        auto result = asynchronous ? client.queryKeysetBatchesAsync<SqlBuilderPageRow>(query, consume, traversal).get()
                                   : client.queryKeysetBatches<SqlBuilderPageRow>(query, consume, traversal);
        if (!result.ok()) return result.status;
        if (result.rows != 3 || result.batches != 3 || result.hasNext || names != expected)
            return fail("automatic keyset traversal mismatch");
    }
    auto stopped = client.queryKeysetBatches<SqlBuilderPageRow>(query, [](const auto &) { return false; }, traversal);
    if (!stopped.ok()) return stopped.status;
    if (!stopped.stoppedEarly || stopped.rows != 1 || !stopped.hasNext) return fail("automatic keyset early stop mismatch");
    traversal.after = stopped.nextKey;
    auto resumed = client.queryKeysetBatches<SqlBuilderPageRow>(query, [](const auto &) { return true; }, traversal);
    if (!resumed.ok()) return resumed.status;
    if (resumed.rows != 2 || resumed.hasNext) return fail("automatic keyset resume mismatch");
    traversal.after.clear();
    BatchOptions batches;
    batches.batchSize = 2;
    std::vector<std::size_t> sizes;
    auto read = client.queryBatches<SqlBuilderPageRow>(query.build(), [&](const auto &items) {
        sizes.push_back(items.size()); return true;
    }, batches);
    if (!read.ok()) return read.status;
    if (read.rows != 3 || read.batches != 2 || sizes != std::vector<std::size_t>{2,1}) return fail("typed live batches mismatch");
    auto early = client.queryBatches<SqlBuilderPageRow>(query.build(), [](const auto &) { return false; }, batches);
    if (!early.ok()) return early.status;
    if (early.rows != 2 || !early.stoppedEarly) return fail("live batch early stop mismatch");
    auto sessionStatus = client.withSession([&](core::Session &session) {
        auto page = session.queryKeyset<SqlBuilderPageRow>(query, {}, keys);
        if (!page.ok()) return page.status;
        auto scanned = session.queryKeysetBatches<SqlBuilderPageRow>(query, [](const auto &) { return true; }, traversal);
        if (!scanned.ok()) return scanned.status;
        if (scanned.rows != 3) return fail("Session automatic keyset count mismatch");
        return session.queryBatches<SqlBuilderPageRow>(query.build(), [](const auto &) { return true; }, batches).status;
    });
    if (!sessionStatus.ok()) return sessionStatus;
    for (auto strategy : {PageExecution::Concurrent, PageExecution::Sequential}) {
        PageOptions options;
        options.pageSize = 2;
        options.includeTotal = true;
        options.execution = strategy;
        std::vector<std::future<PageResult<SqlBuilderPageRow>>> pending;
        for (int i = 0; i < 8; ++i) pending.push_back(client.queryPageAsync<SqlBuilderPageRow>(query, options));
        for (auto &future : pending) {
            auto result = future.get();
            if (!result.ok()) return result.status;
            if (result.total != 3 || result.items.size() != 2 || !result.hasNext) return fail("live concurrent page strategy mismatch");
        }
    }
    auto deleted = client.execute(sql::Builder::deleteFrom(table, dialect)
        .where(sql::in("name", {std::string("keyset-a"),std::string("keyset-b"),std::string("keyset-c")})).build());
    return deleted.status;
}

inline sqlconduit::common::Status runSqlBuilderCrud(
    sqlconduit::Client &client, const std::string &table,
    const sqlconduit::common::util::Dialect dialect,
    std::vector<sqlconduit::sql::FieldValue> insertValues) {
    using sqlconduit::common::ErrorCode;
    using sqlconduit::common::ResultSet;
    using sqlconduit::common::Status;

    const auto fail = [](std::string message) {
        return Status::error(ErrorCode::QueryError,
                             "SQL Builder integration: " + std::move(message));
    };

    const auto baseValues = insertValues;

    auto insert = sqlconduit::sql::Builder::insert(table, dialect)
        .values(std::move(insertValues))
        .build();
    if (!insert.ok()) return insert.status;
    std::int64_t affected = 0;
    if (auto status = client.execute(insert.statement.sql, insert.statement.params, affected);
        !status.ok())
        return status;
    if (affected != 1) return fail("INSERT affected row count is not one");

    const auto select = sqlconduit::sql::Builder::select(table, dialect)
        .columns({"name", "qty"})
        .where(sqlconduit::sql::eq("name", std::string("builder-row")))
        .build();
    if (!select.ok()) return select.status;
    ResultSet rows;
    if (auto status = client.query(select.statement.sql, select.statement.params, rows);
        !status.ok())
        return status;
    if (rows.rowCount() != 1 ||
        !std::holds_alternative<std::int64_t>(rows.rows()[0].at("qty")) ||
        std::get<std::int64_t>(rows.rows()[0].at("qty")) != 5)
        return fail("SELECT did not return the inserted row");

    const auto pageQuery = sqlconduit::sql::Builder::select(table, dialect)
        .columns({"name", "qty"})
        .where(sqlconduit::sql::eq("name", std::string("builder-row")))
        .orderBy("name").buildPage();
    sqlconduit::PageOptions pageOptions;
    pageOptions.pageSize = 1;
    pageOptions.includeTotal = true;
    auto page = client.queryPage<SqlBuilderPageRow>(pageQuery, pageOptions);
    if (!page.ok()) return page.status;
    if (page.items.size() != 1 || page.items[0].qty != 5 || page.total != 1 || page.hasNext)
        return fail("pagination result/count mismatch");
    auto asyncPage = client.queryPageAsync<SqlBuilderPageRow>(pageQuery, pageOptions).get();
    if (!asyncPage.ok()) return asyncPage.status;
    if (asyncPage.items.size() != 1 || asyncPage.total != 1 || asyncPage.hasNext)
        return fail("async pagination result/count mismatch: items=" + std::to_string(asyncPage.items.size())
                    + " total=" + (asyncPage.total ? std::to_string(*asyncPage.total) : "absent")
                    + " hasNext=" + std::to_string(asyncPage.hasNext));
    pageOptions.page = 2;
    if (auto status = client.withSession([&](sqlconduit::core::Session &session) {
        auto empty = session.queryPage<SqlBuilderPageRow>(pageQuery, pageOptions);
        if (!empty.ok()) return empty.status;
        return empty.items.empty() && empty.total == 1 && !empty.hasNext ? Status{} : fail("beyond-last-page mismatch");
    }); !status.ok()) return status;

    const auto update = sqlconduit::sql::Builder::update(table, dialect)
        .value("qty", std::int64_t{6})
        .where(sqlconduit::sql::eq("name", std::string("builder-row")))
        .build();
    if (!update.ok()) return update.status;
    if (auto status = client.execute(update.statement.sql, update.statement.params, affected);
        !status.ok())
        return status;
    if (affected != 1) return fail("UPDATE affected row count is not one");
    rows.clear();
    if (auto status = client.query(select.statement.sql, select.statement.params, rows);
        !status.ok())
        return status;
    if (rows.rowCount() != 1 ||
        !std::holds_alternative<std::int64_t>(rows.rows()[0].at("qty")) ||
        std::get<std::int64_t>(rows.rows()[0].at("qty")) != 6)
        return fail("UPDATE result was not observable through SELECT");

    const auto remove = sqlconduit::sql::Builder::deleteFrom(table, dialect)
        .where(sqlconduit::sql::eq("name", std::string("builder-row")))
        .build();
    if (!remove.ok()) return remove.status;
    if (auto status = client.execute(remove.statement.sql, remove.statement.params, affected);
        !status.ok())
        return status;
    if (affected != 1) return fail("DELETE affected row count is not one");
    return runReadConveniences(client, table, dialect, baseValues);
}

#endif
