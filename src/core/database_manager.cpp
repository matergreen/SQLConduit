#include "sqlconduit/core/database_manager.h"
#include "sqlconduit/sql_builder.h"

#include <algorithm>

#include "sqlconduit/driver/driver_registry.h"
#include "sqlconduit/common/logger.h"
#include "sqlconduit/common/observer.h"
#include "sqlconduit/common/sql_analyze.h"
#include "sqlconduit/core/sql_auditor.h"
#include "sqlconduit/core/query_cache.h"
#include "sqlconduit/core/runtime_services.h"
#include "sqlconduit/core/stats_reporter.h"
#include "sqlconduit/core/interceptor.h"
#include "../common/operation_state.h"

#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <type_traits>
#include <utility>
#include <thread>
#include <unordered_set>
#include <variant>

namespace sqlconduit::core {
    namespace {
        thread_local int gTxDepth = 0;

        void waitRetry(std::chrono::milliseconds delay) {
            const auto operation = common::detail::currentOperation();
            if (!operation) { std::this_thread::sleep_for(delay); return; }
            std::mutex mutex;
            std::condition_variable cv;
            auto lease = operation->subscribe([&] {
                std::lock_guard<std::mutex> lock(mutex); cv.notify_all();
            });
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait_until(lock, std::min(operation->deadline(), std::chrono::steady_clock::now() + delay),
                          [&] { return !operation->status().ok(); });
        }
    }

    int currentTransactionDepth() noexcept {
        return gTxDepth;
    }

    namespace {
        int resolveWriteAttempts(const config::RetryConfig &retry) {
            const auto idem = common::ContextScope::current().idempotency;
            if (idem == common::Idempotency::NonIdempotent) return 1;
            if (idem == common::Idempotency::Idempotent) return std::max(1, retry.max_attempts);
            return retry.retry_writes ? std::max(1, retry.max_attempts) : 1;
        }

        void pinRequestWrite() {
            auto &s = common::ContextScope::stack();
            if (s.empty()) return;
            const auto sz = s.size();
            if (sz >= 2) s[sz - 2].wroteInThisRequest = true;
            else s.back().wroteInThisRequest = true;
        }

        template<typename Fn>
        common::Status runWithInterceptors(detail::InterceptorRegistryState &interceptors,
                                           ExecutionView &view,
                                           common::ResultSet *result,
                                           std::int64_t *affected,
                                           Fn &&fn) {
            auto guard = detail::makeInterceptorGuard(interceptors, view);
            if (!guard.active()) return std::forward<Fn>(fn)();
            if (auto st = detail::runBeforeExecution(interceptors, view); !st.ok()) {
                view.status = st;
                view.result = nullptr;
                return st;
            }
            const auto t0 = std::chrono::steady_clock::now();
            const common::ContextScope scope(view.ctx);
            auto st = std::forward<Fn>(fn)();
            view.duration = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0);
            view.status = st;
            view.result = st.ok() ? result : nullptr;
            if (st.ok() && affected) view.affected = *affected;
            detail::runAfterExecution(interceptors, view);
            return st;
        }

        std::int64_t randomJitter(const std::int64_t range) {
            if (range <= 0) return 0;
            static thread_local std::mt19937_64 engine = [] {
                std::uint64_t seed = std::random_device{}();
                seed ^= static_cast<std::uint64_t>(
                    std::chrono::steady_clock::now().time_since_epoch().count());
                seed ^= static_cast<std::uint64_t>(
                    std::hash<std::thread::id>{}(std::this_thread::get_id()));
                return std::mt19937_64(seed);
            }();
            return std::uniform_int_distribution<std::int64_t>(0, range - 1)(engine);
        }

        bool preparedPathUsable(const IDatabaseConnection &conn,
                                const detail::RuntimeServices &services) {
            return services.preparedCacheEnabled.load(std::memory_order_relaxed) &&
                   conn.supportsPrepared();
        }

