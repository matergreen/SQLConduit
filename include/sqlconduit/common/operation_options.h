#ifndef SQLCONDUIT_COMMON_OPERATION_OPTIONS_H
#define SQLCONDUIT_COMMON_OPERATION_OPTIONS_H

#include "sqlconduit/common/context.h"
#include "sqlconduit/common/named_params.h"
#include <chrono>
#include <memory>
#include <type_traits>
#include <utility>

namespace sqlconduit { struct PageOptions; struct KeysetOptions; struct BatchOptions; struct KeysetBatchOptions; }

namespace sqlconduit::common {
    namespace detail { class StopSignal; class OperationState; }

    class CancellationToken {
    public:
        CancellationToken() = default;
        [[nodiscard]] bool cancellationRequested() const noexcept;
    private:
        friend class CancellationSource;
        friend class detail::OperationState;
        std::shared_ptr<detail::StopSignal> signal_;
    };

    class CancellationSource {
    public:
        CancellationSource();
        [[nodiscard]] CancellationToken token() const noexcept;
        // Idempotent. Registered cancellation callbacks run on the requesting thread.
        bool requestCancellation() const;
    private:
        std::shared_ptr<detail::StopSignal> signal_;
    };

    struct OperationOptions {
        std::chrono::milliseconds timeout{0}; // 0: no additional relative limit
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
        CancellationToken cancellation;
        std::string dataSource;
        Idempotency idempotency = Idempotency::Unspecified;
        bool allowCompatibilityFallback = true;
    };

    // A scope creates a fresh budget. Async requests retain it through their captured context.
    class OperationScope {
    public:
        explicit OperationScope(const OperationOptions &options);
        OperationScope(const OperationScope &) = delete;
        OperationScope &operator=(const OperationScope &) = delete;
    private:
        ContextScope scope_;
    };
}

namespace sqlconduit {
    // A non-owning, reusable view: the Client/Session must outlive calls through this view.
    // Each call creates its own deadline, even if the view is reused.
    template<class Owner>
    class OperationView {
    public:
        OperationView(Owner &owner, common::OperationOptions options)
            : owner_(owner), options_(std::move(options)) {}
#define SQLCONDUIT_OPERATION_FORWARD(method, ParamsType) \
        template<class T = void> \
        decltype(auto) method(const std::string &sql, const common::ParamsType &params = {}) const { \
            common::OperationScope scope(options_); \
            if constexpr (std::is_void_v<T>) return owner_.method(sql, params); \
            else return owner_.template method<T>(sql, params); \
        } \
        template<class T = void> \
        decltype(auto) method(const std::string &source, const std::string &sql, const common::ParamsType &params) const { \
            common::OperationScope scope(options_); \
            if constexpr (std::is_void_v<T>) return owner_.method(source, sql, params); \
            else return owner_.template method<T>(source, sql, params); \
        } \
        template<class T = void, class... Args> \
        decltype(auto) method(Args &&...args) const { \
            common::OperationScope scope(options_); \
            if constexpr (std::is_void_v<T>) return owner_.method(std::forward<Args>(args)...); \
            else return owner_.template method<T>(std::forward<Args>(args)...); \
        }
        SQLCONDUIT_OPERATION_FORWARD(query, Params)
        SQLCONDUIT_OPERATION_FORWARD(queryOne, Params)
        SQLCONDUIT_OPERATION_FORWARD(queryScalar, Params)
        SQLCONDUIT_OPERATION_FORWARD(queryColumn, Params)
        SQLCONDUIT_OPERATION_FORWARD(queryNamed, NamedParams)
        SQLCONDUIT_OPERATION_FORWARD(queryOneNamed, NamedParams)
        SQLCONDUIT_OPERATION_FORWARD(queryScalarNamed, NamedParams)
        SQLCONDUIT_OPERATION_FORWARD(queryColumnNamed, NamedParams)
        SQLCONDUIT_OPERATION_FORWARD(queryAsync, Params)
        SQLCONDUIT_OPERATION_FORWARD(queryOneAsync, Params)
        SQLCONDUIT_OPERATION_FORWARD(queryScalarAsync, Params)
        SQLCONDUIT_OPERATION_FORWARD(queryColumnAsync, Params)
        SQLCONDUIT_OPERATION_FORWARD(queryNamedAsync, NamedParams)
        SQLCONDUIT_OPERATION_FORWARD(queryOneNamedAsync, NamedParams)
        SQLCONDUIT_OPERATION_FORWARD(queryScalarNamedAsync, NamedParams)
        SQLCONDUIT_OPERATION_FORWARD(queryColumnNamedAsync, NamedParams)
#undef SQLCONDUIT_OPERATION_FORWARD
#define SQLCONDUIT_OPERATION_PAGE_FORWARD(method, ParamsType) \
        template<class T> \
        decltype(auto) method(const std::string &sql, const common::ParamsType &params = {}) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(sql, params); \
        } \
        template<class T> \
        decltype(auto) method(const std::string &sql, const common::ParamsType &params, const PageOptions &options) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(sql, params, options); \
        } \
        template<class T, class... Args> \
        decltype(auto) method(Args &&...args) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(std::forward<Args>(args)...); \
        }
        SQLCONDUIT_OPERATION_PAGE_FORWARD(queryPage, Params)
        SQLCONDUIT_OPERATION_PAGE_FORWARD(queryPageAsync, Params)
        SQLCONDUIT_OPERATION_PAGE_FORWARD(queryPageNamed, NamedParams)
        SQLCONDUIT_OPERATION_PAGE_FORWARD(queryPageNamedAsync, NamedParams)
