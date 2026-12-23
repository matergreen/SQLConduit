#include "sqlconduit/client.h"
#include "sqlconduit/sql_builder.h"

#include "sqlconduit/async/executor.h"
#include "async/async_engine.h"
#include "common/operation_state.h"
#include "sqlconduit/common/context.h"
#include "sqlconduit/config/config_loader.h"
#include "sqlconduit/version.h"
#include "sqlconduit/core/runtime_services.h"

#include <atomic>
#include <algorithm>
#include <exception>
#include <mutex>
#include <utility>

namespace sqlconduit {
    namespace {
        common::Status notInitialized() {
            return common::Status::error(common::ErrorCode::NotInitialized,
                                         "client is not initialized");
        }

        common::Status clientClosed() {
            return common::Status::error(common::ErrorCode::ClientClosed,
                                         "client is closed");
        }

        common::Status dataSourceNotFound(const std::string &name) {
            return common::Status::error(
                common::ErrorCode::ConfigError,
                name.empty() ? "no default datasource" : "datasource not found: " + name);
        }

        common::Status validateAsyncConfig(const config::AsyncConfig &config) {
            if (config.threads < 0 || config.queue_size < 1 ||
                config.statement_timeout_ms < 0) {
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "invalid async configuration");
            }
            return common::Status::OK();
        }
    }

    class Client::Impl {
    public:
        enum class State { Empty, Running, Closed };

        common::Status requireRunning() const {
            const auto current = state.load(std::memory_order_acquire);
            if (current == State::Running) return common::Status::OK();
            return current == State::Closed ? clientClosed() : notInitialized();
        }

        common::Status resolve(const std::string &requested,
                               std::shared_ptr<core::DataSource> &out) const {
            if (const auto st = requireRunning(); !st.ok()) return st;
            const auto &contextual = common::ContextScope::current().targetDataSource;
            const std::string &name = contextual.empty() ? requested : contextual;
            out = name.empty() ? manager.getDefault() : manager.getDataSource(name);
            return out ? common::Status::OK() : dataSourceNotFound(name);
        }

        Impl() : services(std::make_shared<core::detail::RuntimeServices>()), manager(services) {
        }

        void configureAsync(const config::AsyncConfig &config) {
            asyncTimeoutMs.store(config.statement_timeout_ms, std::memory_order_release);
            std::shared_ptr<async::IExecutor> retired;
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                if (!config.enabled) {
                    retired = std::move(asyncExecutor);
                } else if (!asyncExecutor) {
                    asyncExecutor = async::makeThreadPoolExecutor(
                        config.threads, static_cast<std::size_t>(config.queue_size));
                }
            }
            if (retired) retired->shutdown(std::chrono::milliseconds(0));
        }

        void stopAsync(const std::chrono::milliseconds grace) noexcept {
            std::shared_ptr<async::IExecutor> executor;
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                executor = std::move(asyncExecutor);
            }
            if (executor) {
                try { executor->shutdown(grace); } catch (...) {
                }
            }
        }

        template<typename Result, typename Fn>
        std::future<Result> submitAsync(const std::string &requested, Fn fn,
                                        const bool lateTimeoutIsError,
                                        std::function<void(Result)> completion = {},
                                        std::shared_ptr<core::DataSource> pinned = {}) const {
            auto promise = std::make_shared<std::promise<Result> >();
            auto future = promise->get_future();
            auto finish = common::detail::controlledCompletion<Result>([promise, completion](Result result) mutable {
                if (completion) completion(std::move(result));
                else promise->set_value(std::move(result));
            });

            auto source = std::move(pinned);
            if (auto status = source ? common::Status{} : resolve(requested, source); !status.ok()) {
                Result result;
                result.status = std::move(status);
                result.mode = async::ExecutionMode::CompatibilityFallback;
                finish(std::move(result));
                return future;
            }

            std::shared_ptr<async::IExecutor> executor;
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                executor = asyncExecutor;
            }
            if (!executor) {
                Result result;
                result.status = common::Status::error(
                    common::ErrorCode::ConfigError,
                    "async execution is disabled for this client");
                result.mode = async::ExecutionMode::CompatibilityFallback;
                finish(std::move(result));
                return future;
            }

            const auto& context = common::ContextScope::current();
            if (context.operation && !context.operation->fallbackAllowed()) {
                Result result;
                result.status = common::Status::error(common::ErrorCode::NotSupported, "operation requires native async execution");
                result.mode = async::ExecutionMode::CompatibilityFallback;
                finish(std::move(result)); return future;
            }
            const auto timeoutMs = asyncTimeoutMs.load(std::memory_order_acquire);
            const auto enqueuedAt = std::chrono::steady_clock::now();
            auto task = [finish, executor, source = std::move(source), context,
                        runtime = services, enqueuedAt,
                        timeoutMs, lateTimeoutIsError, fn = std::move(fn)]() mutable {
                Result result;
                result.mode = async::ExecutionMode::CompatibilityFallback;
                executor->recordFallbackOperation();
                const auto started = std::chrono::steady_clock::now();
                runtime->phase(common::ExecutionPhase::Queue, context,
                    std::chrono::duration_cast<std::chrono::microseconds>(started - enqueuedAt));
                runtime->phase(common::ExecutionPhase::Fallback, context, {}, common::ErrorCode::Ok,
                               common::FallbackReason::CompositeOperation);
                try {
                    const common::ContextScope scope(context);
                    fn(*source, result);
                } catch (const std::exception &e) {
                    result.status = common::Status::error(
                        common::ErrorCode::Unknown,
                        std::string("client async operation threw: ") + e.what());
                } catch (...) {
                    result.status = common::Status::error(
                        common::ErrorCode::Unknown,
                        "client async operation threw an unknown exception");
                }
                if (timeoutMs > 0 && lateTimeoutIsError &&
                    std::chrono::steady_clock::now() - started >=
                    std::chrono::milliseconds(timeoutMs)) {
                    result.status = common::Status::error(
                        common::ErrorCode::QueryTimeout,
                        "operation exceeded client async statement timeout; "
                        "driver cancellation is not available in the future API");
                    result.status.retryable = true;
                    executor->recordTimedOutOperation();
                }
                finish(std::move(result));
            };

            if (!executor->tryPost(std::move(task))) {
                services->phase(common::ExecutionPhase::Rejected, context, {}, common::ErrorCode::Overloaded);
                Result result;
                result.status = common::Status::error(
                    common::ErrorCode::Overloaded,
                    "client async executor queue is full or stopped");
                result.status.retryable = true;
                result.mode = async::ExecutionMode::CompatibilityFallback;
                finish(std::move(result));
            }
            return future;
        }

        std::future<async::QueryResult> submitQueryAsync(
            const std::string &requested, std::string sql, common::Params params,
            std::function<void(async::QueryResult)> completion = {},
            std::shared_ptr<core::DataSource> pinned = {}) const {
            auto promise = std::make_shared<std::promise<async::QueryResult>>();
            auto future = promise->get_future();
            auto finish = common::detail::controlledCompletion<async::QueryResult>([promise, completion](async::QueryResult result) mutable {
                if (completion) completion(std::move(result));
                else promise->set_value(std::move(result));
            });
            auto source = std::move(pinned);
            if (auto status = source ? common::Status{} : resolve(requested, source); !status.ok()) {
                async::QueryResult result;
                result.status = std::move(status);
                result.mode = async::ExecutionMode::CompatibilityFallback;
                finish(std::move(result));
                return future;
            }

            std::shared_ptr<async::IExecutor> executor;
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                executor = asyncExecutor;
            }
            if (!executor) {
                async::QueryResult result;
                result.status = common::Status::error(
                    common::ErrorCode::ConfigError,
                    "async execution is disabled for this client");
                result.mode = async::ExecutionMode::CompatibilityFallback;
                finish(std::move(result));
                return future;
            }

            core::AsyncIo io;
            io.post = [executor](std::function<void()> task) {
                return executor->tryPost(std::move(task));
            };
            io.deliver = [executor](std::function<void()> task) {
                return executor->tryPostContinuation(std::move(task));
            };
            io.postAfter = [executor](std::function<void()> task,
                                      const std::chrono::milliseconds delay) {
                executor->postAfter(std::move(task), delay);
            };
            const auto context = common::ContextScope::current();
            const auto timeoutMs = asyncTimeoutMs.load(std::memory_order_acquire);
            const auto started = std::chrono::steady_clock::now();
            const bool accepted = async::detail::AsyncEngine::query(
                source, sql, params, context,
                timeoutMs > 0 ? std::chrono::milliseconds(timeoutMs)
                              : std::chrono::milliseconds(-1),
                io,
                [finish, executor, timeoutMs, started](async::QueryResult result) mutable {
                    if (result.mode == async::ExecutionMode::Native)
                        executor->recordNativeOperation();
                    else
                        executor->recordFallbackOperation();
                    if (timeoutMs > 0 &&
                        std::chrono::steady_clock::now() - started >=
                            std::chrono::milliseconds(timeoutMs)) {
                        result.status = common::Status::error(
                            common::ErrorCode::QueryTimeout,
                            "operation exceeded client async statement timeout");
                        result.status.retryable = true;
                        executor->recordTimedOutOperation();
                    }
                    finish(std::move(result));
                });
            if (accepted) return future;

            return submitAsync<async::QueryResult>(
                requested,
                [sql = std::move(sql), params = std::move(params)](
                    core::DataSource &dataSource, async::QueryResult &result) {
                    result.status = params.empty()
                                        ? dataSource.query(sql, result.rows)
                                        : dataSource.query(sql, params, result.rows);
                }, true, std::move(completion), source);
        }

        std::future<async::ExecResult> submitExecuteAsync(
            const std::string &requested, std::string sql, common::Params params) const {
            auto promise = std::make_shared<std::promise<async::ExecResult>>();
            auto future = promise->get_future();
            auto finish = common::detail::controlledCompletion<async::ExecResult>([promise](async::ExecResult result) {
                promise->set_value(std::move(result));
            });
            std::shared_ptr<core::DataSource> source;
            if (auto status = resolve(requested, source); !status.ok()) {
                async::ExecResult result;
                result.status = std::move(status);
                result.mode = async::ExecutionMode::CompatibilityFallback;
                finish(std::move(result));
                return future;
            }
            std::shared_ptr<async::IExecutor> executor;
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                executor = asyncExecutor;
            }
            if (!executor) {
                async::ExecResult result;
                result.status = common::Status::error(
                    common::ErrorCode::ConfigError,
                    "async execution is disabled for this client");
                result.mode = async::ExecutionMode::CompatibilityFallback;
                finish(std::move(result));
                return future;
            }

            core::AsyncIo io;
            io.post = [executor](std::function<void()> task) {
                return executor->tryPost(std::move(task));
            };
            io.deliver = [executor](std::function<void()> task) {
                return executor->tryPostContinuation(std::move(task));
            };
            io.postAfter = [executor](std::function<void()> task,
                                      const std::chrono::milliseconds delay) {
                executor->postAfter(std::move(task), delay);
            };
            const auto context = common::ContextScope::current();
            const auto timeoutMs = asyncTimeoutMs.load(std::memory_order_acquire);
            const bool accepted = async::detail::AsyncEngine::execute(
                source, sql, params, context,
                timeoutMs > 0 ? std::chrono::milliseconds(timeoutMs)
                              : std::chrono::milliseconds(-1),
                io,
                [finish, executor](async::ExecResult result) mutable {
                    if (result.mode == async::ExecutionMode::Native)
                        executor->recordNativeOperation();
                    else
                        executor->recordFallbackOperation();
                    finish(std::move(result));
                });
            if (accepted) return future;

            return submitAsync<async::ExecResult>(
                requested,
                [sql = std::move(sql), params = std::move(params)](
                    core::DataSource &dataSource, async::ExecResult &result) {
                    result.status = params.empty()
                                        ? dataSource.execute(sql, result.affected)
                                        : dataSource.execute(sql, params, result.affected);
                }, false);
        }

        template<typename Result, typename SessionFn, typename FallbackFn>
        std::future<Result> submitSessionAsync(
            const std::string &requested, std::string sql,
            const common::OperationType type, const bool write,
            SessionFn sessionFn, FallbackFn fallbackFn,
            const bool lateTimeoutIsError) const {
            std::shared_ptr<core::DataSource> source;
            if (auto status = resolve(requested, source); !status.ok()) {
                std::promise<Result> promise;
                auto future = promise.get_future();
                Result result;
                result.status = std::move(status);
                result.mode = async::ExecutionMode::CompatibilityFallback;
                promise.set_value(std::move(result));
                return future;
            }
            std::shared_ptr<async::IExecutor> executor;
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                executor = asyncExecutor;
            }
            if (!executor) {
                std::promise<Result> promise;
                auto future = promise.get_future();
                Result result;
                result.status = common::Status::error(
                    common::ErrorCode::ConfigError,
                    "async execution is disabled for this client");
                result.mode = async::ExecutionMode::CompatibilityFallback;
                promise.set_value(std::move(result));
                return future;
            }

            auto promise = std::make_shared<std::promise<Result> >();
            auto future = promise->get_future();
            auto result = std::make_shared<Result>();
            result->mode = async::ExecutionMode::CompatibilityFallback;
            core::AsyncIo io;
            io.post = [executor](std::function<void()> task) {
                return executor->tryPost(std::move(task));
            };
            io.deliver = [executor](std::function<void()> task) {
                return executor->tryPostContinuation(std::move(task));
            };
            io.postAfter = [executor](std::function<void()> task,
                                      const std::chrono::milliseconds delay) {
                executor->postAfter(std::move(task), delay);
            };
            const auto timeoutMs = asyncTimeoutMs.load(std::memory_order_acquire);
            const auto started = std::chrono::steady_clock::now();
            const bool accepted = async::detail::AsyncEngine::runSession(
                source, sql, type, write, common::ContextScope::current(),
                timeoutMs > 0 ? std::chrono::milliseconds(timeoutMs)
                              : std::chrono::milliseconds(-1),
                io,
                [result, sessionFn = std::move(sessionFn)](core::Session &session) mutable {
                    return sessionFn(session, *result);
                },
                [promise, result, executor, timeoutMs, started,
                 lateTimeoutIsError](common::Status status) mutable {
                    result->status = std::move(status);
                    executor->recordFallbackOperation();
                    if (timeoutMs > 0 && lateTimeoutIsError &&
                        std::chrono::steady_clock::now() - started >=
                            std::chrono::milliseconds(timeoutMs)) {
                        result->status = common::Status::error(
                            common::ErrorCode::QueryTimeout,
                            "operation exceeded client async statement timeout");
                        result->status.retryable = true;
                        executor->recordTimedOutOperation();
                    }
                    promise->set_value(std::move(*result));
                });
            if (accepted) return future;
            return submitAsync<Result>(requested, std::move(fallbackFn), lateTimeoutIsError);
        }

        std::future<async::OpResult> submitTransactionAsync(
            const std::string &requested, common::TransactionOptions options,
            core::SessionFn fn) const {
            std::shared_ptr<core::DataSource> source;
            if (auto status = resolve(requested, source); !status.ok()) {
                std::promise<async::OpResult> promise;
                auto future = promise.get_future();
                async::OpResult result;
                result.status = std::move(status);
                result.mode = async::ExecutionMode::CompatibilityFallback;
                promise.set_value(std::move(result));
                return future;
            }
            std::shared_ptr<async::IExecutor> executor;
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                executor = asyncExecutor;
            }
            if (!executor) {
                std::promise<async::OpResult> promise;
                auto future = promise.get_future();
                async::OpResult result;
                result.status = common::Status::error(
                    common::ErrorCode::ConfigError,
                    "async execution is disabled for this client");
                result.mode = async::ExecutionMode::CompatibilityFallback;
                promise.set_value(std::move(result));
                return future;
            }

            auto promise = std::make_shared<std::promise<async::OpResult> >();
            auto future = promise->get_future();
            core::AsyncIo io;
            io.post = [executor](std::function<void()> task) {
                return executor->tryPost(std::move(task));
            };
            io.deliver = [executor](std::function<void()> task) {
                return executor->tryPostContinuation(std::move(task));
            };
            io.postAfter = [executor](std::function<void()> task,
                                      const std::chrono::milliseconds delay) {
                executor->postAfter(std::move(task), delay);
            };
            auto fallbackFn = fn;
            const auto timeoutMs = asyncTimeoutMs.load(std::memory_order_acquire);
            const bool accepted = async::detail::AsyncEngine::transaction(
                source, options, std::move(fn), common::ContextScope::current(),
                timeoutMs > 0 ? std::chrono::milliseconds(timeoutMs)
                              : std::chrono::milliseconds(-1),
                io,
                [promise, executor](common::Status status) mutable {
                    async::OpResult result;
                    result.status = std::move(status);
                    result.mode = async::ExecutionMode::CompatibilityFallback;
                    executor->recordFallbackOperation();
                    promise->set_value(std::move(result));
                });
            if (accepted) return future;
            return submitAsync<async::OpResult>(
                requested,
                [options, fn = std::move(fallbackFn)](
                    core::DataSource &dataSource, async::OpResult &result) {
                    result.status = dataSource.transaction(options, fn);
                }, false);
        }

        std::shared_ptr<core::detail::RuntimeServices> services;
        mutable core::DatabaseManager manager;
        mutable std::mutex lifecycleMutex;
        mutable std::mutex asyncMutex;
        std::shared_ptr<async::IExecutor> asyncExecutor;
        std::atomic<std::int64_t> asyncTimeoutMs{0};
        std::atomic<State> state{State::Empty};
        std::atomic<bool> sqlAuditEnabled{false};
        std::atomic<bool> rateLimitEnabled{false};
        std::atomic<int> configSource{0};
    };

    Client::Client() : impl_(std::make_unique<Impl>()) {
    }

    Client::~Client() {
        shutdown(std::chrono::milliseconds(0));
    }

    Client::Client(Client &&other) noexcept = default;

    Client &Client::operator=(Client &&other) noexcept = default;

    common::Status Client::addDriver(driver::DriverRegistration registration) {
        if (!impl_) return clientClosed();
        if (registration.type.empty() || !registration.factory)
            return common::Status::error(common::ErrorCode::ConfigError,
                                         "driver registration requires a type and factory");
        std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
        const auto current = impl_->state.load(std::memory_order_acquire);
        if (current == Impl::State::Closed) return clientClosed();
        if (current == Impl::State::Running)
            return common::Status::error(common::ErrorCode::AlreadyInitialized,
                                         "drivers must be registered before Client::init()");
        impl_->manager.addDriver(std::move(registration));
        return common::Status::OK();
    }

    common::Status Client::init(const std::string &configPath) {
        config::GlobalConfig config;
        std::string error;
        if (!config::ConfigLoader::loadFromFile(configPath, config, error))
            return common::Status::error(common::ErrorCode::ConfigError, std::move(error));
        return initResolved(config, "file");
    }

    common::Status Client::init(const config::GlobalConfig &config) {
        return initResolved(config, "programmatic");
    }

    common::Status Client::initResolved(const config::GlobalConfig &config, std::string source) {
        if (!impl_) return clientClosed();
        if (const auto st = validateAsyncConfig(config.async); !st.ok()) return st;
        std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
        const auto current = impl_->state.load(std::memory_order_acquire);
        if (current == Impl::State::Closed) return clientClosed();
        if (current == Impl::State::Running)
            return common::Status::error(common::ErrorCode::AlreadyInitialized,
                                         "client is already initialized; use reload()");
        const auto status = impl_->manager.init(config);
        if (status.ok()) {
            impl_->configureAsync(config.async);
            impl_->sqlAuditEnabled = config.sql_audit.enabled;
            impl_->rateLimitEnabled = config.rate_limit.enabled;
            impl_->configSource.store(source == "file" ? 1 : 2, std::memory_order_release);
            impl_->state.store(Impl::State::Running, std::memory_order_release);
        }
        return status;
    }

    common::Status Client::reload(const std::string &configPath,
                                  const std::chrono::milliseconds grace) {
        config::GlobalConfig config;
        std::string error;
        if (!config::ConfigLoader::loadFromFile(configPath, config, error))
            return common::Status::error(common::ErrorCode::ConfigError, std::move(error));
        return reloadResolved(config, grace, "file");
    }

    common::Status Client::reload(const config::GlobalConfig &config,
                                  const std::chrono::milliseconds grace) {
        return reloadResolved(config, grace, "programmatic");
    }

    common::Status Client::reloadResolved(const config::GlobalConfig &config,
                                         const std::chrono::milliseconds grace, std::string source) {
        if (!impl_) return clientClosed();
        if (const auto st = validateAsyncConfig(config.async); !st.ok()) return st;
        std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
        if (const auto st = impl_->requireRunning(); !st.ok()) return st;
        const auto status = impl_->manager.init(config, grace);
        if (status.ok()) {
            impl_->configureAsync(config.async);
            impl_->sqlAuditEnabled = config.sql_audit.enabled;
            impl_->rateLimitEnabled = config.rate_limit.enabled;
            impl_->configSource.store(source == "file" ? 1 : 2, std::memory_order_release);
        }
        return status;
    }

    bool Client::isRunning() const noexcept {
        return impl_ && impl_->state.load(std::memory_order_acquire) == Impl::State::Running;
    }

    common::ExecuteResult Client::execute(const std::string &sql, const common::Params &params) const {
        return execute({}, sql, params);
    }
    common::ExecuteResult Client::execute(const std::string &source, const std::string &sql, const common::Params &params) const {
        common::ExecuteResult result; result.status = execute(source, sql, params, result.affected); return result;
    }
    common::QueryResult Client::query(const std::string &sql, const common::Params &params) const {
        return query({}, sql, params);
    }

    common::QueryResult Client::query(const std::string &source, const std::string &sql,
                                      const common::Params &params) const {
        common::QueryResult result;
        result.status = query(source, sql, params, result.rows);
        if (!result.ok()) result.rows.clear();
        return result;
    }

    common::QueryResult Client::queryNamed(const std::string &sql, const common::NamedParams &params) const {
        return queryNamed({}, sql, params);
    }

    common::QueryResult Client::queryNamed(const std::string &source, const std::string &sql,
                                           const common::NamedParams &params) const {
        auto bound = common::bindNamed(sql, params);
        if (!bound.ok()) return {std::move(bound.status), {}};
        return query(source, bound.sql, bound.params);
    }

    common::ExecuteResult Client::executeNamed(const std::string &sql, const common::NamedParams &params) const {
        return executeNamed({}, sql, params);
    }

    common::ExecuteResult Client::executeNamed(const std::string &source, const std::string &sql,
                                               const common::NamedParams &params) const {
        common::ExecuteResult result;
        auto bound = common::bindNamed(sql, params);
        result.status = bound.ok() ? execute(source, bound.sql, bound.params, result.affected)
                                   : std::move(bound.status);
        return result;
    }

    std::future<async::QueryResult> Client::queryNamedAsync(
        const std::string &sql, const common::NamedParams &params) const {
        return queryNamedAsync({}, sql, params);
    }

    std::future<async::QueryResult> Client::queryNamedAsync(
        const std::string &source, const std::string &sql, const common::NamedParams &params) const {
        auto bound = common::bindNamed(sql, params);
        if (bound.ok()) return queryAsync(source, bound.sql, bound.params);
        std::promise<async::QueryResult> promise;
        auto future = promise.get_future();
        async::QueryResult result;
        result.status = std::move(bound.status);
        result.mode = async::ExecutionMode::CompatibilityFallback;
        promise.set_value(std::move(result));
        return future;
    }

    std::future<async::ExecResult> Client::executeNamedAsync(
        const std::string &sql, const common::NamedParams &params) const {
        return executeNamedAsync({}, sql, params);
    }

    std::future<async::ExecResult> Client::executeNamedAsync(
        const std::string &source, const std::string &sql, const common::NamedParams &params) const {
        auto bound = common::bindNamed(sql, params);
        if (bound.ok()) return executeAsync(source, bound.sql, bound.params);
        std::promise<async::ExecResult> promise;
        auto future = promise.get_future();
        async::ExecResult result;
        result.status = std::move(bound.status);
        result.mode = async::ExecutionMode::CompatibilityFallback;
        promise.set_value(std::move(result));
        return future;
    }


    common::QueryResult Client::query(const sql::BuildResult &build) const {
        if (!build.ok()) { common::QueryResult result; result.status = build.status; return result; }
        return query(build.statement);
    }

    std::future<async::QueryResult> Client::queryAsync(const sql::BuildResult &build) const {
        if (build.ok()) return queryAsync(build.statement);
        async::QueryResult result; result.status = build.status; result.mode = async::ExecutionMode::CompatibilityFallback;
        std::promise<async::QueryResult> promise; auto future = promise.get_future();
        promise.set_value(std::move(result)); return future;
    }

    common::ExecuteResult Client::execute(const sql::BuildResult &build) const {
        if (!build.ok()) { common::ExecuteResult result; result.status = build.status; return result; }
        return execute(build.statement);
    }

    std::future<async::ExecResult> Client::executeAsync(const sql::BuildResult &build) const {
        if (build.ok()) return executeAsync(build.statement);
        async::ExecResult result; result.status = build.status; result.mode = async::ExecutionMode::CompatibilityFallback;
        std::promise<async::ExecResult> promise; auto future = promise.get_future();
        promise.set_value(std::move(result)); return future;
    }

    common::QueryResult Client::query(const sql::Statement &build) const {
        return query(build.sql, build.params);
    }

    std::future<async::QueryResult> Client::queryAsync(const sql::Statement &build) const {
        return queryAsync(build.sql, build.params);
    }

    common::ExecuteResult Client::execute(const sql::Statement &build) const {
        common::ExecuteResult result; result.status = execute(build.sql, build.params, result.affected); return result;
    }

    std::future<async::ExecResult> Client::executeAsync(const sql::Statement &build) const {
        return executeAsync(build.sql, build.params);
    }

    common::Status Client::query(const std::string &sql, common::ResultSet &out) const {
        return query({}, sql, {}, out);
    }

    common::Status Client::query(const std::string &sql, const common::Params &params,
                                 common::ResultSet &out) const {
        return query({}, sql, params, out);
    }

    common::Status Client::query(const std::string &source, const std::string &sql,
                                 common::ResultSet &out) const {
        return query(source, sql, {}, out);
    }

    common::Status Client::query(const std::string &source, const std::string &sql,
                                 const common::Params &params,
                                 common::ResultSet &out) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return params.empty()
                   ? dataSource->query(sql, out)
                   : dataSource->query(sql, params, out);
    }

    common::Status Client::execute(const std::string &sql, std::int64_t &affected) const {
        return execute({}, sql, {}, affected);
    }

    common::Status Client::execute(const std::string &sql, const common::Params &params,
                                   std::int64_t &affected) const {
        return execute({}, sql, params, affected);
    }

    common::Status Client::execute(const std::string &source, const std::string &sql,
                                   std::int64_t &affected) const {
        return execute(source, sql, {}, affected);
    }

    common::Status Client::execute(const std::string &source, const std::string &sql,
                                   const common::Params &params,
                                   std::int64_t &affected) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return params.empty()
                   ? dataSource->execute(sql, affected)
                   : dataSource->execute(sql, params, affected);
    }

    common::Status Client::queryAll(const std::string &sql,
                                    std::vector<common::ResultSet> &out) const {
        return queryAll({}, sql, {}, out);
    }

    common::Status Client::queryAll(const std::string &sql, const common::Params &params,
                                    std::vector<common::ResultSet> &out) const {
        return queryAll({}, sql, params, out);
    }

    common::Status Client::queryAll(const std::string &source, const std::string &sql,
                                    std::vector<common::ResultSet> &out) const {
        return queryAll(source, sql, {}, out);
    }

    common::Status Client::queryAll(const std::string &source, const std::string &sql,
                                    const common::Params &params,
                                    std::vector<common::ResultSet> &out) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return params.empty()
                   ? dataSource->queryAll(sql, out)
                   : dataSource->queryAll(sql, params, out);
    }

    common::Status Client::call(const std::string &sql, const common::CallParams &params,
                                common::CallOutput &out) const {
        return call({}, sql, params, out);
    }

    common::Status Client::call(const std::string &source, const std::string &sql,
                                const common::CallParams &params,
                                common::CallOutput &out) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return dataSource->call(sql, params, out);
    }

    common::Status Client::queryEach(const std::string &sql, const common::Params &params,
                                     const common::RowCallback &callback,
                                     std::uint64_t &rows) const {
        return queryEach({}, sql, params, callback, rows);
    }

    common::Status Client::queryEach(const std::string &source, const std::string &sql,
                                     const common::Params &params,
                                     const common::RowCallback &callback,
                                     std::uint64_t &rows) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return dataSource->queryEach(sql, params, callback, rows);
    }

    common::Status Client::executeBatch(const std::string &sql,
                                        const common::ParamBatch &batch,
                                        common::BatchResult &out) const {
        return executeBatch({}, sql, batch, out);
    }

    common::Status Client::executeBatch(const std::string &source, const std::string &sql,
                                        const common::ParamBatch &batch,
                                        common::BatchResult &out) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return dataSource->executeBatch(sql, batch, out);
    }

    common::Status Client::openCursor(const std::string &sql,
                                      const common::Params &params,
                                      const core::CursorOptions &options,
                                      std::unique_ptr<core::Cursor> &out) const {
        return openCursor({}, sql, params, options, out);
    }

    common::Status Client::openCursor(const std::string &source, const std::string &sql,
                                      const common::Params &params,
                                      const core::CursorOptions &options,
                                      std::unique_ptr<core::Cursor> &out) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return dataSource->openCursor(sql, params, options, out);
    }

    common::Status Client::transaction(const core::SessionFn &fn) const {
        return transaction({}, common::TransactionOptions{}, fn);
    }

    common::Status Client::transaction(const std::string &source,
                                       const core::SessionFn &fn) const {
        return transaction(source, common::TransactionOptions{}, fn);
    }

    common::Status Client::transaction(const common::TransactionOptions &options,
                                       const core::SessionFn &fn) const {
        return transaction({}, options, fn);
    }

    common::Status Client::transaction(const std::string &source,
                                       const common::TransactionOptions &options,
                                       const core::SessionFn &fn) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return dataSource->transaction(options, fn);
    }

    common::Status Client::withSession(const core::SessionFn &fn) const {
        return withSession({}, fn);
    }

    common::Status Client::withSession(const std::string &source,
                                       const core::SessionFn &fn) const {
        if (!impl_) return clientClosed();
        std::shared_ptr<core::DataSource> dataSource;
        if (const auto st = impl_->resolve(source, dataSource); !st.ok()) return st;
        return dataSource->withSession(fn);
    }

    common::Status Client::resolvePageSource(const std::string &source, std::shared_ptr<core::DataSource> &out) const {
        return impl_ ? impl_->resolve(source, out) : clientClosed();
    }

    Client::PageDispatcher Client::pageDispatcher(const std::shared_ptr<core::DataSource> &source) const {
        std::shared_ptr<async::IExecutor> executor;
        {
            std::lock_guard<std::mutex> lock(impl_->asyncMutex);
            executor = impl_->asyncExecutor;
        }
        const auto context = common::ContextScope::current();
        const auto timeoutMs = impl_->asyncTimeoutMs.load(std::memory_order_acquire);
        const auto runtime = impl_->services;
        return [source, executor, context, timeoutMs, runtime](
            const sql::Statement &statement, std::function<void(async::QueryResult)> complete) {
            const common::ContextScope scope(context);
            const auto started = std::chrono::steady_clock::now();
            auto controlled = common::detail::controlledCompletion<async::QueryResult>(std::move(complete));
            auto finish = [controlled, executor, started, timeoutMs](async::QueryResult result) {
                if (executor) {
                    if (result.mode == async::ExecutionMode::Native) executor->recordNativeOperation();
                    else executor->recordFallbackOperation();
                    if (timeoutMs > 0 && std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(timeoutMs)) {
                        result.status = common::Status::error(common::ErrorCode::QueryTimeout, "page statement exceeded async timeout");
                        executor->recordTimedOutOperation();
                    }
                }
                controlled(std::move(result));
            };
            if (!executor) {
                async::QueryResult result;
                result.status = common::Status::error(common::ErrorCode::ConfigError, "async execution is disabled");
                finish(std::move(result));
                return;
            }
            core::AsyncIo io;
            io.post = [executor](std::function<void()> task) { return executor->tryPost(std::move(task)); };
            io.deliver = [executor](std::function<void()> task) { return executor->tryPostContinuation(std::move(task)); };
            io.postAfter = [executor](std::function<void()> task, std::chrono::milliseconds delay) {
                executor->postAfter(std::move(task), delay);
            };
            if (async::detail::AsyncEngine::query(source, statement.sql, statement.params, context,
                timeoutMs > 0 ? std::chrono::milliseconds(timeoutMs) : std::chrono::milliseconds(-1), io, finish)) return;
            if (context.operation && !context.operation->fallbackAllowed()) {
                async::QueryResult result;
                result.status = common::Status::error(common::ErrorCode::NotSupported, "page requires native async execution");
                finish(std::move(result));
                return;
            }
            auto task = [source, statement, context, finish, runtime, started] {
                const common::ContextScope requestScope(context);
                async::QueryResult result;
                runtime->phase(common::ExecutionPhase::Queue, context,
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started));
                runtime->phase(common::ExecutionPhase::Fallback, context, {}, common::ErrorCode::Ok,
                               common::FallbackReason::CompositeOperation);
                try { result.status = source->query(statement.sql, statement.params, result.rows); }
                catch (const std::exception &error) { result.status = common::Status::error(common::ErrorCode::Unknown, error.what()); }
                catch (...) { result.status = common::Status::error(common::ErrorCode::Unknown, "page query threw"); }
                finish(std::move(result));
            };
            if (!executor->tryPost(std::move(task))) {
                async::QueryResult result;
                result.status = common::Status::error(common::ErrorCode::Overloaded, "page executor is full or stopped");
                result.status.retryable = true;
                finish(std::move(result));
            }
        };
    }

    void Client::queryAsyncCompleteOnSource(const std::shared_ptr<core::DataSource> &source,
                                           const sql::Statement &statement,
                                           std::function<void(async::QueryResult)> completion) const {
        (void) impl_->submitQueryAsync(source->name(), statement.sql, statement.params, std::move(completion), source);
    }

    void Client::queryAsyncComplete(const std::string &source, const std::string &sql,
                                     const common::Params &params,
                                     std::function<void(async::QueryResult)> completion) const {
        if (!impl_) {
            async::QueryResult result;
            result.status = clientClosed();
            result.mode = async::ExecutionMode::CompatibilityFallback;
            completion(std::move(result));
            return;
        }
        (void) impl_->submitQueryAsync(source, sql, params, std::move(completion));
    }

    std::future<async::QueryResult> Client::queryAsync(const std::string &sql) const {
        return queryAsync({}, sql, {});
    }

    std::future<async::QueryResult> Client::queryAsync(
        const std::string &sql, const common::Params &params) const {
        return queryAsync({}, sql, params);
    }

    std::future<async::QueryResult> Client::queryAsync(
        const std::string &source, const std::string &sql,
        const common::Params &params) const {
        if (!impl_) {
            std::promise<async::QueryResult> promise;
            auto future = promise.get_future();
            async::QueryResult result;
            result.status = clientClosed();
            result.mode = async::ExecutionMode::CompatibilityFallback;
            promise.set_value(std::move(result));
            return future;
        }
        return impl_->submitQueryAsync(source, sql, params);
    }

    std::future<async::MultiQueryResult> Client::queryAllAsync(
        const std::string &sql, const common::Params &params) const {
        return queryAllAsync({}, sql, params);
    }

    std::future<async::MultiQueryResult> Client::queryAllAsync(
        const std::string &source, const std::string &sql,
        const common::Params &params) const {
        if (!impl_) {
            std::promise<async::MultiQueryResult> promise;
            auto future = promise.get_future();
            async::MultiQueryResult result;
            result.status = clientClosed();
            result.mode = async::ExecutionMode::CompatibilityFallback;
            promise.set_value(std::move(result));
            return future;
        }
        return impl_->submitSessionAsync<async::MultiQueryResult>(
            source, sql, common::OperationType::Query, false,
            [sql, params](core::Session &session, async::MultiQueryResult &result) {
                return session.queryAll(sql, params, result.sets);
            },
            [sql, params](core::DataSource &dataSource,
                          async::MultiQueryResult &result) {
                result.status = dataSource.queryAll(sql, params, result.sets);
            }, true);
    }

    std::future<async::ExecResult> Client::executeAsync(const std::string &sql) const {
        return executeAsync({}, sql, {});
    }

    std::future<async::ExecResult> Client::executeAsync(
        const std::string &sql, const common::Params &params) const {
        return executeAsync({}, sql, params);
    }

    std::future<async::ExecResult> Client::executeAsync(
        const std::string &source, const std::string &sql,
        const common::Params &params) const {
        if (!impl_) {
            std::promise<async::ExecResult> promise;
            auto future = promise.get_future();
            async::ExecResult result;
            result.status = clientClosed();
            result.mode = async::ExecutionMode::CompatibilityFallback;
            promise.set_value(std::move(result));
            return future;
        }
        return impl_->submitExecuteAsync(source, sql, params);
    }

    std::future<async::ExecKeysResult> Client::executeKeysAsync(
        const std::string &sql, const common::Params &params) const {
        return executeKeysAsync({}, sql, params);
    }

    std::future<async::ExecKeysResult> Client::executeKeysAsync(
        const std::string &source, const std::string &sql,
        const common::Params &params) const {
        if (!impl_) {
            std::promise<async::ExecKeysResult> promise;
            auto future = promise.get_future();
            async::ExecKeysResult result;
            result.status = clientClosed();
            result.mode = async::ExecutionMode::CompatibilityFallback;
            promise.set_value(std::move(result));
            return future;
        }
        return impl_->submitSessionAsync<async::ExecKeysResult>(
            source, sql, common::OperationType::Execute, true,
            [sql, params](core::Session &session, async::ExecKeysResult &result) {
                return params.empty()
                           ? session.execute(sql, result.affected, result.keys)
                           : session.execute(sql, params, result.affected, result.keys);
            },
            [sql, params](core::DataSource &dataSource,
                          async::ExecKeysResult &result) {
                result.status = params.empty()
                                    ? dataSource.execute(sql, result.affected, result.keys)
                                    : dataSource.execute(sql, params, result.affected,
                                                         result.keys);
            }, false);
    }

    std::future<async::EachResult> Client::queryEachAsync(
        const std::string &sql, const common::Params &params,
        common::RowCallback rowCallback) const {
        return queryEachAsync({}, sql, params, std::move(rowCallback));
    }

    std::future<async::EachResult> Client::queryEachAsync(
        const std::string &source, const std::string &sql,
        const common::Params &params, common::RowCallback rowCallback) const {
        if (!impl_) {
            std::promise<async::EachResult> promise;
            auto future = promise.get_future();
            async::EachResult result;
            result.status = clientClosed();
            result.mode = async::ExecutionMode::CompatibilityFallback;
            promise.set_value(std::move(result));
            return future;
        }
        auto fallbackCallback = rowCallback;
        return impl_->submitSessionAsync<async::EachResult>(
            source, sql, common::OperationType::Query, false,
            [sql, params, rowCallback = std::move(rowCallback)](
                core::Session &session, async::EachResult &result) {
                return session.queryEach(sql, params, rowCallback, result.rows);
            },
            [sql, params, rowCallback = std::move(fallbackCallback)](
                core::DataSource &dataSource, async::EachResult &result) {
                result.status = dataSource.queryEach(
                    sql, params, rowCallback, result.rows);
            }, true);
    }

    std::future<async::BatchResult> Client::executeBatchAsync(
        const std::string &sql, const common::ParamBatch &batch) const {
        return executeBatchAsync({}, sql, batch);
    }

    std::future<async::BatchResult> Client::executeBatchAsync(
        const std::string &source, const std::string &sql,
        const common::ParamBatch &batch) const {
        if (!impl_) {
            std::promise<async::BatchResult> promise;
            auto future = promise.get_future();
            async::BatchResult result;
            result.status = clientClosed();
            result.mode = async::ExecutionMode::CompatibilityFallback;
            promise.set_value(std::move(result));
            return future;
        }
        return impl_->submitSessionAsync<async::BatchResult>(
            source, sql, common::OperationType::Execute, true,
            [sql, batch](core::Session &session, async::BatchResult &result) {
                return session.executeBatch(sql, batch, result.batch);
            },
            [sql, batch](core::DataSource &dataSource, async::BatchResult &result) {
                result.status = dataSource.executeBatch(sql, batch, result.batch);
            }, false);
    }

    std::future<async::OpResult> Client::transactionAsync(core::SessionFn fn) const {
        return transactionAsync({}, common::TransactionOptions{}, std::move(fn));
    }

    std::future<async::OpResult> Client::transactionAsync(
        const std::string &source, const common::TransactionOptions &options,
        core::SessionFn fn) const {
        if (!impl_) {
            std::promise<async::OpResult> promise;
            auto future = promise.get_future();
            async::OpResult result;
            result.status = clientClosed();
            result.mode = async::ExecutionMode::CompatibilityFallback;
            promise.set_value(std::move(result));
            return future;
        }
        return impl_->submitTransactionAsync(source, options, std::move(fn));
    }

    async::ExecutorStats Client::asyncStats() const {
        if (!impl_) return {};
        std::shared_ptr<async::IExecutor> executor;
        {
            std::lock_guard<std::mutex> lock(impl_->asyncMutex);
            executor = impl_->asyncExecutor;
        }
        return executor ? executor->stats() : async::ExecutorStats{};
    }

    common::CapabilityReport Client::capabilities(const std::string &name) const {
        common::CapabilityReport out;
        if (!impl_) { out.status = clientClosed(); return out; }
        if (const auto st = impl_->requireRunning(); !st.ok()) { out.status = st; return out; }
        const auto source = name.empty() ? impl_->manager.getDefault() : impl_->manager.getDataSource(name);
        if (!source) { out.status = dataSourceNotFound(name); return out; }
        const auto all = impl_->manager.diagnostics();
        const auto selected = source->diagnostics();
        for (const auto &d : all) {
            if (d.name == selected.name || d.name == selected.primary || d.name == selected.shadow ||
                std::find(selected.replicas.begin(), selected.replicas.end(), d.name) != selected.replicas.end() ||
                std::find(selected.failoverPrimaries.begin(), selected.failoverPrimaries.end(), d.name) != selected.failoverPrimaries.end())
                out.sources.push_back(d);
        }
        out.status = common::Status::OK();
        return out;
    }

    common::DiagnosticsReport Client::diagnostics() const {
        common::DiagnosticsReport out;
        out.version = versionString;
        if (!impl_) return out;
        out.running = isRunning();
        const auto origin = impl_->configSource.load(std::memory_order_acquire);
        out.configSource = origin == 1 ? "file" : origin == 2 ? "programmatic" : "";
        out.executor = asyncStats();
        out.sources = impl_->manager.diagnostics();
        const auto cache = impl_->services->queryCache.stats();
        out.cacheEntries = cache.entries;
        out.cacheHits = cache.hits;
        out.cacheMisses = cache.misses;
        out.sqlAuditEnabled = impl_->sqlAuditEnabled.load(std::memory_order_acquire);
        out.rateLimitEnabled = impl_->rateLimitEnabled.load(std::memory_order_acquire);
        return out;
    }

    std::shared_ptr<core::DataSource> Client::dataSource(const std::string &name) const {
        if (!impl_) return {};
        std::shared_ptr<core::DataSource> out;
        (void) impl_->resolve(name, out);
        return out;
    }

    bool Client::poolStats(core::ConnectionPool::Stats &out,
                           const std::string &name) const {
        const auto source = dataSource(name);
        return source && source->poolStats(out);
    }

    std::vector<core::NamedPoolStats> Client::allPoolStats() const {
        if (!impl_ || !isRunning()) return {};
        return impl_->manager.allPoolStats();
    }

    std::vector<common::SlowSqlStats> Client::slowSqlStats(
        const std::size_t limit, const std::string &dataSource) const {
        if (!impl_) return {};
        return impl_->services->observability.slowSqlStats(limit, dataSource);
    }

    std::vector<common::SlowSqlRecord> Client::recentSlowSql(
        const std::size_t limit, const std::string &dataSource) const {
        if (!impl_) return {};
        return impl_->services->observability.recentSlowSql(limit, dataSource);
    }

    void Client::clearSlowSqlStats() {
        if (impl_) impl_->services->observability.clearSlowSqlStats();
    }

    void Client::setObserver(common::OperationObserver observer) {
        if (impl_) impl_->services->observability.setObserver(std::move(observer));
    }

    void Client::setExecutionPhaseObserver(common::ExecutionPhaseObserver observer) {
        if (impl_) impl_->services->setPhaseObserver(std::move(observer));
    }

    void Client::setDefaultRateLimiter(std::shared_ptr<core::IRateLimiter> limiter) {
        if (impl_) impl_->manager.setDefaultRateLimiter(std::move(limiter));
    }

    void Client::addInterceptor(std::shared_ptr<core::ISqlInterceptor> interceptor) {
        if (impl_) impl_->services->interceptors.add(std::move(interceptor));
    }

    void Client::clearInterceptors() {
        if (impl_) impl_->services->interceptors.clear();
    }

    common::Status Client::addDataSource(const config::DataSourceConfig &config,
                                         const core::DataSourceOptions &options) {
        if (!impl_) return clientClosed();
        if (const auto st = impl_->requireRunning(); !st.ok()) return st;
        return impl_->manager.addDataSource(config, options);
    }

    common::Status Client::removeDataSource(const std::string &name,
                                            const std::chrono::milliseconds grace) {
        if (!impl_) return clientClosed();
        if (const auto st = impl_->requireRunning(); !st.ok()) return st;
        return impl_->manager.removeDataSource(name, grace);
    }

    common::Status Client::addGroup(const config::DataSourceGroupConfig &config,
                                    const core::GroupOptions &options) {
        if (!impl_) return clientClosed();
        if (const auto st = impl_->requireRunning(); !st.ok()) return st;
        return impl_->manager.addGroup(config, options);
    }

    common::Status Client::removeGroup(const std::string &name,
                                       const std::chrono::milliseconds grace) {
        if (!impl_) return clientClosed();
        if (const auto st = impl_->requireRunning(); !st.ok()) return st;
        return impl_->manager.removeGroup(name, grace);
    }

    void Client::shutdown(const std::chrono::milliseconds grace) noexcept {
        if (!impl_) return;
        std::lock_guard<std::mutex> lock(impl_->lifecycleMutex);
        const auto previous = impl_->state.exchange(Impl::State::Closed,
                                                    std::memory_order_acq_rel);
        if (previous == Impl::State::Running) {
            impl_->stopAsync(grace);
            impl_->manager.shutdown(grace);
        }
    }
}
