#include "sqlconduit/core/database_manager.h"
#include "sqlconduit/core/runtime_services.h"
#include "sqlconduit/core/stats_reporter.h"
#include "sqlconduit/core/query_cache.h"
#include "sqlconduit/common/logger.h"
#include <algorithm>
#include <unordered_set>

namespace sqlconduit::core {
    namespace {
        std::shared_ptr<IRateLimiter> makeRateLimiter(
            const config::RateLimitConfig &cfg,
            const std::shared_ptr<IRateLimiter> &defaultLimiter) {
            if (cfg.enabled && (cfg.global_qps > 0 || cfg.per_fingerprint_qps > 0))
                return std::make_shared<RateLimiter>(
                    static_cast<double>(cfg.global_qps),
                    static_cast<double>(cfg.per_fingerprint_qps),
                    cfg.burst, cfg.fingerprint_mode);
            return defaultLimiter;
        }

    }

    namespace detail {
        struct PoolCollectorLease {
            std::mutex mutex;
            DatabaseManager *owner = nullptr;
        };
    }

    DatabaseManager::DatabaseManager()
        : DatabaseManager(detail::defaultRuntimeServices()) {
    }

    DatabaseManager::DatabaseManager(std::shared_ptr<detail::RuntimeServices> services)
        : poolCollectorLease_(std::make_shared<detail::PoolCollectorLease>()),
          services_(services ? std::move(services) : detail::defaultRuntimeServices()) {
        poolCollectorLease_->owner = this;
    }

    DatabaseManager::~DatabaseManager() {
        shutdown(std::chrono::milliseconds(0));
    }

    void DatabaseManager::addDriver(driver::DriverRegistration registration) {
        drivers_.registerDriver(std::move(registration));
    }

    common::Status DatabaseManager::init(const config::GlobalConfig &cfg,
                                         const std::chrono::milliseconds replacementGrace) {
        if (cfg.datasources.empty()) {
            return common::Status::error(common::ErrorCode::ConfigError,
                                         "no datasource configured");
        }
        std::unordered_map<std::string, std::shared_ptr<ConnectionPool> > newPools;
        std::unordered_map<std::string, std::shared_ptr<DataSource> > newSources;
        std::vector<std::shared_ptr<WriteBuffer> > newWriteBuffers;
        auto newHeartbeat = std::make_unique<HeartbeatManager>(
            std::chrono::milliseconds(cfg.heartbeat_interval_ms));
        std::shared_ptr<IRateLimiter> defaultLimiter;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            defaultLimiter = defaultRateLimiter_;
        }
        const bool configuredRateLimiter = cfg.rate_limit.enabled &&
                                           (cfg.rate_limit.global_qps > 0 || cfg.rate_limit.per_fingerprint_qps > 0);
        const std::chrono::milliseconds borrowTimeout(cfg.pool.borrow_timeout_ms);
        const std::chrono::milliseconds idleTimeout(cfg.pool.idle_timeout_ms);
        const std::chrono::milliseconds maxLifetime(cfg.pool.max_lifetime_ms);
        const std::chrono::milliseconds leakThreshold(cfg.pool.leak_detection_threshold_ms);

        std::unordered_set<std::string> replicaNames;
        for (const auto &group: cfg.groups)
            for (const auto &replica: group.replicas)
                replicaNames.insert(replica.name);