#undef SQLCONDUIT_OPERATION_PAGE_FORWARD
#define SQLCONDUIT_OPERATION_KEYSET_FORWARD(method) \
        template<class T, class Query> decltype(auto) method(const Query &query, const common::Params &after = {}) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(query, after); \
        } \
        template<class T, class Query> decltype(auto) method(const Query &query, const common::Params &after, const KeysetOptions &options) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(query, after, options); \
        }
        SQLCONDUIT_OPERATION_KEYSET_FORWARD(queryKeyset)
        SQLCONDUIT_OPERATION_KEYSET_FORWARD(queryKeysetAsync)
#undef SQLCONDUIT_OPERATION_KEYSET_FORWARD
#define SQLCONDUIT_OPERATION_KEYSET_BATCH_FORWARD(method) \
        template<class T, class Query, class Consumer> decltype(auto) method(const Query &query, Consumer &&consumer) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(query, std::forward<Consumer>(consumer)); \
        } \
        template<class T, class Query, class Consumer> decltype(auto) method(const Query &query, Consumer &&consumer, const KeysetBatchOptions &options) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(query, std::forward<Consumer>(consumer), options); \
        }
        SQLCONDUIT_OPERATION_KEYSET_BATCH_FORWARD(queryKeysetBatches)
        SQLCONDUIT_OPERATION_KEYSET_BATCH_FORWARD(queryKeysetBatchesAsync)
#undef SQLCONDUIT_OPERATION_KEYSET_BATCH_FORWARD
#define SQLCONDUIT_OPERATION_BATCH_FORWARD(method, ParamsType) \
        template<class T, class Consumer> decltype(auto) method(const std::string &sql, const common::ParamsType &params, Consumer &&consumer) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(sql, params, std::forward<Consumer>(consumer)); \
        } \
        template<class T, class Consumer> decltype(auto) method(const std::string &sql, const common::ParamsType &params, Consumer &&consumer, const BatchOptions &options) const { \
            common::OperationScope scope(options_); \
            return owner_.template method<T>(sql, params, std::forward<Consumer>(consumer), options); \
        }
        SQLCONDUIT_OPERATION_BATCH_FORWARD(queryBatches, Params)
        SQLCONDUIT_OPERATION_BATCH_FORWARD(queryBatchesNamed, NamedParams)
#undef SQLCONDUIT_OPERATION_BATCH_FORWARD
        template<class T, class... Args> decltype(auto) queryBatches(Args &&...args) const {
            common::OperationScope scope(options_);
            return owner_.template queryBatches<T>(std::forward<Args>(args)...);
        }
        // Writes have no typed result overload. Do not form method<T> even in a
        // discarded if constexpr branch: MSVC still diagnoses the non-template name.
#define SQLCONDUIT_OPERATION_WRITE_FORWARD(method, ParamsType) \
        decltype(auto) method(const std::string &sql, const common::ParamsType &params = {}) const { \
            common::OperationScope scope(options_); \
            return owner_.method(sql, params); \
        } \
        decltype(auto) method(const std::string &source, const std::string &sql, const common::ParamsType &params) const { \
            common::OperationScope scope(options_); \
            return owner_.method(source, sql, params); \
        } \
        template<class... Args> \
        decltype(auto) method(Args &&...args) const { \
            common::OperationScope scope(options_); \
            return owner_.method(std::forward<Args>(args)...); \
        }
        SQLCONDUIT_OPERATION_WRITE_FORWARD(execute, Params)
        SQLCONDUIT_OPERATION_WRITE_FORWARD(executeNamed, NamedParams)
        SQLCONDUIT_OPERATION_WRITE_FORWARD(executeAsync, Params)
        SQLCONDUIT_OPERATION_WRITE_FORWARD(executeNamedAsync, NamedParams)
#undef SQLCONDUIT_OPERATION_WRITE_FORWARD
    private:
        Owner &owner_;
        common::OperationOptions options_;
    };
}
#endif