        template<typename Fn>
        common::Status observe(common::detail::ObservabilityState &observability,
                               const std::string &dataSource,
                               const common::OperationType type,
                               std::uint64_t &rows, Fn &&fn) {
            const auto start = std::chrono::steady_clock::now();
            if (auto stop = common::detail::operationStatus(); !stop.ok()) return stop;
            common::Status status = fn();
            common::OperationEvent event;
            event.dataSource = dataSource;
            event.type = type;
            event.duration = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start);
            event.status = status;
            event.status.message.clear();
            event.rowCount = rows;
            observability.emit(event);
            return status;
        }

        template<typename Fn>
        common::Status observeSqlImpl(common::detail::ObservabilityState &observability,
                                      const std::string &dataSource,
                                      const common::OperationType type,
                                      const std::string &sql,
                                      const common::Params &params,
                                      IDatabaseConnection *connection,
                                      common::ResultSet *result,
                                      std::uint64_t &rows, Fn &&fn);

        template<typename Fn>
        common::Status observeSql(common::detail::ObservabilityState &observability,
                                  const std::string &dataSource,
                                  const common::OperationType type,
                                  const std::string &sql,
                                  const common::Params &params,
                                  IDatabaseConnection *connection,
                                  std::uint64_t &rows, Fn &&fn) {
            return observeSqlImpl(observability, dataSource, type, sql, params, connection,
                                  nullptr, rows, std::forward<Fn>(fn));
        }

        template<typename Fn>
        common::Status observeSql(common::detail::ObservabilityState &observability,
                                  const std::string &dataSource,
                                  const common::OperationType type,
                                  const std::string &sql,
                                  const common::Params &params,
                                  IDatabaseConnection *connection,
                                  common::ResultSet *result,
                                  std::uint64_t &rows, Fn &&fn) {
            return observeSqlImpl(observability, dataSource, type, sql, params, connection,
                                  result, rows, std::forward<Fn>(fn));
        }

        template<typename Fn>
        common::Status observeSqlImpl(common::detail::ObservabilityState &observability,
                                      const std::string &dataSource,
                                      const common::OperationType type,
                                      const std::string &sql,
                                      const common::Params &params,
                                      IDatabaseConnection *connection,
                                      common::ResultSet *result,
                                      std::uint64_t &rows, Fn &&fn) {
            const auto start = std::chrono::steady_clock::now();
            const auto operation = common::detail::currentOperation();
            if (operation) {
                if (auto stop = operation->status(); !stop.ok()) return stop;
            }
            const bool write = type == common::OperationType::Execute || type == common::OperationType::Batch;
            auto cancellation = operation ? operation->bind(connection, write, false) : nullptr;
            if (operation) {
                if (auto stop = operation->status(); !stop.ok()) return stop;
            }
            common::Status status = fn();
            cancellation.reset();
            if (operation) {
                if (auto stop = operation->status(); !stop.ok()) {
                    // A known successful write must not be changed to a claimed rollback.
                    if (!(write && status.ok())) status = std::move(stop);
                    status.connectionBroken = true; // Never reuse a connection targeted by cancellation.
                }
            }
            common::OperationEvent event;
            event.dataSource = dataSource;
            event.type = type;
            event.duration = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start);
            event.status = status;
            event.status.message.clear();
            event.rowCount = rows;
            common::SqlRenderer renderer;
            if (connection) {
                renderer = [connection, &sql, &params](
                    const common::SqlRenderOptions &options, std::string &out) {
                            return connection->renderSqlForLogging(sql, params, options, out);
                        };
            }
            observability.emitSql(std::move(event), sql, renderer, result);
            return status;
        }

        common::Status runGuarded(Session &s, const SessionFn &fn) {
            try {
                return fn(s);
            } catch (const std::exception &e) {
                return common::Status::error(common::ErrorCode::TxError,
                                             std::string("exception in session: ") + e.what());
            } catch (...) {
                return common::Status::error(common::ErrorCode::TxError,
                                             "unknown exception in session");
            }
        }

        constexpr std::chrono::milliseconds kUsePoolDefault{-1};

        void appendValueKey(const common::Value &v, std::string &key);

        std::string cacheKey(const std::string &sql, const common::Params &params) {
            std::string key = sql;
            key.push_back('\x1e');
            key += std::to_string(params.size());
            for (const auto &param: params) {
                key.push_back('\x1f');
                appendValueKey(param, key);
            }
            return key;
        }

        void appendValueKey(const common::Value &v, std::string &key) {
            common::visitValue([&key](const auto &value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::nullptr_t>) {
                    key.push_back('n');
                } else if constexpr (std::is_same_v<T, bool>) {
                    key.push_back('b');
                    key.push_back(value ? '1' : '0');
                } else if constexpr (std::is_same_v<T, std::int64_t>) {
                    key.push_back('i');
                    key += std::to_string(value);
                } else if constexpr (std::is_same_v<T, std::uint64_t>) {
                    key.push_back('u');
                    key += std::to_string(value);
                } else if constexpr (std::is_same_v<T, double>) {
                    std::uint64_t bits = 0;
                    std::memcpy(&bits, &value, sizeof(bits));
                    key.push_back('d');
                    key += std::to_string(bits);
                } else if constexpr (std::is_same_v<T, common::Timestamp>) {
                    key.push_back('t');
                    key += std::to_string(value.time_since_epoch().count());
                } else if constexpr (std::is_same_v<T, std::string>) {
                    key.push_back('s');
                    key += std::to_string(value.size());
                    key.push_back(':');
                    key += value;
                } else if constexpr (std::is_same_v<T, common::Decimal> ||
                                     std::is_same_v<T, common::Date> ||
                                     std::is_same_v<T, common::Time> ||
                                     std::is_same_v<T, common::Uuid> ||
                                     std::is_same_v<T, common::Json> ||
                                     std::is_same_v<T, common::IntervalYearMonth> ||
                                     std::is_same_v<T, common::IntervalDaySecond>) {
                    if constexpr (std::is_same_v<T, common::Decimal>) key.push_back('m');
                    else if constexpr (std::is_same_v<T, common::Date>) key.push_back('a');
                    else if constexpr (std::is_same_v<T, common::Time>) key.push_back('o');
                    else if constexpr (std::is_same_v<T, common::Uuid>) key.push_back('g');
                    else if constexpr (std::is_same_v<T, common::IntervalYearMonth>) key.push_back('y');
                    else if constexpr (std::is_same_v<T, common::IntervalDaySecond>) key.push_back('v');
                    else key.push_back('j');
                    key += std::to_string(value.value.size());
                    key.push_back(':');
                    key += value.value;
                } else if constexpr (std::is_same_v<T, common::Blob>) {
                    key.push_back('x');
                    key += std::to_string(value.size());
                    key.push_back(':');
                    key.append(reinterpret_cast<const char *>(value.data()), value.size());
                } else if constexpr (std::is_same_v<T, common::Array>) {
                    key.push_back('A');
                    key += std::to_string(value.items.size());
                    for (const auto &item: value.items) {
                        key.push_back('\x1f');
                        appendValueKey(item, key);
                    }
                } else if constexpr (std::is_same_v<T, common::Composite>) {
                    key.push_back('C');
                    key += std::to_string(value.fields.size());
                    for (const auto &field: value.fields) {
                        key.push_back('\x1f');
                        key += std::to_string(field.first.size());
                        key.push_back(':');
                        key += field.first;
                        appendValueKey(field.second, key);
                    }
                } else if constexpr (std::is_same_v<T, common::TypedArray>) {
                    key.push_back('Y');
                    key += value.typeName;
                    key += std::to_string(value.items.size());
                    for (const auto &item: value.items) appendValueKey(item, key);
                } else if constexpr (std::is_same_v<T, common::TypedComposite>) {
                    key.push_back('O');
                    key += value.typeName;
                    key += std::to_string(value.fields.size());
                    for (const auto &field: value.fields) {
                        key += field.first;
                        appendValueKey(field.second, key);
                    }
                } else {
                    key.push_back('?');
                }
            }, v);
        }
    }

    DataSource::DataSource(std::weak_ptr<ConnectionPool> pool, std::string name,
                           config::RetryConfig retry,
                           config::CircuitBreakerConfig circuitBreaker,
                           std::shared_ptr<IRateLimiter> rateLimiter,
                           const bool readOnly, const bool readReplica)
        : DataSource(std::move(pool), std::move(name), retry, circuitBreaker,
                     std::move(rateLimiter), readOnly, readReplica,
                     detail::defaultRuntimeServices()) {
    }

    DataSource::DataSource(std::weak_ptr<ConnectionPool> pool, std::string name,
                           config::RetryConfig retry,
                           config::CircuitBreakerConfig circuitBreaker,
                           std::shared_ptr<IRateLimiter> rateLimiter,
                           const bool readOnly, const bool readReplica,
                           std::shared_ptr<detail::RuntimeServices> services)
        : pool_(std::move(pool)), name_(std::move(name)), retry_(retry),
          circuitBreaker_(circuitBreaker), rateLimiter_(std::move(rateLimiter)),
          readOnly_(readOnly), readReplica_(readReplica), services_(std::move(services)) {
    }

    DataSource::DataSource(std::string name, std::shared_ptr<DataSource> primary,
                           std::vector<std::shared_ptr<DataSource> > weightedReplicas,
                           const std::chrono::milliseconds readAfterWrite,
                           const bool fallbackToPrimary,
                           std::shared_ptr<IRateLimiter> rateLimiter,
                           const bool readOnly,
                           std::vector<std::shared_ptr<DataSource> > failoverPrimaries,
                           const bool requireHealthy,
                           std::shared_ptr<WriteBuffer> writeBuffer)
        : DataSource(std::move(name), std::move(primary),
                     std::move(weightedReplicas), readAfterWrite,
                     fallbackToPrimary, std::move(rateLimiter), readOnly,
                     std::move(failoverPrimaries), requireHealthy,
                     std::move(writeBuffer), detail::defaultRuntimeServices()) {
    }

    DataSource::DataSource(std::string name, std::shared_ptr<DataSource> primary,
                           std::vector<std::shared_ptr<DataSource> > weightedReplicas,
                           const std::chrono::milliseconds readAfterWrite,
                           const bool fallbackToPrimary,
                           std::shared_ptr<IRateLimiter> rateLimiter,
                           const bool readOnly,
                           std::vector<std::shared_ptr<DataSource> > failoverPrimaries,
                           const bool requireHealthy,
                           std::shared_ptr<WriteBuffer> writeBuffer,
                           std::shared_ptr<detail::RuntimeServices> services)
        : name_(std::move(name)), primary_(std::move(primary)),
          replicas_(std::move(weightedReplicas)), readAfterWrite_(readAfterWrite),
          fallbackToPrimary_(fallbackToPrimary), rateLimiter_(std::move(rateLimiter)),
          readOnly_(readOnly), failoverPrimaries_(std::move(failoverPrimaries)),
          requireHealthy_(requireHealthy), writeBuffer_(std::move(writeBuffer)),
          services_(std::move(services)) {
    }

    Session::~Session() {
        cleanupOpenTransaction();
    }

    void Session::cleanupOpenTransaction() noexcept {
        if (!txOpen_ || !h_) return;
        try {
            if ((*h_)->rollback().ok()) {
                txOpen_ = false;
                if (gTxDepth > 0) --gTxDepth;
                return;
            }
        } catch (...) {
        }
        txOpen_ = false;
        if (gTxDepth > 0) --gTxDepth;
        h_->invalidate();
    }

    common::Status Session::auditStatement(const std::string &sql,
                                           const common::OperationType type) const {
        if (!audit_.enabled) return common::Status::OK();
        return services_->sqlAuditor.check(sql, type, audit_.readOnly);
    }

    common::Status Session::runPreparedQuery(const std::string &sql,
                                             const common::Params &params,
                                             common::ResultSet &out) const {
        IDatabaseConnection *conn = h_->get();
        if (!preparedPathUsable(*conn, *services_)) return conn->query(sql, params, out);

        PreparedStatementHandle handle;
        if (const auto st = conn->prepare(sql, params, handle); !st.ok())
            return conn->query(sql, params, out);
        return conn->executePrepared(handle, params, out);
    }

    common::Status Session::runPreparedExec(const std::string &sql,
                                            const common::Params &params,
                                            std::int64_t &affected,
                                            common::GeneratedKeys *keys) const {
        IDatabaseConnection *conn = h_->get();
        if (keys || !preparedPathUsable(*conn, *services_)) {
            return keys
                       ? conn->execute(sql, params, affected, *keys)
                       : conn->execute(sql, params, affected);
        }
        PreparedStatementHandle handle;
        if (const auto st = conn->prepare(sql, params, handle); !st.ok())
            return conn->execute(sql, params, affected);
        return conn->executePrepared(handle, params, affected);
    }

    common::Status Session::queryForAsyncEngine(const std::string &sql,
                                                const common::Params &params,
                                                common::ResultSet &out) const {
        out.clear();
        std::uint64_t rows = 0;
        const auto status = observeSql(
            services_->observability, dataSource_, common::OperationType::Query,
            sql, params, h_->get(), &out, rows, [&] {
                const auto result = params.empty()
                                        ? (*h_)->query(sql, out)
                                        : runPreparedQuery(sql, params, out);
                rows = out.rowCount();
                return result;
            });
        if (status.connectionBroken) h_->invalidate();
        return status;
    }

    common::Status Session::executeForAsyncEngine(const std::string &sql,
                                                  const common::Params &params,
                                                  std::int64_t &affected) const {
        std::uint64_t rows = 0;
        const auto status = observeSql(
            services_->observability, dataSource_, common::OperationType::Execute,
            sql, params, h_->get(), rows, [&] {
                const auto result = params.empty()
                                        ? (*h_)->execute(sql, affected)
                                        : runPreparedExec(sql, params, affected, nullptr);
                rows = affected > 0 ? static_cast<std::uint64_t>(affected) : 0;
                if (result.ok()) didWrite_ = true;
                return result;
            });
        if (status.connectionBroken) h_->invalidate();
        return status;
    }


    common::ExecuteResult Session::execute(const std::string &sql, const common::Params &params) const {
        common::ExecuteResult result; result.status = execute(sql, params, result.affected); return result;
    }
    common::QueryResult Session::query(const std::string &sql, const common::Params &params) const {
        common::QueryResult result; result.status = query(sql, params, result.rows);
        if (!result.ok()) result.rows.clear();
        return result;
    }
    common::QueryResult Session::queryNamed(const std::string &sql, const common::NamedParams &params) const {
        auto bound = common::bindNamed(sql, params);
        if (!bound.ok()) return {std::move(bound.status), {}};
        return query(bound.sql, bound.params);
    }
    common::ExecuteResult Session::executeNamed(const std::string &sql, const common::NamedParams &params) const {
        common::ExecuteResult result; auto bound = common::bindNamed(sql, params);
        result.status = bound.ok() ? execute(bound.sql, bound.params, result.affected) : std::move(bound.status);
        return result;
    }

    common::QueryResult Session::query(const sql::BuildResult &build) const {
        if (!build.ok()) { common::QueryResult result; result.status = build.status; return result; }
        return query(build.statement);
    }

    common::ExecuteResult Session::execute(const sql::BuildResult &build) const {
        if (!build.ok()) { common::ExecuteResult result; result.status = build.status; return result; }
        return execute(build.statement);
    }

    common::QueryResult Session::query(const sql::Statement &build) const {
        return query(build.sql, build.params);
    }

    common::ExecuteResult Session::execute(const sql::Statement &build) const {
        common::ExecuteResult result; result.status = execute(build.sql, build.params, result.affected); return result;
    }

    common::Status Session::query(const std::string &sql, common::ResultSet &out) const {
        out.clear();
        if (const auto a = auditStatement(sql, common::OperationType::Query); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Query, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Query,
            nullptr, &out,
            0, std::chrono::microseconds{0},
            common::Status::OK(), false,
            0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, &out, nullptr, [&] {
            std::uint64_t rows = 0;
            const common::Params params;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Query, sql,
                                           params,
                                           h_->get(), &out, rows, [&] {
                                               const auto result = (*h_)->query(sql, out);
                                               rows = out.rowCount();
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::query(const std::string &sql, const common::Params &params,
                                  common::ResultSet &out) const {
        out.clear();
        if (const auto a = auditStatement(sql, common::OperationType::Query); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Query, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Query,
            &params, &out, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, &out, nullptr, [&] {
            std::uint64_t rows = 0;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Query, sql,
                                           params,
                                           h_->get(), rows, [&] {
                                               const auto result = runPreparedQuery(sql, params, out);
                                               rows = out.rowCount();
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::queryAll(const std::string &sql,
                                     std::vector<common::ResultSet> &out) const {
        return queryAll(sql, common::Params{}, out);
    }

    common::Status Session::queryAll(const std::string &sql, const common::Params &params,
                                     std::vector<common::ResultSet> &out) const {
        out.clear();
        if (const auto a = auditStatement(sql, common::OperationType::Query); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Query, ctx);
        std::uint64_t rows = 0;
        const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Query, sql, params,
                                       h_->get(), rows, [&] {
                                           const auto r = (*h_)->queryAll(sql, params, out);
                                           for (const auto &set: out) rows += set.rowCount();
                                           return r;
                                       });
        if (status.connectionBroken) h_->invalidate();
        return status;
    }

    common::Status Session::call(const std::string &sql, const common::CallParams &params,
                                 common::CallOutput &out) const {
        out.clear();
        if (const auto a = auditStatement(sql, common::OperationType::Execute); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Execute, ctx);
        common::Params observed;
        observed.reserve(params.size());
        for (const auto &param: params) observed.push_back(param.value);
        std::uint64_t rows = 0;
        const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Execute, sql,
                                       observed,
                                       h_->get(), rows, [&] {
                                           const auto result = (*h_)->call(sql, params, out);
                                           for (const auto &set: out.sets) rows += set.rowCount();
                                           if (out.affected > 0)
                                               rows += static_cast<std::uint64_t>(out.affected);
                                           if (result.ok()) didWrite_ = true;
                                           return result;
                                       });
        if (status.connectionBroken) h_->invalidate();
        return status;
    }

    common::Status Session::execute(const std::string &sql, std::int64_t &affected) const {
        if (const auto a = auditStatement(sql, common::OperationType::Execute); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Execute,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            std::uint64_t rows = 0;
            const common::Params params;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Execute, sql,
                                           params,
                                           h_->get(), rows, [&] {
                                               const auto result = (*h_)->execute(sql, affected);
                                               rows = affected > 0 ? static_cast<std::uint64_t>(affected) : 0;
                                               if (result.ok()) didWrite_ = true;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::execute(const std::string &sql, const common::Params &params,
                                    std::int64_t &affected) const {
        if (const auto a = auditStatement(sql, common::OperationType::Execute); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Execute,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            std::uint64_t rows = 0;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Execute, sql,
                                           params,
                                           h_->get(), rows, [&] {
                                               const auto result = runPreparedExec(sql, params, affected, nullptr);
                                               rows = affected > 0 ? static_cast<std::uint64_t>(affected) : 0;
                                               if (result.ok()) didWrite_ = true;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::queryEach(const std::string &sql, const common::Params &params,
                                      const common::RowCallback &callback,
                                      std::uint64_t &rows) const {
        if (const auto a = auditStatement(sql, common::OperationType::Stream); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Stream, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Stream,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            std::uint64_t observedRows = 0;
            std::exception_ptr callbackError;
            const common::RowCallback guardedCallback = [&](const common::Row &row) {
                try {
                    if (!services_->interceptors.active()) return callback(row);
                    auto transformed = row;
                    detail::runOnRow(services_->interceptors, view, transformed);
                    return callback(transformed);
                } catch (...) {
                    callbackError = std::current_exception();
                    return false;
                }
            };
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Stream, sql,
                                           params,
                                           h_->get(), observedRows, [&] {
                                               auto result = (*h_)->queryEach(sql, params, guardedCallback, rows);
                                               if (result.ok() && callbackError) {
                                                   try {
                                                       std::rethrow_exception(callbackError);
                                                   } catch (const std::exception &e) {
                                                       result = common::Status::error(
                                                           common::ErrorCode::QueryError,
                                                           std::string("stream callback threw: ") + e.what());
                                                   } catch (...) {
                                                       result = common::Status::error(
                                                           common::ErrorCode::QueryError,
                                                           "stream callback threw an unknown exception");
                                                   }
                                               }
                                               observedRows = rows;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::executeBatch(const std::string &sql,
                                         const common::ParamBatch &batch,
                                         common::BatchResult &out) const {
        if (const auto a = auditStatement(sql, common::OperationType::Batch); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Batch, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Batch,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            std::uint64_t rows = 0;
            const common::Params noParams;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Batch, sql,
                                           noParams,
                                           nullptr, rows, [&] {
                                               const auto result = (*h_)->executeBatch(sql, batch, out);
                                               rows = out.totalAffected() > 0
                                                          ? static_cast<std::uint64_t>(out.totalAffected())
                                                          : 0;
                                               if (result.ok()) didWrite_ = true;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::execute(const std::string &sql, std::int64_t &affected,
                                    common::GeneratedKeys &out) const {
        if (const auto a = auditStatement(sql, common::OperationType::Execute); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Execute,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            std::uint64_t rows = 0;
            const common::Params params;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Execute, sql,
                                           params,
                                           h_->get(), rows, [&] {
                                               const auto result = (*h_)->execute(sql, affected, out);
                                               rows = affected > 0 ? static_cast<std::uint64_t>(affected) : 0;
                                               if (result.ok()) didWrite_ = true;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::execute(const std::string &sql, const common::Params &params,
                                    std::int64_t &affected, common::GeneratedKeys &out) const {
        if (const auto a = auditStatement(sql, common::OperationType::Execute); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Execute,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            std::uint64_t rows = 0;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Execute, sql,
                                           params,
                                           h_->get(), rows, [&] {
                                               const auto result = runPreparedExec(sql, params, affected, &out);
                                               rows = affected > 0 ? static_cast<std::uint64_t>(affected) : 0;
                                               if (result.ok()) didWrite_ = true;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::query(const std::string &sql, const common::StreamParams &params,
                                  common::ResultSet &out) const {
        out.clear();
        if (const auto a = auditStatement(sql, common::OperationType::Query); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Query, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Query,
            nullptr, &out, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, &out, nullptr, [&] {
            std::uint64_t rows = 0;
            const common::Params noParams;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Query, sql,
                                           noParams,
                                           h_->get(), rows, [&] {
                                               const auto result = (*h_)->query(sql, params, out);
                                               rows = out.rowCount();
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::execute(const std::string &sql, const common::StreamParams &params,
                                    std::int64_t &affected, common::GeneratedKeys &out) const {
        if (const auto a = auditStatement(sql, common::OperationType::Execute); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Execute,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            std::uint64_t rows = 0;
            const common::Params noParams;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Execute, sql,
                                           noParams,
                                           h_->get(), rows, [&] {
                                               const auto result = (*h_)->execute(sql, params, affected, out);
                                               rows = affected > 0 ? static_cast<std::uint64_t>(affected) : 0;
                                               if (result.ok()) didWrite_ = true;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::executeBatch(const std::string &sql,
                                         const common::StreamParamBatch &batch,
                                         common::BatchResult &out) const {
        if (const auto a = auditStatement(sql, common::OperationType::Batch); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Batch, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Batch,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            std::uint64_t rows = 0;
            const common::Params noParams;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Batch, sql,
                                           noParams,
                                           nullptr, rows, [&] {
                                               const auto result = (*h_)->executeBatch(sql, batch, out);
                                               rows = out.totalAffected() > 0
                                                          ? static_cast<std::uint64_t>(out.totalAffected())
                                                          : 0;
                                               if (result.ok()) didWrite_ = true;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::prepare(const std::string &sql, const common::Params &typesSample,
                                    PreparedStatementHandle &out) const {
        out = PreparedStatementHandle{};
        if (const auto a = auditStatement(sql, common::OperationType::Query); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Query, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Query,
            &typesSample, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            return (*h_)->prepare(sql, typesSample, out);
        });
    }

    common::Status Session::executePrepared(const PreparedStatementHandle &h,
                                            const common::Params &params,
                                            common::ResultSet &out) const {
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, "<prepared>", common::OperationType::Query, ctx);
        ExecutionView view{
            dataSource_, "<prepared>", common::OperationType::Query,
            &params, &out, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, &out, nullptr, [&] {
            std::uint64_t rows = 0;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Query,
                                           "<prepared>",
                                           params, h_->get(), &out, rows, [&] {
                                               const auto result = (*h_)->executePrepared(h, params, out);
                                               rows = out.rowCount();
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    common::Status Session::executePrepared(const PreparedStatementHandle &h,
                                            const common::Params &params,
                                            std::int64_t &affected) const {
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, "<prepared>", common::OperationType::Execute, ctx);
        ExecutionView view{
            dataSource_, "<prepared>", common::OperationType::Execute,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            std::uint64_t rows = 0;
            const auto status = observeSql(services_->observability, dataSource_, common::OperationType::Execute,
                                           "<prepared>",
                                           params, h_->get(), rows, [&] {
                                               const auto result = (*h_)->executePrepared(h, params, affected);
                                               rows = affected > 0 ? static_cast<std::uint64_t>(affected) : 0;
                                               if (result.ok()) didWrite_ = true;
                                               return result;
                                           });
            if (status.connectionBroken) h_->invalidate();
            return status;
        });
    }

    Cursor::~Cursor() noexcept {
        if (impl_) {
            try {
                impl_->close();
            } catch (...) {
                SQLCONDUIT_LOG_WARN("cursor: close on destruction failed");
            }
            impl_.reset();
        }
        cursorLease_.reset();
    }

    common::Status Session::openCursor(const std::string &sql, const common::Params &params,
                                       const CursorOptions &opts,
                                       std::unique_ptr<Cursor> &out) const {
        if (const auto a = auditStatement(sql, common::OperationType::Select); !a.ok()) return a;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, dataSource_, sql, common::OperationType::Select, ctx);
        ExecutionView view{
            dataSource_, sql, common::OperationType::Select,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            std::unique_ptr<ICursor> impl;
            const auto status = (*h_)->openCursor(sql, params, opts, impl);
            if (!status.ok()) return status;
            if (!impl)
                return common::Status::error(common::ErrorCode::CursorError,
                                             "driver opened no cursor");
            Cursor::RowTransform transform = [dataSource = dataSource_, sql, params, ctx,
                        services = services_]
            (common::Row &row) mutable {
                ExecutionView rowView{
                    dataSource, sql, common::OperationType::Select,
                    &params, nullptr, 0, std::chrono::microseconds{0},
                    common::Status::OK(), false, 0, ctx
                };
                detail::runOnRow(services->interceptors, rowView, row);
            };
            out = std::make_unique<Cursor>(nullptr, std::move(impl), audit_,
                                           Cursor::Binding::BorrowedInSession,
                                           std::shared_ptr<void>{}, std::move(transform));
            return common::Status::OK();
        });
    }

    common::Status Session::begin() {
        std::uint64_t rows = 0;
        const auto st = observe(services_->observability, dataSource_, common::OperationType::Begin, rows,
                                [&] { return (*h_)->begin(); });
        if (st.connectionBroken) h_->invalidate();
        if (st.ok()) {
            if (!txOpen_) ++gTxDepth;
            txOpen_ = true;
        }
        return st;
    }

    common::Status Session::begin(const common::TransactionOptions &options) {
        std::uint64_t rows = 0;
        const auto st = observe(services_->observability, dataSource_, common::OperationType::Begin, rows,
                                [&] { return (*h_)->begin(options); });
        if (st.connectionBroken) h_->invalidate();
        if (st.ok()) {
            if (!txOpen_) ++gTxDepth;
            txOpen_ = true;
        }
        return st;
    }

    common::Status Session::commit() {
        std::uint64_t rows = 0;
        const auto st = observe(services_->observability, dataSource_, common::OperationType::Commit, rows,
                                [&] { return (*h_)->commit(); });
        if (st.connectionBroken) h_->invalidate();
        if (txOpen_) {
            txOpen_ = false;
            if (gTxDepth > 0) --gTxDepth;
        }
        return st;
    }

    common::Status Session::rollback() {
        std::uint64_t rows = 0;
        const auto st = observe(services_->observability, dataSource_, common::OperationType::Rollback, rows,
                                [&] { return (*h_)->rollback(); });
        if (st.connectionBroken) h_->invalidate();
        if (txOpen_) {
            txOpen_ = false;
            if (gTxDepth > 0) --gTxDepth;
        }
        return st;
    }

    common::Status Session::savepoint(const std::string &name) {
        std::uint64_t rows = 0;
        const auto status = observe(services_->observability, dataSource_, common::OperationType::Savepoint, rows,
                                    [&] { return (*h_)->savepoint(name); });
        if (status.connectionBroken) h_->invalidate();
        return status;
    }

    common::Status Session::releaseSavepoint(const std::string &name) {
        std::uint64_t rows = 0;
        const auto status = observe(services_->observability, dataSource_, common::OperationType::Savepoint, rows,
                                    [&] { return (*h_)->releaseSavepoint(name); });
        if (status.connectionBroken) h_->invalidate();
        return status;
    }

    common::Status Session::rollbackToSavepoint(const std::string &name) {
        std::uint64_t rows = 0;
        const auto status = observe(services_->observability, dataSource_, common::OperationType::Savepoint, rows,
                                    [&] { return (*h_)->rollbackToSavepoint(name); });
        if (status.connectionBroken) h_->invalidate();
        return status;
    }

    common::Status Session::cancel() const {
        std::uint64_t rows = 0;
        const auto status = observe(services_->observability, dataSource_, common::OperationType::Cancel, rows, [&] {
            try {
                return (*h_)->cancel();
            } catch (const std::exception &e) {
                return common::Status::error(common::ErrorCode::Cancelled,
                                             std::string("driver cancel threw: ") + e.what());
            } catch (...) {
                return common::Status::error(common::ErrorCode::Cancelled,
                                             "driver cancel threw an unknown exception");
            }
        });
        if (status.connectionBroken) h_->invalidate();
        return status;
    }

    std::shared_ptr<DataSource> DataSource::readTarget() const {
        if (!primary_) return nullptr;
        if (shadow_ && common::ContextScope::current().shadow) return shadow_;
        if (common::ContextScope::current().wroteInThisRequest) return primary_;
        if (readAfterWrite_ > std::chrono::milliseconds(0)) {
            const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const auto last = lastWriteNs_.load();
            if (last > 0 && now - last < std::chrono::duration_cast<std::chrono::nanoseconds>(
                    readAfterWrite_).count())
                return primary_;
        }
        if (replicas_.empty()) return primary_;
        thread_local std::uint64_t tlsRound = 0;
        const auto start = (tlsRound++) % replicas_.size();
        for (std::size_t offset = 0; offset < replicas_.size(); ++offset) {
            const auto &candidate = replicas_[(start + offset) % replicas_.size()];
            if (candidate && !candidate->isCircuitOpen()) return candidate;
        }
        return primary_;
    }

    void DataSource::markWrite() const {
        if (primary_) {
            lastWriteNs_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            services_->queryCache.invalidate(name_);
            services_->queryCache.invalidate(primary_->name_);
            for (const auto &replica: replicas_)
                services_->queryCache.invalidate(replica->name_);
            for (const auto &candidate: failoverPrimaries_)
                if (candidate) services_->queryCache.invalidate(candidate->name_);
            return;
        }
        services_->queryCache.invalidate(name_);
        pinRequestWrite();
    }

    common::Status DataSource::preGate(const std::string &sql,
                                       const common::OperationType type) const {
        if (auto stop = common::detail::operationStatus(); !stop.ok()) return stop;
        if (const auto s = services_->sqlAuditor.check(sql, type, readOnly_); !s.ok()) {
            services_->phase(common::ExecutionPhase::Rejected, common::ContextScope::current(), {}, s.code);
            return s;
        }
        if (const auto limiter = std::atomic_load(&rateLimiter_)) {
            const std::uint64_t fp = limiter->usesFingerprint()
                                         ? common::sql::fingerprintTemplate(sql)
                                         : 0;
            if (!limiter->acquire(fp)) {
                auto status = common::Status::error(common::ErrorCode::RateLimited,
                                                    "datasource '" + name_ + "' rate limited");
                status.retryable = false;
                services_->phase(common::ExecutionPhase::Rejected, common::ContextScope::current(), {}, status.code);
                return status;
            }
        }
        return common::Status::OK();
    }

    common::Status DataSource::gateSession() const {
        const auto limiter = std::atomic_load(&rateLimiter_);
        if (!limiter) return common::Status::OK();
        if (!limiter->acquire(0)) {
            auto status = common::Status::error(common::ErrorCode::RateLimited,
                                                "datasource '" + name_ + "' rate limited");
            status.retryable = false;
            services_->phase(common::ExecutionPhase::Rejected, common::ContextScope::current(), {}, status.code);
            return status;
        }
        return common::Status::OK();
    }

    bool DataSource::isCircuitOpen() const {
        if (circuitBreaker_.failure_threshold <= 0) return false;
        return circuitOpenUntil_.load(std::memory_order_acquire) >
               std::chrono::steady_clock::now();
    }

    std::vector<std::shared_ptr<DataSource> > DataSource::writeTargets() const {
        std::vector<std::shared_ptr<DataSource> > targets;
        if (!primary_) return targets;
        if (shadow_ && common::ContextScope::current().shadow) {
            targets.push_back(shadow_);
            return targets;
        }
        if (failoverPrimaries_.empty()) {
            targets.push_back(primary_);
            return targets;
        }
        targets.reserve(failoverPrimaries_.size());
        for (const auto &candidate: failoverPrimaries_) {
            if (!candidate) continue;
            if (candidate->isCircuitOpen()) continue;
            if (requireHealthy_ && candidate->pool_.expired()) continue;
            targets.push_back(candidate);
        }
        return targets;
    }

    bool DataSource::safeToFailoverWrite(const common::Status &status) {
        switch (status.code) {
            case common::ErrorCode::ConnectionFailed:
                return !status.connectionBroken && status.sqlState.empty();
            case common::ErrorCode::PoolExhausted:
            case common::ErrorCode::PoolClosed:
            case common::ErrorCode::CircuitOpen:
            case common::ErrorCode::DriverDisabled:
                return true;
            default:
                return false;
        }
    }

    common::Status DataSource::dispatchWrite(
        const std::function<common::Status(const std::shared_ptr<DataSource> &)> &attempt,
        const std::function<common::Status()> &buffered) const {
        if (shadow_ && common::ContextScope::current().shadow) {
            const auto st = attempt(shadow_);
            return st;
        }
        const auto targets = writeTargets();

        auto status = common::Status::error(
            common::ErrorCode::CircuitOpen,
            "group '" + name_ + "': no writable primary available");
        status.retryable = true;

        for (const auto &target: targets) {
            status = attempt(target);
            if (status.ok()) {
                markWrite();
                return status;
            }
            if (!safeToFailoverWrite(status))
                return status;
        }

        if (buffered && writeBuffer_ && writeBuffer_->enabled() &&
            writeBuffer_->enqueue(buffered)) {
            auto accepted = common::Status::error(
                common::ErrorCode::Buffered,
                "group '" + name_ + "': write accepted into buffer, not yet committed");
            accepted.retryable = false;
            SQLCONDUIT_LOG_WARN("group [" + name_ + "] no writable primary, write buffered");
            return accepted;
        }
        return status;
    }

    common::Status DataSource::beforeAttempt() const {
        if (auto stop = common::detail::operationStatus(); !stop.ok()) return stop;
        if (circuitBreaker_.failure_threshold <= 0) return common::Status::OK();
        const auto now = std::chrono::steady_clock::now();
        const auto openUntil = circuitOpenUntil_.load(std::memory_order_acquire);
        if (openUntil > now) {
            services_->phase(common::ExecutionPhase::Rejected, common::ContextScope::current(), {}, common::ErrorCode::CircuitOpen);
            return common::Status::error(common::ErrorCode::CircuitOpen,
                                         "datasource '" + name_ + "' circuit is open");
        }
        if (openUntil != std::chrono::steady_clock::time_point{}) {
            if (bool expected = false; !halfOpenInFlight_.compare_exchange_strong(expected, true,
                std::memory_order_acq_rel)) {
                services_->phase(common::ExecutionPhase::Rejected, common::ContextScope::current(), {}, common::ErrorCode::CircuitOpen);
                return common::Status::error(common::ErrorCode::CircuitOpen,
                                             "datasource '" + name_ + "' circuit is half-open");
            }
        }
        return common::Status::OK();
    }

    void DataSource::afterAttempt(const common::Status &status) const {
        if ((status.code == common::ErrorCode::Cancelled || status.code == common::ErrorCode::QueryTimeout) &&
            !common::detail::operationStatus().ok()) {
            halfOpenInFlight_.store(false, std::memory_order_release);
            return; // An application budget is not evidence of database unhealthiness.
        }
        if (!status.ok()) lastError_.store(status.code, std::memory_order_relaxed);
        if (circuitBreaker_.failure_threshold <= 0) return;
        if (status.ok()) {
            consecutiveFailures_.store(0, std::memory_order_release);
            halfOpenInFlight_.store(false, std::memory_order_release);
            circuitOpenUntil_.store(std::chrono::steady_clock::time_point{},
                                    std::memory_order_release);
            return;
        }
        halfOpenInFlight_.store(false, std::memory_order_release);
        if (!status.retryable && !status.connectionBroken) {
            consecutiveFailures_.store(0, std::memory_order_release);
            circuitOpenUntil_.store(std::chrono::steady_clock::time_point{},
                                    std::memory_order_release);
            return;
        }
        if (const int n = ++consecutiveFailures_; n >= circuitBreaker_.failure_threshold) {
            circuitOpenUntil_.store(std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds(circuitBreaker_.open_interval_ms),
                                    std::memory_order_release);
        }
    }

    std::chrono::milliseconds DataSource::retryDelay(const int attempt) const {
        if (retry_.initial_backoff_ms <= 0) return std::chrono::milliseconds(0);
        std::int64_t delay = retry_.initial_backoff_ms;
        for (int i = 1; i < attempt && delay < retry_.max_backoff_ms; ++i)
            delay = std::min<std::int64_t>(delay * 2, retry_.max_backoff_ms);
        const auto range = std::max<std::int64_t>(1, delay / 4 + 1);
        const auto jitter = randomJitter(range);
        return std::chrono::milliseconds(std::min<std::int64_t>(
            retry_.max_backoff_ms, delay + jitter));
    }

    common::Status DataSource::borrowSession(std::unique_ptr<ConnectionPool::Handle> &out,
                                             std::chrono::milliseconds timeout) const {
        const auto pool = pool_.lock();
        if (!pool) {
            return common::Status::error(common::ErrorCode::PoolClosed,
                                         "datasource '" + name_ + "' has been shut down");
        }
        common::ErrorCode code = common::ErrorCode::Ok;
        std::string err;
        auto h = pool->borrow(code, err, timeout);
        if (!h) {
            auto status = common::Status::error(code, err);
            if (code == common::ErrorCode::ConnectionFailed) {
                status.retryable = true;
                status.connectionBroken = true;
            }
            return status;
        }
        (*h)->setPreparedCacheLimit(
            services_->preparedCacheMaxPerConnection.load(std::memory_order_relaxed));
        out = std::move(h);
        return common::Status::OK();
    }

    bool DataSource::cacheEligible() const {
        return !primary_ && services_->queryCache.enabled() &&
               (!services_->queryCache.replicaOnly() ||
                readReplica_.load(std::memory_order_acquire));
    }

    bool DataSource::cacheLookup(const std::string &sql, const common::Params &params,
                                 common::ResultSet &out, std::string &key) const {
        if (!cacheEligible()) return false;
        if (common::ContextScope::current().shadow) return false;
        key = cacheKey(sql, params);
        return services_->queryCache.get(name_, key, out);
    }

    void DataSource::cacheStore(const std::string &key, const common::ResultSet &rows) const {
        if (common::ContextScope::current().shadow) return;
        if (rows.transformed) return;
        if (!primary_ && services_->queryCache.enabled())
            services_->queryCache.put(name_, key, rows);
    }

    common::Status DataSource::query(const std::string &sql, common::ResultSet &out) const {
        if (const auto g = preGate(sql, common::OperationType::Query); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Query, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Query,
            nullptr, &out,
            0, std::chrono::microseconds{0},
            common::Status::OK(), false,
            0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, &out, nullptr, [&] {
            return queryUngated(sql, out);
        });
    }

    common::Status DataSource::queryUngated(const std::string &sql, common::ResultSet &out) const {
        if (primary_) {
            const auto target = readTarget();
            auto status = target->queryUngated(sql, out);
            if (target != primary_ && fallbackToPrimary_ &&
                (status.retryable || status.connectionBroken ||
                 status.code == common::ErrorCode::CircuitOpen)) {
                out.clear();
                status = primary_->queryUngated(sql, out);
            }
            return status;
        }
        const bool caching = services_->queryCache.enabled() &&
                             (!services_->queryCache.replicaOnly() ||
                              readReplica_.load(std::memory_order_acquire)) &&
                             !common::ContextScope::current().shadow;
        std::string key;
        if (caching) {
            key = cacheKey(sql, common::Params{});
            if (services_->queryCache.get(name_, key, out)) return common::Status::OK();
        }
        common::Status status;
        const int attempts = std::max(1, retry_.max_attempts);
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
            if (attempt > 1) out.clear();
            std::unique_ptr<ConnectionPool::Handle> h;
            status = borrowSession(h, kUsePoolDefault);
            if (status.ok()) {
                Session s(std::move(h), name_, driverType_, services_);
                status = s.query(sql, out);
            }
            afterAttempt(status);
            if (status.ok()) {
                if (caching) services_->queryCache.put(name_, key, out);
                return status;
            }
            if (!status.retryable || attempt == attempts) return status;
            waitRetry(retryDelay(attempt));
        }
        return status;
    }

    common::Status DataSource::query(const std::string &sql, const common::Params &params,
                                     common::ResultSet &out) const {
        if (const auto g = preGate(sql, common::OperationType::Query); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Query, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Query,
            &params, &out, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, &out, nullptr, [&] {
            return queryUngated(sql, params, out);
        });
    }

    common::Status DataSource::queryUngated(const std::string &sql, const common::Params &params,
                                            common::ResultSet &out) const {
        if (primary_) {
            const auto target = readTarget();
            auto status = target->queryUngated(sql, params, out);
            if (target != primary_ && fallbackToPrimary_ &&
                (status.retryable || status.connectionBroken ||
                 status.code == common::ErrorCode::CircuitOpen)) {
                out.clear();
                status = primary_->queryUngated(sql, params, out);
            }
            return status;
        }
        const bool caching = services_->queryCache.enabled() &&
                             (!services_->queryCache.replicaOnly() ||
                              readReplica_.load(std::memory_order_acquire)) &&
                             !common::ContextScope::current().shadow;
        std::string key;
        if (caching) {
            key = cacheKey(sql, params);
            if (services_->queryCache.get(name_, key, out)) return common::Status::OK();
        }
        common::Status status;
        const int attempts = std::max(1, retry_.max_attempts);
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
            if (attempt > 1) out.clear();
            std::unique_ptr<ConnectionPool::Handle> h;
            status = borrowSession(h, kUsePoolDefault);
            if (status.ok()) {
                Session s(std::move(h), name_, driverType_, services_);
                status = s.query(sql, params, out);
            }
            afterAttempt(status);
            if (status.ok()) {
                if (caching) services_->queryCache.put(name_, key, out);
                return status;
            }
            if (!status.retryable || attempt == attempts) return status;
            waitRetry(retryDelay(attempt));
        }
        return status;
    }

    common::Status DataSource::queryAll(const std::string &sql,
                                        std::vector<common::ResultSet> &out) const {
        return queryAll(sql, common::Params{}, out);
    }

    common::Status DataSource::queryAll(const std::string &sql, const common::Params &params,
                                        std::vector<common::ResultSet> &out) const {
        out.clear();
        if (const auto g = preGate(sql, common::OperationType::Query); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Query, ctx);
        common::Status status;
        const int attempts = std::max(1, retry_.max_attempts);
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
            if (attempt > 1) out.clear();
            std::unique_ptr<ConnectionPool::Handle> h;
            status = borrowSession(h, kUsePoolDefault);
            if (status.ok()) {
                Session s(std::move(h), name_, driverType_, services_);
                status = s.queryAll(sql, params, out);
            }
            afterAttempt(status);
            if (status.ok()) return status;
            if (!status.retryable || attempt == attempts) return status;
            waitRetry(retryDelay(attempt));
        }
        return status;
    }

    common::Status DataSource::call(const std::string &sql, const common::CallParams &params,
                                    common::CallOutput &out) const {
        out.clear();
        if (const auto g = preGate(sql, common::OperationType::Execute); !g.ok()) return g;
        if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
        std::unique_ptr<ConnectionPool::Handle> h;
        auto status = borrowSession(h, kUsePoolDefault);
        if (status.ok()) {
            Session session(std::move(h), name_, driverType_, services_);
            status = session.call(sql, params, out);
        }
        afterAttempt(status);
        return status;
    }

    common::Status DataSource::execute(const std::string &sql, std::int64_t &affected) const {
        if (const auto g = preGate(sql, common::OperationType::Execute); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Execute,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            return executeUngated(sql, affected);
        });
    }

    common::Status DataSource::executeUngated(const std::string &sql,
                                              std::int64_t &affected) const {
        if (primary_) {
            std::function<common::Status()> buffered;
            if (writeBuffer_ && writeBuffer_->enabled()) {
                buffered = [primary = primary_, bufferedSql = sql] {
                    std::int64_t ignored = 0;
                    return primary->executeUngated(bufferedSql, ignored);
                };
            }
            return dispatchWrite(
                [&sql, &affected](const std::shared_ptr<DataSource> &target) {
                    affected = 0;
                    return target->executeUngated(sql, affected);
                },
                buffered);
        }
        common::Status status;
        const int attempts = resolveWriteAttempts(retry_);
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
            affected = 0;
            std::unique_ptr<ConnectionPool::Handle> h;
            status = borrowSession(h, kUsePoolDefault);
            if (status.ok()) {
                Session s(std::move(h), name_, driverType_, services_);
                status = s.execute(sql, affected);
            }
            afterAttempt(status);
            if (status.ok()) {
                markWrite();
                return status;
            }
            if (!status.retryable || attempt == attempts) return status;
            waitRetry(retryDelay(attempt));
        }
        return status;
    }

    common::Status DataSource::execute(const std::string &sql, const common::Params &params,
                                       std::int64_t &affected) const {
        if (const auto g = preGate(sql, common::OperationType::Execute); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Execute,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            return executeUngated(sql, params, affected);
        });
    }

    common::Status DataSource::executeUngated(const std::string &sql,
                                              const common::Params &params,
                                              std::int64_t &affected) const {
        if (primary_) {
            std::function<common::Status()> buffered;
            if (writeBuffer_ && writeBuffer_->enabled()) {
                buffered = [primary = primary_, bufferedSql = sql, bufferedParams = params] {
                    std::int64_t ignored = 0;
                    return primary->executeUngated(bufferedSql, bufferedParams, ignored);
                };
            }
            return dispatchWrite(
                [&sql, &params, &affected](const std::shared_ptr<DataSource> &target) {
                    affected = 0;
                    return target->executeUngated(sql, params, affected);
                },
                buffered);
        }
        common::Status status;
        const int attempts = resolveWriteAttempts(retry_);
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
            affected = 0;
            std::unique_ptr<ConnectionPool::Handle> h;
            status = borrowSession(h, kUsePoolDefault);
            if (status.ok()) {
                Session s(std::move(h), name_, driverType_, services_);
                status = s.execute(sql, params, affected);
            }
            afterAttempt(status);
            if (status.ok()) {
                markWrite();
                return status;
            }
            if (!status.retryable || attempt == attempts) return status;
            waitRetry(retryDelay(attempt));
        }
        return status;
    }

    common::Status DataSource::execute(const std::string &sql, std::int64_t &affected,
                                       common::GeneratedKeys &out) const {
        if (const auto g = preGate(sql, common::OperationType::Execute); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Execute,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            return executeUngated(sql, affected, out);
        });
    }

    common::Status DataSource::executeUngated(const std::string &sql, std::int64_t &affected,
                                              common::GeneratedKeys &out) const {
        if (primary_) {
            return dispatchWrite(
                [&sql, &affected, &out](const std::shared_ptr<DataSource> &target) {
                    affected = 0;
                    out.clear();
                    return target->executeUngated(sql, affected, out);
                },
                {});
        }
        common::Status status;
        const int attempts = resolveWriteAttempts(retry_);
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
            affected = 0;
            out.clear();
            std::unique_ptr<ConnectionPool::Handle> h;
            status = borrowSession(h, kUsePoolDefault);
            if (status.ok()) {
                Session s(std::move(h), name_, driverType_, services_);
                status = s.execute(sql, affected, out);
            }
            afterAttempt(status);
            if (status.ok()) {
                markWrite();
                return status;
            }
            if (!status.retryable || attempt == attempts) return status;
            waitRetry(retryDelay(attempt));
        }
        return status;
    }

    common::Status DataSource::execute(const std::string &sql, const common::Params &params,
                                       std::int64_t &affected,
                                       common::GeneratedKeys &out) const {
        if (const auto g = preGate(sql, common::OperationType::Execute); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Execute,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            return executeUngated(sql, params, affected, out);
        });
    }

    common::Status DataSource::executeUngated(const std::string &sql,
                                              const common::Params &params,
                                              std::int64_t &affected,
                                              common::GeneratedKeys &out) const {
        if (primary_) {
            return dispatchWrite(
                [&sql, &params, &affected, &out](const std::shared_ptr<DataSource> &target) {
                    affected = 0;
                    out.clear();
                    return target->executeUngated(sql, params, affected, out);
                },
                {});
        }
        common::Status status;
        const int attempts = resolveWriteAttempts(retry_);
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
            affected = 0;
            out.clear();
            std::unique_ptr<ConnectionPool::Handle> h;
            status = borrowSession(h, kUsePoolDefault);
            if (status.ok()) {
                Session s(std::move(h), name_, driverType_, services_);
                status = s.execute(sql, params, affected, out);
            }
            afterAttempt(status);
            if (status.ok()) {
                markWrite();
                return status;
            }
            if (!status.retryable || attempt == attempts) return status;
            waitRetry(retryDelay(attempt));
        }
        return status;
    }

    common::Status DataSource::query(const std::string &sql, const common::StreamParams &params,
                                     common::ResultSet &out) const {
        if (const auto g = preGate(sql, common::OperationType::Query); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Query, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Query,
            nullptr, &out, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, &out, nullptr, [&] {
            return queryUngated(sql, params, out);
        });
    }

    common::Status DataSource::queryUngated(const std::string &sql,
                                            const common::StreamParams &params,
                                            common::ResultSet &out) const {
        if (primary_) {
            const auto target = readTarget();
            auto status = target->queryUngated(sql, params, out);
            if (target != primary_ && fallbackToPrimary_ &&
                (status.retryable || status.connectionBroken ||
                 status.code == common::ErrorCode::CircuitOpen)) {
                out.clear();
                status = primary_->queryUngated(sql, params, out);
            }
            return status;
        }
        if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
        std::unique_ptr<ConnectionPool::Handle> h;
        auto status = borrowSession(h, kUsePoolDefault);
        if (status.ok()) {
            Session s(std::move(h), name_, driverType_, services_);
            status = s.query(sql, params, out);
        }
        afterAttempt(status);
        return status;
    }

    common::Status DataSource::execute(const std::string &sql, const common::StreamParams &params,
                                       std::int64_t &affected,
                                       common::GeneratedKeys &out) const {
        if (const auto g = preGate(sql, common::OperationType::Execute); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Execute, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Execute,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, &affected, [&] {
            return executeUngated(sql, params, affected, out);
        });
    }

    common::Status DataSource::executeUngated(const std::string &sql,
                                              const common::StreamParams &params,
                                              std::int64_t &affected,
                                              common::GeneratedKeys &out) const {
        if (primary_) {
            return dispatchWrite(
                [&sql, &params, &affected, &out](const std::shared_ptr<DataSource> &target) {
                    affected = 0;
                    out.clear();
                    return target->executeUngated(sql, params, affected, out);
                },
                {});
        }
        if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
        affected = 0;
        out.clear();
        std::unique_ptr<ConnectionPool::Handle> h;
        auto status = borrowSession(h, kUsePoolDefault);
        if (status.ok()) {
            Session s(std::move(h), name_, driverType_, services_);
            status = s.execute(sql, params, affected, out);
        }
        afterAttempt(status);
        if (status.ok()) markWrite();
        return status;
    }

    common::Status DataSource::executeBatch(const std::string &sql,
                                            const common::StreamParamBatch &batch,
                                            common::BatchResult &out) const {
        if (const auto g = preGate(sql, common::OperationType::Batch); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Batch, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Batch,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            return executeBatchUngated(sql, batch, out);
        });
    }

    common::Status DataSource::executeBatchUngated(const std::string &sql,
                                                   const common::StreamParamBatch &batch,
                                                   common::BatchResult &out) const {
        if (primary_) {
            return dispatchWrite(
                [&sql, &batch, &out](const std::shared_ptr<DataSource> &target) {
                    out.clear();
                    return target->executeBatchUngated(sql, batch, out);
                },
                {});
        }
        if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
        std::unique_ptr<ConnectionPool::Handle> h;
        auto status = borrowSession(h, kUsePoolDefault);
        if (status.ok()) {
            Session s(std::move(h), name_, driverType_, services_);
            status = s.executeBatch(sql, batch, out);
        }
        afterAttempt(status);
        if (status.ok()) markWrite();
        return status;
    }

    common::Status DataSource::queryEach(const std::string &sql,
                                         const common::Params &params,
                                         const common::RowCallback &callback,
                                         std::uint64_t &rows) const {
        if (const auto g = preGate(sql, common::OperationType::Stream); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Stream, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Stream,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            return queryEachUngated(sql, params, callback, rows);
        });
    }

    common::Status DataSource::queryEachUngated(const std::string &sql,
                                                const common::Params &params,
                                                const common::RowCallback &callback,
                                                std::uint64_t &rows) const {
        if (primary_) {
            const auto target = readTarget();
            auto status = target->queryEachUngated(sql, params, callback, rows);
            if (rows == 0 && target != primary_ && fallbackToPrimary_ &&
                (status.retryable || status.connectionBroken ||
                 status.code == common::ErrorCode::CircuitOpen))
                status = primary_->queryEachUngated(sql, params, callback, rows);
            return status;
        }
        if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
        std::unique_ptr<ConnectionPool::Handle> h;
        auto status = borrowSession(h, kUsePoolDefault);
        if (status.ok()) {
            Session session(std::move(h), name_, driverType_, services_);
            status = session.queryEach(sql, params, callback, rows);
        }
        afterAttempt(status);
        return status;
    }

    common::Status DataSource::executeBatch(const std::string &sql,
                                            const common::ParamBatch &batch,
                                            common::BatchResult &out) const {
        if (const auto g = preGate(sql, common::OperationType::Batch); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Batch, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Batch,
            nullptr, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            return executeBatchUngated(sql, batch, out);
        });
    }

    common::Status DataSource::openCursor(const std::string &sql, const common::Params &params,
                                          const CursorOptions &opts,
                                          std::unique_ptr<Cursor> &out) const {
        if (!cursorEnabled_)
            return common::Status::error(common::ErrorCode::NotSupported,
                                         "cursors are disabled for this datasource");
        if (opts.scrollable && !cursorScrollable_)
            return common::Status::error(common::ErrorCode::NotSupported,
                                         "scrollable cursors are disabled for this datasource");
        CursorOptions effective = opts;
        if (effective.batch_size == 256 && defaultBatchSize_ != 256)
            effective.batch_size = defaultBatchSize_;
        if (const auto g = preGate(sql, common::OperationType::Select); !g.ok()) return g;
        common::SqlContext ctx = common::ContextScope::current();
        detail::runOnRoute(services_->interceptors, name_, sql, common::OperationType::Select, ctx);
        ExecutionView view{
            name_, sql, common::OperationType::Select,
            &params, nullptr, 0, std::chrono::microseconds{0},
            common::Status::OK(), false, 0, ctx
        };
        return runWithInterceptors(services_->interceptors, view, nullptr, nullptr, [&] {
            return openCursorUngated(sql, params, effective, out);
        });
    }

    common::Status DataSource::openCursorUngated(const std::string &sql, const common::Params &params,
                                                 const CursorOptions &opts,
                                                 std::unique_ptr<Cursor> &out) const {
        if (primary_) {
            const auto target = readTarget();
            auto status = target->openCursorUngated(sql, params, opts, out);
            if (target != primary_ && fallbackToPrimary_ &&
                (status.retryable || status.connectionBroken ||
                 status.code == common::ErrorCode::CircuitOpen)) {
                out.reset();
                status = primary_->openCursorUngated(sql, params, opts, out);
            }
            return status;
        }
        std::shared_ptr<void> cursorLease;
        if (!cursorBudgetAcquire(cursorLease)) {
            return common::Status::error(common::ErrorCode::CursorLimit,
                                         "datasource '" + name_ + "': cursor limit reached");
        }
        common::Status status;
        const int attempts = std::max(1, retry_.max_attempts);
        for (int attempt = 1; attempt <= attempts; ++attempt) {
            if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
            std::unique_ptr<ConnectionPool::Handle> h;
            status = borrowSession(h, kUsePoolDefault);
            if (status.ok()) {
                std::unique_ptr<ICursor> impl;
                status = (*h)->openCursor(sql, params, opts, impl);
                if (status.ok() && impl) {
                    auto rowContext = common::ContextScope::current();
                    Cursor::RowTransform transform = [dataSource = name_, sql, params, rowContext,
                                services = services_]
                    (common::Row &row) mutable {
                        ExecutionView rowView{
                            dataSource, sql, common::OperationType::Select,
                            &params, nullptr, 0,
                            std::chrono::microseconds{0},
                            common::Status::OK(), false, 0, rowContext
                        };
                        detail::runOnRow(services->interceptors, rowView, row);
                    };
                    out = std::make_unique<Cursor>(std::move(h), std::move(impl),
                                                   Session::AuditContext{true, readOnly_},
                                                   Cursor::Binding::OwnsHandle,
                                                   std::move(cursorLease), std::move(transform));
                    return status;
                }
            }
            afterAttempt(status);
            if (status.ok()) return status;
            if (!status.retryable || attempt == attempts) return status;
            waitRetry(retryDelay(attempt));
        }
        return status;
    }

    bool DataSource::cursorBudgetAcquire(std::shared_ptr<void> &lease) const {
        lease.reset();
        const auto state = cursorBudget_;
        const int limit = state->limit.load();
        if (limit <= 0) return true;
        int open = state->open.load();
        while (open < limit) {
            if (state->open.compare_exchange_weak(open, open + 1)) {
                lease = std::shared_ptr<void>(state.get(), [state](void *) {
                    state->open.fetch_sub(1);
                });
                return true;
            }
        }
        return false;
    }

    common::Status DataSource::executeBatchUngated(const std::string &sql,
                                                   const common::ParamBatch &batch,
                                                   common::BatchResult &out) const {
        if (primary_) {
            std::function<common::Status()> buffered;
            if (writeBuffer_ && writeBuffer_->enabled()) {
                buffered = [primary = primary_, bufferedSql = sql, bufferedBatch = batch] {
                    common::BatchResult ignored;
                    return primary->executeBatchUngated(bufferedSql, bufferedBatch, ignored);
                };
            }
            return dispatchWrite(
                [&sql, &batch, &out](const std::shared_ptr<DataSource> &target) {
                    out.clear();
                    return target->executeBatchUngated(sql, batch, out);
                },
                buffered);
        }
        if (const auto gate = beforeAttempt(); !gate.ok()) return gate;
        std::unique_ptr<ConnectionPool::Handle> h;
        auto status = borrowSession(h, kUsePoolDefault);
        if (status.ok()) {
            Session session(std::move(h), name_, driverType_, services_);
            status = session.executeBatch(sql, batch, out);
        }
        afterAttempt(status);
        if (status.ok()) markWrite();
        return status;
    }

    bool DataSource::poolStats(ConnectionPool::Stats &out) const {
        out = {};
        if (!primary_) {
            const auto pool = pool_.lock();
            if (!pool) return false;
            out = pool->stats();
            return true;
        }
        std::unordered_set<const DataSource *> seen;
        bool any = false;
        auto add = [&](const std::shared_ptr<DataSource> &source) {
            if (!source || !seen.insert(source.get()).second) return;
            ConnectionPool::Stats part;
            if (!source->poolStats(part)) return;
            any = true;
            out.minConnections += part.minConnections;
            out.maxConnections += part.maxConnections;
            out.idle += part.idle;
            out.total += part.total;
            out.borrowed += part.borrowed;
            out.waiting += part.waiting;
            out.connectionsCreated += part.connectionsCreated;
            out.connectionsClosed += part.connectionsClosed;
            out.borrowTimeouts += part.borrowTimeouts;
            out.validationFailures += part.validationFailures;
            out.leakWarnings += part.leakWarnings;
            out.maxBorrowed += part.maxBorrowed;
            out.maxWaiting += part.maxWaiting;
            out.borrowRequests += part.borrowRequests;
            out.borrowSuccesses += part.borrowSuccesses;
            out.connectionCreateFailures += part.connectionCreateFailures;
            out.invalidatedConnections += part.invalidatedConnections;
            out.idleEvictions += part.idleEvictions;
            out.lifetimeEvictions += part.lifetimeEvictions;
            out.totalBorrowWait += part.totalBorrowWait;
            out.maxBorrowWait = std::max(out.maxBorrowWait, part.maxBorrowWait);
        };
        add(primary_);
        for (const auto &replica: replicas_) add(replica);
        return any;
    }

    common::Status DataSource::withSession(const SessionFn &fn) const {
        return withSession(fn, kUsePoolDefault);
    }

    common::Status DataSource::withSession(const SessionFn &fn,
                                           const std::chrono::milliseconds borrowTimeout) const {
        if (const auto g = gateSession(); !g.ok()) return g;
        if (primary_) {
            bool wrote = false;
            const auto status = primary_->withSessionInternal(fn, borrowTimeout, &wrote, readOnly_);
            if (wrote) markWrite();
            return status;
        }
        return withSessionInternal(fn, borrowTimeout, nullptr, readOnly_);
    }

    common::Status DataSource::withSessionInternal(const SessionFn &fn,
                                                   const std::chrono::milliseconds borrowTimeout,
                                                   bool *wroteOut,
                                                   const bool enforceReadOnly) const {
        if (wroteOut) *wroteOut = false;
        if (primary_)
            return primary_->withSessionInternal(fn, borrowTimeout, wroteOut,
                                                 enforceReadOnly || readOnly_);

        if (const auto gate = beforeAttempt(); !gate.ok()) return gate;

        std::unique_ptr<ConnectionPool::Handle> h;
        auto status = borrowSession(h, borrowTimeout);
        if (!status.ok()) {
            afterAttempt(status);
            return status;
        }
        Session s(std::move(h), name_, Session::AuditContext{true, enforceReadOnly}, driverType_, services_);
        status = runGuarded(s, fn);
        afterAttempt(status);
        if (s.didWrite()) markWrite();
        if (wroteOut) *wroteOut = s.didWrite();
        return status;
    }

    common::Status DataSource::transaction(const SessionFn &fn) const {
        if (const auto g = gateSession(); !g.ok()) return g;
        return transactionInternal(common::TransactionOptions{}, fn,
                                   kUsePoolDefault, readOnly_);
    }

    common::Status DataSource::transaction(const SessionFn &fn,
                                           const std::chrono::milliseconds borrowTimeout) const {
        if (const auto g = gateSession(); !g.ok()) return g;
        return transactionInternal(common::TransactionOptions{}, fn, borrowTimeout, readOnly_);
    }

    common::Status DataSource::transaction(const common::TransactionOptions &options,
                                           const SessionFn &fn) const {
        if (const auto g = gateSession(); !g.ok()) return g;
        return transactionInternal(options, fn, kUsePoolDefault, readOnly_);
    }

    common::Status DataSource::transaction(const common::TransactionOptions &options,
                                           const SessionFn &fn,
                                           const std::chrono::milliseconds borrowTimeout) const {
        if (const auto g = gateSession(); !g.ok()) return g;
        return transactionInternal(options, fn, borrowTimeout, readOnly_);
    }

    common::Status DataSource::transactionInternal(const common::TransactionOptions &options,
                                                   const SessionFn &fn,
                                                   const std::chrono::milliseconds borrowTimeout,
                                                   const bool enforceReadOnly) const {
        if (primary_) {
            const auto status = primary_->transactionInternal(
                options, fn, borrowTimeout, enforceReadOnly || readOnly_);
            if (status.ok() && !options.readOnly) markWrite();
            return status;
        }

        if (const auto gate = beforeAttempt(); !gate.ok()) return gate;

        std::unique_ptr<ConnectionPool::Handle> h;
        if (const auto st = borrowSession(h, borrowTimeout); !st.ok()) {
            afterAttempt(st);
            return st;
        }

        return transactionWithHandle(std::move(h), options, fn, enforceReadOnly);
    }

    common::Status DataSource::transactionWithHandle(
        std::unique_ptr<ConnectionPool::Handle> h,
        const common::TransactionOptions &options,
        const SessionFn &fn, const bool enforceReadOnly) const {
        if (!h) {
            auto status = common::Status::error(
                common::ErrorCode::PoolClosed,
                "datasource '" + name_ + "' has no transaction connection");
            afterAttempt(status);
            return status;
        }

        Session s(std::move(h), name_,
                  Session::AuditContext{true, enforceReadOnly || options.readOnly}, driverType_, services_);
        if (const auto st = s.begin(options); !st.ok()) {
            afterAttempt(st);
            return st;
        }

        std::mutex deadlineMutex;
        std::condition_variable deadlineCv;
        bool finished = false;
        std::atomic<bool> timedOut{false};
        std::atomic<bool> cancelDelivered{false};
        std::thread watcher;
        const bool hasDeadline = options.timeout > std::chrono::milliseconds(0);
        const auto deadline = hasDeadline
                                  ? std::chrono::steady_clock::now() + options.timeout
                                  : std::chrono::steady_clock::time_point::max();
        if (hasDeadline) {
            watcher = std::thread([&] {
                std::unique_lock<std::mutex> lock(deadlineMutex);
                if (!deadlineCv.wait_until(lock, deadline, [&] { return finished; })) {
                    timedOut.store(true);
                    lock.unlock();
                    try {
                        cancelDelivered.store(s.cancel().ok());
                    } catch (...) {
                        cancelDelivered.store(false);
                    }
                }
            });
        }

        auto operationStatus = runGuarded(s, fn);
        if (hasDeadline && std::chrono::steady_clock::now() >= deadline)
            timedOut.store(true);
        {
            std::lock_guard<std::mutex> lock(deadlineMutex);
            finished = true;
        }
        deadlineCv.notify_one();
        if (watcher.joinable()) watcher.join();

        if (timedOut.load()) {
            operationStatus = common::Status::error(
                common::ErrorCode::QueryTimeout,
                "transaction timed out after " + std::to_string(options.timeout.count()) + "ms"
                + (cancelDelivered.load()
                       ? ""
                       : " (driver could not cancel the running statement; "
                       "the callback had to run to completion)"));
            operationStatus.retryable = true;
        }

        afterAttempt(operationStatus);

        if (!operationStatus.ok()) {
            if (const auto rb = s.rollback(); !rb.ok()) {
                SQLCONDUIT_LOG_WARN("datasource [" + name_ + "] rollback failed: " + rb.message);
                if (s.didWrite()) markWrite();
            }
            return operationStatus;
        }

        if (s.inTransaction()) {
            if (const auto cm = s.commit(); !cm.ok()) {
                afterAttempt(cm);
                if (s.didWrite()) markWrite();
                return cm;
            }
        }
        if (s.didWrite()) markWrite();
        return common::Status::OK();
    }

    common::DataSourceDiagnostics DataSource::diagnostics() const {
        common::DataSourceDiagnostics out;
        out.name = name_;
        out.driver = driverType_;
        out.group = static_cast<bool>(primary_);
        out.readOnly = readOnly_;
        if (primary_) out.primary = primary_->name();
        std::unordered_set<std::string> seen;
        for (const auto &r : replicas_)
            if (r && seen.insert(r->name()).second) out.replicas.push_back(r->name());
        for (const auto &p : failoverPrimaries_)
            if (p) out.failoverPrimaries.push_back(p->name());
        out.shadow = shadowName_;
        out.maxAttempts = retry_.max_attempts;
        out.consecutiveFailures = consecutiveFailures_.load(std::memory_order_relaxed);
        out.lastError = lastError_.load(std::memory_order_relaxed);
        out.lastCancellationError = lastCancellationError_.load(std::memory_order_relaxed);
        if (halfOpenInFlight_.load(std::memory_order_acquire)) out.circuitState = "half_open";
        else if (isCircuitOpen()) out.circuitState = "open";
        else if (circuitBreaker_.failure_threshold > 0 &&
                 circuitOpenUntil_.load(std::memory_order_acquire) != std::chrono::steady_clock::time_point{})
            out.circuitState = "half_open";
        out.bufferedWrites = writeBuffer_ ? writeBuffer_->pending() : 0;
        (void) poolStats(out.pool);
        if (const auto pool = pool_.lock()) out.capabilities = pool->capabilities();
        return out;
    }

}
