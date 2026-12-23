# 有界读取与分页（1.3 开发版）

[English](read_api_1.3.md)。包含 `sqlconduit/sqlconduit.h`，或分别包含
`query_batches.h`、`query_page.h`。原有 OFFSET 分页默认行为不变。

## 类型化分批读取

```cpp
struct User { std::int64_t id; std::string name; };
SQLCONDUIT_ENTITY(User, "users", id, name)
sqlconduit::BatchOptions options;
options.batchSize = 256;
options.operation.timeout = std::chrono::seconds(30);
auto result = client.queryBatches<User>(
    "SELECT id, name FROM users WHERE id >= ? ORDER BY id", {1},
    [](const std::vector<User> &users) {
        for (const auto &user : users) { /* 处理实体 */ }
        return true; // false 表示处理完本批后停止
    }, options);
if (!result.ok()) return result.status;
// result.rows / result.batches / result.stoppedEarly
```

Client、Session 均支持 SQL＋Params、Statement、BuildResult；命名参数使用
`queryBatchesNamed<T>`，也支持 withOptions。批大小必须大于零，回调不能为空。
options.cursor 转发已有驱动游标选项，包括预取设置。帮助层同步读取、映射并逐批回调，
仅保留当前原始批次与实体批次；驱动缓冲及调用方主动保留的数据也占内存。
vector 引用仅在当前回调内有效。游标关闭前占用连接，不应在回调中再次使用当前 Session
执行命令；额外查询需要另一条连接。

正常结束、提前停止、读取/映射失败、取消及异常都会关闭游标。用户回调或映射器异常在清理后
向上传播。计数只包含成功交付的批次，后续失败不会撤销先前回调的业务效果；没有先前错误时，
关闭失败作为返回错误。超时/取消在读取及回调之间检查，不能保证立即打断同步驱动调用。
本次提供同步分批 API，不提供异步分批回调。

## Keyset 续页

```cpp
auto query = sqlconduit::sql::select<User>(sqlconduit::Dialect::Postgres)
    .orderByDesc(&User::id);
sqlconduit::KeysetOptions options;
options.pageSize = 100;
sqlconduit::common::Params after;
for (;;) {
    auto page = client.queryKeyset<User>(query, after, options);
    if (!page.ok()) return page.status;
    for (const auto &user : page.items) { /* 处理实体 */ }
    if (!page.hasNext) break;
    after = std::move(page.nextKey);
}
// 异步：client.queryKeysetAsync<User>(query, after, options).get()
```

Client 支持同步/异步，Session 支持同步；支持普通 Builder 和成员指针 TypedBuilder。
buildKeyset(after) 可生成 PageQuery，供检查或通过原有分页接口执行（不请求总数）。
结果包含 status、items、hasNext、nextKey、mode、ok()、itemsOrThrow()。

空 after 表示首页，否则值的数量、顺序、类型必须与 ORDER BY 一致。多字段支持混合升降序，
例如 `(created > ?) OR (created = ? AND id < ?)`。多读一行判断 hasNext；nextKey 取最后一条
实际返回的数据，而非探测行。空结果的 key 为空；继续前必须先检查 hasNext，空 key 会重新开始。

排序字段必须不重复、无表名前缀、出现在投影中；续页值不允许 NULL。
**任何排序字段为 NULL 的记录都会被排除，包括第一页**，建议使用 NOT NULL 字段。
排序组合必须唯一，通常最后追加主键；库无法检查数据库约束。生产环境应建立匹配排序的复合索引。
更改筛选条件、排序、租户或排序规则后不可复用旧 key。key 是普通绑定值，外部令牌的校验及
访问控制由应用负责。Keyset 不提供总数和任意页码跳转，避免深 OFFSET，但不自动创建跨请求快照。
并发修改排序字段仍可能遗漏或重复；一致快照需使用 Session 事务和合适的隔离级别。

## 分页执行策略

```cpp
sqlconduit::PageOptions options;
options.includeTotal = true;
options.execution = sqlconduit::PageExecution::Sequential;
auto pending = client.queryPageAsync<User>(query, options);
```

| 策略 | 异步数据查询与 COUNT |
| --- | --- |
| Concurrent（默认） | 同时提交，可能占用两条连接，优先降低延迟 |
| Sequential | 数据查询成功后才提交 COUNT，降低同时占用连接的需求 |

顺序策略使用完成回调串联，不增加等待线程，也不在提交线程同步借用连接，支持一个工作线程和
一个连接。数据失败/取消则跳过 COUNT；共享预算和保留的拓扑，遵守禁止兼容回退选项。
未完成的并发兄弟请求会导致保守的错误执行模式。无需总数时只执行一条查询。
同步 Client/Session 分页本来就是顺序执行；Client 顺序策略不保证复用同一物理连接，
两种策略均不保证数据和总数同一快照。需要一致性时使用 Session 事务。

## 实库与压力验证

环境与测量结果见[本次验收记录](read_validation_1.3.md)。

共享用例覆盖四驱动的分批/提前停止、混合方向复合 key、同步/异步续页、Session 和两种策略。
`scripts/read-validation.Dockerfile` 提供 MySQL/PostgreSQL/ODBC 的 SDK 验证环境；挂载仓库到
`/source`、接入测试数据库网络、提供原有 SQLCONDUIT_TEST_MYSQL_* / PG_* / ODBC_* 环境变量，
即可构建、执行全部测试及资源探针。Oracle 步骤见[验收文档](oracle_validation.md)，脚本也会运行新探针。
账号需有建表/删表权限，勿连接生产环境。

```sh
python3 scripts/read_probe_config.py /tmp/probe.json postgres
build/benchmarks/sqlconduit_read_resources /tmp/probe.json rows 10000
build/benchmarks/sqlconduit_read_resources /tmp/probe.json batches 10000
build/benchmarks/sqlconduit_read_resources /tmp/probe.json keyset 10000
build/benchmarks/sqlconduit_read_resources /tmp/probe.json pages 10000 32 4 sequential
```

构建开启 SQLCONDUIT_BUILD_BENCHMARKS 和相应驱动，探针支持 UNIX。
创建独立表、填充 1 KiB 载荷、验证返回数据并删除表；默认四连接、两个工作线程。
独立进程对比全量/分批/Keyset，分页对比 32 并发×4 轮的两种策略。
JSON 输出读取耗时、进程峰值 RSS（包含填充）、观察到的 p95/p99 完成延迟（1 ms 轮询）、
采样队列峰值及原生/回退次数。采样可能遗漏短暂峰值，本地结果不是跨机器性能承诺或 CI 门槛。