        for (const auto &dsc: cfg.datasources) {
            if (newPools.find(dsc.name) != newPools.end()) {
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "duplicate datasource name: " + dsc.name);
            }
            std::shared_ptr<ConnectionPool> pool;
            std::shared_ptr<DataSource> source;
            if (const auto st = buildSingleDataSource(
                dsc, cfg.pool, cfg.retry, cfg.circuit_breaker, cfg.cursor,
                makeRateLimiter(cfg.rate_limit, defaultLimiter), replicaNames,
                false, pool, source); !st.ok()) {
                return st;
            }
            source->inheritsDefaultRateLimiter_ = !configuredRateLimiter;
            newPools[dsc.name] = std::move(pool);
            newSources[dsc.name] = std::move(source);
            newHeartbeat->addPool(newPools[dsc.name]);
        }

        for (const auto &group: cfg.groups) {
            if (newSources.find(group.name) != newSources.end()) {
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "duplicate datasource/group name: " + group.name);
            }
            if (!group.failover.primaries.empty() &&
                !group.failover.acknowledge_external_fencing) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + group.name
                    + "' configures automatic write failover without acknowledging "
                    "external fencing");
            }
            if (group.failover.write_buffer.enabled &&
                !group.failover.write_buffer.acknowledge_data_loss_and_duplicates) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + group.name
                    + "' enables volatile write buffering without acknowledging data-loss "
                    "and duplicate-replay risk");
            }
            if (const auto st = validateGroupRefs(group, newPools, replicaNames); !st.ok())
                return st;

            std::shared_ptr<DataSource> source;
            GroupOptions groupOptions;
            groupOptions.rate_limiter = makeRateLimiter(cfg.rate_limit, defaultLimiter);
            if (const auto st = buildSingleDataSourceGroup(
                group, cfg.pool, groupOptions, newSources, replicaNames,
                newWriteBuffers, source); !st.ok())
                return st;
            source->inheritsDefaultRateLimiter_ = !configuredRateLimiter;
            newSources[group.name] = std::move(source);
        }

        if (newSources.find(cfg.default_datasource) == newSources.end()) {
            return common::Status::error(
                common::ErrorCode::ConfigError,
                "default_datasource '" + cfg.default_datasource
                + "' is not defined in datasources[] or groups[]");
        }

        services_->sqlAuditor.configure(cfg.sql_audit);
        services_->preparedCacheEnabled.store(cfg.prepared_cache.enabled,
                                              std::memory_order_release);
        services_->preparedCacheMaxPerConnection.store(
            cfg.prepared_cache.max_per_connection, std::memory_order_release);
        services_->queryCache.configure(cfg.query_cache);
        services_->interceptors.setEnabled(cfg.interceptors.enabled);

        std::unordered_map<std::string, std::shared_ptr<ConnectionPool> > oldPools;
        std::unordered_map<std::string, std::shared_ptr<DataSource> > oldSources;
        std::vector<std::shared_ptr<WriteBuffer> > oldWriteBuffers;
        std::unique_ptr<HeartbeatManager> oldHeartbeat;
        newHeartbeat->start();
        for (const auto &buffer: newWriteBuffers) buffer->start();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto &entry: newSources) {
                if (entry.second && entry.second->inheritsDefaultRateLimiter_)
                    std::atomic_store(&entry.second->rateLimiter_, defaultRateLimiter_);
            }
            oldHeartbeat = std::move(heartbeat_);
            oldPools = std::move(pools_);
            oldSources = std::move(datasources_);
            oldWriteBuffers = std::move(writeBuffers_);

            pools_ = std::move(newPools);
            datasources_ = std::move(newSources);
            writeBuffers_ = std::move(newWriteBuffers);
            heartbeat_ = std::move(newHeartbeat);
            defaultName_ = cfg.default_datasource;
        }

        if (const auto rs = resolveShadows(); !rs.ok()) {
            std::lock_guard<std::mutex> lk(mtx_);
            auto stalePools = std::move(pools_);
            auto staleSources = std::move(datasources_);
            auto staleBuffers = std::move(writeBuffers_);
            auto staleHeartbeat = std::move(heartbeat_);
            pools_ = std::move(oldPools);
            datasources_ = std::move(oldSources);
            writeBuffers_ = std::move(oldWriteBuffers);
            heartbeat_ = std::move(oldHeartbeat);
            stalePools.clear();
            staleSources.clear();
            staleBuffers.clear();
            staleHeartbeat.reset();
            (void) stalePools;
            (void) staleSources;
            (void) staleBuffers;
            (void) staleHeartbeat;
            return rs;
        }

        services_->observability.configure(cfg.observability);
        {
            std::lock_guard<std::mutex> lock(poolCollectorLease_->mutex);
            poolCollectorLease_->owner = this;
        }
        services_->observability.setPoolMetricsCollector(
            [lease = poolCollectorLease_] {
                std::lock_guard<std::mutex> lock(lease->mutex);
                return lease->owner
                           ? lease->owner->allPoolStats()
                           : std::vector<common::NamedPoolStats>{};
            },
            this);

        if (!statsReporter_)
            statsReporter_ = std::make_unique<detail::StatsReporter>(services_->observability);
        statsReporter_->start(cfg.observability.stats_report,
                              [this] { return allPoolStats(); });

        if (oldHeartbeat) oldHeartbeat->stop();
        for (const auto &buffer: oldWriteBuffers) if (buffer) buffer->stop();
        oldWriteBuffers.clear();
        oldSources.clear();
        const auto drainDeadline = std::chrono::steady_clock::now() + replacementGrace;
        for (auto &kv: oldPools) {
            const auto now = std::chrono::steady_clock::now();
            kv.second->shutdown(now < drainDeadline
                                    ? std::chrono::duration_cast<std::chrono::milliseconds>(drainDeadline - now)
                                    : std::chrono::milliseconds(0));
        }
        oldPools.clear();

        return common::Status::OK();
    }

    common::Status DatabaseManager::validateGroupRefs(
        const config::DataSourceGroupConfig &cfg,
        const std::unordered_map<std::string, std::shared_ptr<ConnectionPool> > &candidates,
        const std::unordered_set<std::string> &replicaNames) const {
        if (candidates.find(cfg.primary) == candidates.end()) {
            return common::Status::error(
                common::ErrorCode::ConfigError,
                "group '" + cfg.name + "' references unknown primary '"
                + cfg.primary + "' (must be a plain datasource, not a group)");
        }
        for (const auto &replica: cfg.replicas) {
            if (candidates.find(replica.name) == candidates.end()) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + cfg.name + "' references unknown replica '"
                    + replica.name + "'");
            }
        }
        for (const auto &candidate: cfg.failover.primaries) {
            if (candidates.find(candidate) == candidates.end()) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + cfg.name
                    + "' failover.primaries references unknown datasource '"
                    + candidate + "' (must be a plain datasource, not a group)");
            }
            if (replicaNames.find(candidate) != replicaNames.end()) {
                SQLCONDUIT_LOG_WARN("group [" + cfg.name + "] failover candidate '"
                    + candidate
                    + "' is also configured as a read replica; make sure it is"
                    " writable when promoted");
            }
        }
        return common::Status::OK();
    }

    common::Status DatabaseManager::checkLeafNotInUse_Unused(const std::string &leafName) const {
        (void) leafName;
        return common::Status::OK();
    }

    common::Status DatabaseManager::buildSingleDataSource(
        const config::DataSourceConfig &dsc,
        const config::PoolConfig &poolCfg,
        const config::RetryConfig &retry,
        const config::CircuitBreakerConfig &circuit,
        const config::CursorConfig &cursor,
        std::shared_ptr<IRateLimiter> rateLimiter,
        const std::unordered_set<std::string> &replicaNames,
        bool,
        std::shared_ptr<ConnectionPool> &outPool,
        std::shared_ptr<DataSource> &outSource) {
        if (dsc.name.empty()) {
            return common::Status::error(common::ErrorCode::ConfigError,
                                         "datasource name must not be empty");
        }
        auto drv = drivers_.create(dsc.type);
        if (!drv) drv = driver::DriverRegistry::instance().create(dsc.type);
        if (!drv) {
            return common::Status::error(common::ErrorCode::UnknownDriver,
                                         "unknown datasource type: '" + dsc.type
                                         + "' (name=" + dsc.name
                                         + "). Register it on this Client and link the matching "
                                           "sqlconduit driver component");
        }
        const std::chrono::milliseconds borrowTimeout(poolCfg.borrow_timeout_ms);
        const std::chrono::milliseconds idleTimeout(poolCfg.idle_timeout_ms);
        const std::chrono::milliseconds maxLifetime(poolCfg.max_lifetime_ms);
        const std::chrono::milliseconds leakThreshold(poolCfg.leak_detection_threshold_ms);
        outPool = std::make_shared<ConnectionPool>(
            std::move(drv), dsc, poolCfg.min, poolCfg.max, borrowTimeout,
            idleTimeout, maxLifetime, leakThreshold,
            std::chrono::milliseconds(poolCfg.validation_interval_ms),
            true,
            poolCfg.enabled);
        outSource = std::shared_ptr<DataSource>(new DataSource(
            outPool, dsc.name, retry, circuit, std::move(rateLimiter),
            false,
            replicaNames.find(dsc.name) != replicaNames.end(), services_));
        outSource->applyCursorConfig(cursor);
        outSource->driverType_ = dsc.type;
        SQLCONDUIT_LOG_INFO("datasource registered: " + dsc.describe()
            + (poolCfg.enabled ? "" : " (pooling disabled)"));
        return common::Status::OK();
    }

    common::Status DatabaseManager::buildSingleDataSourceGroup(
        const config::DataSourceGroupConfig &group,
        const config::PoolConfig &,
        const GroupOptions &opts,
        const std::unordered_map<std::string, std::shared_ptr<DataSource> > &sources,
        const std::unordered_set<std::string> &,
        std::vector<std::shared_ptr<WriteBuffer> > &outBuffers,
        std::shared_ptr<DataSource> &outSource) {
        if (group.name.empty()) {
            return common::Status::error(common::ErrorCode::ConfigError,
                                         "group name must not be empty");
        }
        if (group.read_only && group.failover.write_buffer.enabled) {
            return common::Status::error(
                common::ErrorCode::ConfigError,
                "group '" + group.name
                + "' is read_only but enables failover.write_buffer;"
                " a read-only group never writes");
        }
        const auto primaryIt = sources.find(group.primary);
        if (primaryIt == sources.end()) {
            return common::Status::error(
                common::ErrorCode::ConfigError,
                "group '" + group.name + "' references unknown primary '"
                + group.primary + "'");
        }
        std::vector<std::shared_ptr<DataSource> > weightedReplicas;
        weightedReplicas.reserve(group.replicas.size());
        for (const auto &replica: group.replicas) {
            const auto replicaIt = sources.find(replica.name);
            if (replicaIt == sources.end()) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + group.name + "' references unknown replica '"
                    + replica.name + "'");
            }
            for (int i = 0; i < replica.weight; ++i)
                weightedReplicas.push_back(replicaIt->second);
        }
        std::vector<std::shared_ptr<DataSource> > failoverPrimaries;
        if (!group.failover.primaries.empty()) {
            failoverPrimaries.push_back(primaryIt->second);
            std::unordered_set<std::string> seenCandidates{group.primary};
            for (const auto &candidateName: group.failover.primaries) {
                if (!seenCandidates.insert(candidateName).second) continue;
                const auto candidateIt = sources.find(candidateName);
                if (candidateIt == sources.end()) {
                    return common::Status::error(
                        common::ErrorCode::ConfigError,
                        "group '" + group.name
                        + "' failover.primaries references unknown datasource '"
                        + candidateName + "' (must be a plain datasource, not a group)");
                }
                failoverPrimaries.push_back(candidateIt->second);
            }
        }
        std::shared_ptr<WriteBuffer> writeBuffer;
        if (group.failover.write_buffer.enabled) {
            SQLCONDUIT_LOG_WARN("group [" + group.name
                + "] volatile write buffer enabled: Buffered means accepted, not "
                "committed; process failure may lose writes and replay may duplicate them");
            WriteBuffer::Config wbc;
            wbc.enabled = true;
            wbc.max_queue = group.failover.write_buffer.max_queue;
            wbc.ttl_ms = group.failover.write_buffer.ttl_ms;
            wbc.flush_interval_ms = group.failover.write_buffer.flush_interval_ms;
            writeBuffer = std::make_shared<WriteBuffer>(wbc);
            outBuffers.push_back(writeBuffer);
        }
        outSource = std::shared_ptr<DataSource>(new DataSource(
            group.name, primaryIt->second, std::move(weightedReplicas),
            std::chrono::milliseconds(group.read_after_write_ms),
            group.fallback_to_primary,
            opts.rate_limiter,
            group.read_only,
            std::move(failoverPrimaries),
            group.failover.require_healthy,
            writeBuffer,
            services_));
        outSource->applyCursorConfig(opts.cursor);
        outSource->shadowName_ = group.shadow;
        outSource->driverType_ = primaryIt->second->driverType_;
        SQLCONDUIT_LOG_INFO("datasource group registered: " + group.name
            + " primary=" + group.primary
            + (group.read_only ? " (read-only)" : "")
            + (group.failover.primaries.empty()
                ? ""
                : " failover=" + std::to_string(
                    group.failover.primaries.size()) + " candidate(s)")
            + (writeBuffer ? " write-buffer=on" : "")
            + (group.shadow.empty() ? "" : " shadow=" + group.shadow));
        return common::Status::OK();
    }

    common::Status DatabaseManager::resolveShadows() {
        std::lock_guard<std::mutex> lk(mtx_);
        std::unordered_set<std::string> groupNames;
        for (const auto &kv: datasources_) {
            if (kv.second && kv.second->primary_) groupNames.insert(kv.first);
        }
        for (const auto &kv: datasources_) {
            const auto &ds = kv.second;
            if (!ds || ds->shadowName_.empty()) continue;
            const auto &name = ds->shadowName_;
            const auto it = datasources_.find(name);
            if (it == datasources_.end() || !it->second) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + ds->name_ + "' references unknown shadow '"
                    + name + "'");
            }
            if (groupNames.find(name) != groupNames.end()) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + ds->name_ + "' shadow '" + name
                    + "' is a group; shadow target must be a plain datasource");
            }
            if (it->second == ds->primary_) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + ds->name_ + "' shadow '" + name
                    + "' is the group's primary; self-shadowing is rejected");
            }
            for (const auto &replica: ds->replicas_) {
                if (replica && replica == it->second) {
                    return common::Status::error(
                        common::ErrorCode::ConfigError,
                        "group '" + ds->name_ + "' shadow '" + name
                        + "' is a replica of the group; self-shadowing is rejected");
                }
            }
            ds->shadow_ = it->second;
        }
        return common::Status::OK();
    }

    void DatabaseManager::setDefaultRateLimiter(std::shared_ptr<IRateLimiter> limiter) noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        defaultRateLimiter_ = std::move(limiter);
        for (const auto &entry: datasources_) {
            if (entry.second && entry.second->inheritsDefaultRateLimiter_)
                std::atomic_store(&entry.second->rateLimiter_, defaultRateLimiter_);
        }
    }

    common::Status DatabaseManager::addDataSource(const config::DataSourceConfig &cfg,
                                                  const DataSourceOptions &opts) {
        if (cfg.name.empty()) {
            return common::Status::error(common::ErrorCode::ConfigError,
                                         "datasource name must not be empty");
        }
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (pools_.find(cfg.name) != pools_.end() ||
                datasources_.find(cfg.name) != datasources_.end()) {
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "datasource name already exists: " + cfg.name);
            }
        }
        config::PoolConfig runtimePool;
        runtimePool.min = 1;
        runtimePool.max = 32;
        runtimePool.borrow_timeout_ms = 30000;
        runtimePool.idle_timeout_ms = 600000;
        runtimePool.max_lifetime_ms = 1800000;
        runtimePool.leak_detection_threshold_ms = 30000;
        runtimePool.validation_interval_ms = 30000;
        runtimePool.enabled = true;

        const std::unordered_set<std::string> emptyReplicaNames;
        std::shared_ptr<ConnectionPool> pool;
        std::shared_ptr<DataSource> source;
        std::shared_ptr<IRateLimiter> limiter = opts.rate_limiter;
        if (!limiter) {
            std::lock_guard<std::mutex> lk(mtx_);
            limiter = defaultRateLimiter_;
        }
        if (const auto st = buildSingleDataSource(
            cfg, runtimePool, opts.retry, opts.circuit_breaker, opts.cursor,
            std::move(limiter),
            emptyReplicaNames, opts.attach_heartbeat, pool, source); !st.ok())
            return st;
        source->inheritsDefaultRateLimiter_ = !opts.rate_limiter;
        source->readOnly_ = opts.read_only;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (pools_.find(cfg.name) != pools_.end() ||
                datasources_.find(cfg.name) != datasources_.end()) {
                pool->shutdown(std::chrono::milliseconds(0));
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "datasource name already exists: " + cfg.name);
            }
            pools_[cfg.name] = pool;
            datasources_[cfg.name] = source;
            if (opts.attach_heartbeat && heartbeat_) heartbeat_->addPool(pool);
        }
        return common::Status::OK();
    }

    common::Status DatabaseManager::removeDataSource(const std::string &name,
                                                     const std::chrono::milliseconds grace) {
        std::shared_ptr<ConnectionPool> poolToShutdown;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (pools_.find(name) == pools_.end()) {
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "datasource not found: " + name);
            }
            if (name == defaultName_) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "datasource '" + name + "' is the current default and cannot be removed");
            }
            for (const auto &kv: datasources_) {
                const auto &candidate = kv.second;
                if (!candidate || candidate->name() == name) continue;
                if (candidate->primary_) {
                    if (candidate->primary_->name() == name) {
                        return common::Status::error(
                            common::ErrorCode::ConfigError,
                            "datasource '" + name + "' is still referenced by group '"
                            + candidate->name() + "' as primary (remove the group first)");
                    }
                    for (const auto &replica: candidate->replicas_) {
                        if (replica && replica->name() == name) {
                            return common::Status::error(
                                common::ErrorCode::ConfigError,
                                "datasource '" + name + "' is still referenced by group '"
                                + candidate->name() + "' as replica (remove the group first)");
                        }
                    }
                    for (const auto &fp: candidate->failoverPrimaries_) {
                        if (fp && fp->name() == name) {
                            return common::Status::error(
                                common::ErrorCode::ConfigError,
                                "datasource '" + name + "' is still referenced by group '"
                                + candidate->name()
                                + "' as failover candidate (remove the group first)");
                        }
                    }
                    if (candidate->shadow_ && candidate->shadow_->name() == name) {
                        return common::Status::error(
                            common::ErrorCode::ConfigError,
                            "datasource '" + name + "' is still referenced by group '"
                            + candidate->name()
                            + "' as shadow (remove the group first)");
                    }
                }
            }
            poolToShutdown = std::move(pools_.at(name));
            pools_.erase(name);
            datasources_.erase(name);
        }
        if (poolToShutdown) {
            poolToShutdown->shutdown(grace);
        }
        SQLCONDUIT_LOG_INFO("datasource removed: " + name);
        return common::Status::OK();
    }

    common::Status DatabaseManager::addGroup(const config::DataSourceGroupConfig &cfg,
                                             const GroupOptions &opts) {
        if (cfg.name.empty()) {
            return common::Status::error(common::ErrorCode::ConfigError,
                                         "group name must not be empty");
        }
        std::vector<std::shared_ptr<WriteBuffer> > stagedBuffers;
        std::shared_ptr<DataSource> source;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            GroupOptions effectiveOpts = opts;
            if (!effectiveOpts.rate_limiter) effectiveOpts.rate_limiter = defaultRateLimiter_;
            if (pools_.find(cfg.name) != pools_.end() ||
                datasources_.find(cfg.name) != datasources_.end()) {
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "group name already exists: " + cfg.name);
            }
            if (!cfg.failover.primaries.empty() && !opts.acknowledge_external_fencing) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + cfg.name
                    + "' configures automatic write failover without acknowledging "
                    "external fencing");
            }
            if (cfg.failover.write_buffer.enabled && !opts.acknowledge_data_loss_and_duplicates) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + cfg.name
                    + "' enables volatile write buffering without acknowledging data-loss "
                    "and duplicate-replay risk");
            }
            if (const auto st = validateGroupRefs(cfg, pools_, {}); !st.ok())
                return st;
            if (const auto st = buildSingleDataSourceGroup(
                cfg, {}, effectiveOpts, datasources_, {},
                stagedBuffers, source); !st.ok())
                return st;
            source->inheritsDefaultRateLimiter_ = !opts.rate_limiter;
            for (const auto &replica: cfg.replicas) {
                const auto it = datasources_.find(replica.name);
                if (it != datasources_.end() && it->second)
                    it->second->readReplica_.store(true, std::memory_order_release);
            }
            datasources_[cfg.name] = source;
            for (auto &buffer: stagedBuffers) writeBuffers_.push_back(buffer);
        }
        if (!stagedBuffers.empty()) {
            try {
                for (auto &buffer: stagedBuffers) {
                    if (buffer) buffer->start();
                }
            } catch (...) {
                std::lock_guard<std::mutex> lk(mtx_);
                datasources_.erase(cfg.name);
                for (auto &buffer: stagedBuffers) {
                    if (buffer) buffer->stop();
                    writeBuffers_.erase(std::remove(writeBuffers_.begin(),
                                                    writeBuffers_.end(), buffer),
                                        writeBuffers_.end());
                }
                return common::Status::error(common::ErrorCode::Unknown,
                                             "write buffer start failed");
            }
        }
        if (const auto rs = resolveShadows(); !rs.ok()) {
            std::lock_guard<std::mutex> lk(mtx_);
            datasources_.erase(cfg.name);
            for (auto &buffer: stagedBuffers) {
                if (buffer) buffer->stop();
                writeBuffers_.erase(std::remove(writeBuffers_.begin(),
                                                writeBuffers_.end(), buffer),
                                    writeBuffers_.end());
            }
            return rs;
        }
        return common::Status::OK();
    }

    common::Status DatabaseManager::removeGroup(const std::string &name,
                                                const std::chrono::milliseconds grace) {
        (void) grace;
        std::shared_ptr<WriteBuffer> bufferToStop;
        bool wasGroup = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            const auto it = datasources_.find(name);
            if (it == datasources_.end()) {
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "group not found: " + name);
            }
            if (pools_.find(name) != pools_.end()) {
                return common::Status::error(common::ErrorCode::ConfigError,
                                             "datasource '" + name
                                             + "' is not a group (use removeDataSource)");
            }
            if (name == defaultName_) {
                return common::Status::error(
                    common::ErrorCode::ConfigError,
                    "group '" + name + "' is the current default and cannot be removed");
            }
            bufferToStop = it->second->writeBuffer_;
            wasGroup = true;
            datasources_.erase(it);
            for (auto &entry: datasources_) {
                if (entry.second && !entry.second->primary_)
                    entry.second->readReplica_.store(false, std::memory_order_release);
            }
            for (const auto &entry: datasources_) {
                const auto &group = entry.second;
                if (!group || !group->primary_) continue;
                for (const auto &replica: group->replicas_) {
                    if (replica)
                        replica->readReplica_.store(true, std::memory_order_release);
                }
            }
            if (bufferToStop) {
                writeBuffers_.erase(std::remove(writeBuffers_.begin(),
                                                writeBuffers_.end(), bufferToStop),
                                    writeBuffers_.end());
            }
        }
        if (wasGroup && bufferToStop) bufferToStop->stop();
        SQLCONDUIT_LOG_INFO("datasource group removed: " + name);
        return common::Status::OK();
    }

    std::shared_ptr<DataSource> DatabaseManager::getDataSource(const std::string &name) {
        std::lock_guard<std::mutex> lk(mtx_);
        const auto it = datasources_.find(name);
        if (it == datasources_.end()) return nullptr;
        return it->second;
    }

    std::shared_ptr<DataSource> DatabaseManager::getDefault() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (defaultName_.empty()) return nullptr;
        const auto it = datasources_.find(defaultName_);
        if (it == datasources_.end()) return nullptr;
        return it->second;
    }

    void DatabaseManager::shutdown(const std::chrono::milliseconds grace) {
        if (statsReporter_) statsReporter_->stop();
        services_->observability.clearPoolMetricsCollector(this);
        if (poolCollectorLease_) {
            std::lock_guard<std::mutex> lock(poolCollectorLease_->mutex);
            poolCollectorLease_->owner = nullptr;
        }

        std::unordered_map<std::string, std::shared_ptr<ConnectionPool> > oldPools;
        std::unordered_map<std::string, std::shared_ptr<DataSource> > oldSources;
        std::vector<std::shared_ptr<WriteBuffer> > oldWriteBuffers;
        std::unique_ptr<HeartbeatManager> oldHeartbeat;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            oldHeartbeat = std::move(heartbeat_);
            oldPools = std::move(pools_);
            oldSources = std::move(datasources_);
            oldWriteBuffers = std::move(writeBuffers_);
            defaultName_.clear();
        }
        if (oldHeartbeat) oldHeartbeat->stop();
        for (const auto &buffer: oldWriteBuffers) if (buffer) buffer->stop();
        oldWriteBuffers.clear();
        oldSources.clear();
        const auto drainDeadline = std::chrono::steady_clock::now() + grace;
        for (auto &kv: oldPools) {
            const auto now = std::chrono::steady_clock::now();
            kv.second->shutdown(now < drainDeadline
                                    ? std::chrono::duration_cast<std::chrono::milliseconds>(drainDeadline - now)
                                    : std::chrono::milliseconds(0));
        }
        oldPools.clear();
    }

    size_t DatabaseManager::dataSourceCount() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return datasources_.size();
    }

    std::vector<common::DataSourceDiagnostics> DatabaseManager::diagnostics() const {
        std::lock_guard<std::mutex> lock(mtx_);
        std::vector<common::DataSourceDiagnostics> out;
        out.reserve(datasources_.size());
        for (const auto &entry : datasources_) out.push_back(entry.second->diagnostics());
        std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) { return a.name < b.name; });
        return out;
    }

    std::vector<NamedPoolStats> DatabaseManager::allPoolStats() const {
        std::vector<NamedPoolStats> result;
        std::lock_guard<std::mutex> lk(mtx_);
        result.reserve(pools_.size());
        for (const auto &[fst, snd]: pools_)
            result.push_back(NamedPoolStats{fst, snd->stats()});
        std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) {
            return a.dataSource < b.dataSource;
        });
        return result;
    }
}
