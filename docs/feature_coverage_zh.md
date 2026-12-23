# 功能覆盖与后续演进计划

1.3 开发新增[类型化分批读取、Keyset 续页与分页执行策略](read_api_1.3_zh.md)，
配套共享实库用例和可重复的读取/并发资源探针。
另有共享预算、可提前停止及断点续读的自动 Keyset 同步/异步遍历。
四驱动本次实测结果见[验收记录](read_validation_1.3.md)。

当前开发改动已通过 Oracle/OCI 23.26.4 的 126 项实库检查，并完成大结果与并发分页资源测量，
见 [Oracle 验收记录](oracle_validation.md)。该记录适用于 v1.2.0 之后的开发改动。

1.2 新增直接返回实体/标量/单列、Session/Builder 简写、成员指针 CRUD Builder、
一行实体注册、映射宏、命名参数、类型化分页与可选总数统计、
完成回调式异步映射、单次超时/取消及配置初始化/重载预览，
用法见[简化查询 API](query_api_zh.md)。这些新增能力已有本地单元与 Sanitizer 验证，
不代表重新完成了真实驱动验收；这些新增能力需要 1.2 或更新版本。

> [English](feature_coverage.md)

本文跟踪 SQLConduit 1.x 的当前能力（含上方 1.3 开发改动），分别回答三个问题：功能是否已经实现、验证范围有
多大、后续工作属于已排期还是仅在评估。具体版本仍以对应的
CHANGELOG 为准，每个发布版本都应复核本文。

## 状态定义

| 状态 | 含义 |
| --- | --- |
| **已实现 / 已验证** | 已通过文档化 API 提供，并有单测/契约测试和适用的实库集成测试 |
| **已实现 / 扩大验证中** | 当前可用，但仍在扩大跨版本、异常、压力或平台验证矩阵 |
| **进行中** | 正在执行测试、加固或实现，尚未提升到下一状态 |
| **已排期** | 已接受进入后续 1.x 迭代；进入 milestone 前不承诺具体版本日期 |
| **评估中** | 正在研究设计或厂商能力，不构成交付承诺 |
| **不在范围** | 项目明确不准备提供 |

`CompatibilityFallback` 是已经实现并受支持的执行模式，不等于假装完成 native 异步。只有
驱动真正以非阻塞方式启动操作时才报告 `Native`，其他 future 操作会明确报告 fallback，并
继续受到队列、超时和统计约束。

## 1.0 功能覆盖

### 运行时与数据访问

| 功能 | 状态 | 当前覆盖与边界 |
| --- | --- | --- |
| 实例化 `Client` 生命周期 | **已实现 / 已验证** | 驱动注册、初始化/热加载、move-only 所有权、优雅关闭、实例状态隔离 |
| 同步查询与执行 | **已实现 / 已验证** | 默认/指定数据源、原生参数绑定、结构化状态与错误码 |
| Session 与事务 | **已实现 / 已验证** | 固定连接、事务选项、提交/回滚、保存点、异常安全回滚 |
| 连接池 | **已实现 / 已验证** | min/max、借出超时、健康检查、空闲/寿命回收、泄漏告警、同步/异步等待者 |
| 预编译语句 | **已实现 / 已验证** | 每连接透明 LRU 缓存和 Session 显式句柄 |
| 批处理 | **已实现 / 已验证** | 原子契约、逐项精确结果、厂商快速路径与安全事务 fallback |
| 游标 | **已实现 / 已验证** | PostgreSQL 服务端游标、MySQL 非缓冲读取、ODBC 游标、Oracle OCI 前向游标 |
| `queryEach` 行回调 | **已实现 / 已验证** | 支持提前停止和行数统计，底层行为按驱动实现 |
| 生成键 | **已实现 / 扩大验证中** | 公共返回契约已统一；SQL Server 仍需调用方显式提供 `OUTPUT` SQL |
| 大字段与 LOB 输入 | **已实现 / 扩大验证中** | 文本/二进制参数入口和驱动 LOB 路径；`StreamSource` 当前进入驱动前仍会缓冲 |
| 多结果集与存储过程 | **已实现 / 扩大验证中** | 统一 `queryAll`/`call` 契约，OUT/INOUT 和结果集能力由数据库决定 |

### 配置、SQL 与映射

| 功能 | 状态 | 当前覆盖与边界 |
| --- | --- | --- |
| JSON/YAML 配置 | **已实现 / 已验证** | 共用版本化 Schema，严格字段/类型/范围/引用校验，环境变量密码 |
| 错误契约 | **已实现 / 已验证** | `ErrorCode` 数值冻结，尽可能保留 SQLSTATE/驱动上下文，配置错误包含路径和分类 |
| 可移植 SQL Builder | **已实现 / 已验证** | 安全 CRUD、标识符引用、稳定参数顺序、全表更新/删除保护 |
| 任意 SQL/方言能力 | **已实现 / 已验证** | JOIN、锁、Upsert、表达式和存储过程继续使用调用方显式 SQL |
| 实体映射 | **已实现 / 已验证** | 手工声明字段、读写辅助、严格转换，可空列使用 `std::optional<T>` |
| 扩展值类型 | **已实现 / 扩大验证中** | Decimal、日期时间、UUID、JSON、Blob，以及 PostgreSQL/Oracle 专用类型 |
| 脚本、Routine、Index 工具 | **已实现 / 扩大验证中** | 提供生命周期和脚本执行工具，Routine body 仍由调用方编写方言 SQL |

### 韧性、路由与治理

| 功能 | 状态 | 当前覆盖与边界 |
| --- | --- | --- |
| 重试与幂等声明 | **已实现 / 已验证** | 只重试 retryable 错误、退避抖动、显式幂等声明、写重试默认关闭 |
| 熔断与限流 | **已实现 / 已验证** | 内置策略和自定义限流扩展点 |
| 读写组与写后读 | **已实现 / 已验证** | 权重副本、回退主库、Session 一致性窗口 |
| 主库故障切换与写缓冲 | **已实现 / 扩大验证中** | 必须确认 fencing/数据风险，不承诺 exactly-once |
| 动态数据源与组 | **已实现 / 已验证** | 运行时增删、grace period、原子发布拓扑 |
| 影子路由 | **已实现 / 扩大验证中** | 显式流量标签、不影响主结果、结果可观测 |
| SQL 审计与拦截器 | **已实现 / 已验证** | 策略闸门、前后置 hook、异常隔离、结构化执行视图 |
| 查询缓存与结果脱敏 | **已实现 / 已验证** | Client 级缓存、一致性边界、原始缓存/转换结果保护，防止跨用户泄漏 |

### 异步、观测、打包与工程能力

| 功能 | 状态 | 当前覆盖与边界 |
| --- | --- | --- |
| Future 异步 API | **已实现 / 已验证** | 查询、写入、生成键、逐行、批量、多结果集、事务，且有有界背压 |
| 异步连接借用与 deadline | **已实现 / 已验证** | 等连接不占 worker，主动池等待/读超时，忙连接隔离 |
| PostgreSQL native 异步 | **已实现 / 已验证** | 合格叶子 query/execute 走共享 libpq socket reactor |
| MySQL native 异步 | **已实现 / 扩大验证中** | 受支持客户端的无参数单语句路径；prepared 路径 fallback |
| ODBC/Oracle native 异步 | **已实现 / 扩大验证中** | OCI nonblocking 与 Microsoft ODBC Driver 18 轮询均已过实库；FreeTDS 能力探测选择 fallback |
| 异步拓扑状态机 | **已实现 / 已验证** | 查询/执行组、重试、缓存、副本/主库回退、带 fencing 的写故障转移和影子路由可保留合格叶子的 native I/O |
| 日志、Observer、慢 SQL、池指标 | **已实现 / 已验证** | Client 级观测、指纹、采样/脱敏、有界聚合 |
| Prometheus | **已实现 / 已验证** | 指标/类型/标签契约冻结，高基数指纹有硬上限；HTTP server 由应用提供 |
| 性能基准 | **已实现 / 扩大验证中** | 覆盖连接借还、绑定、映射、批量、游标、关闭日志；历史回归自动化待排期 |
| 组件化安装 | **已实现 / 已验证** | Core/MySQL/PostgreSQL/ODBC/Oracle 独立静态目标，验证 CMake/pkg-config 消费 |
| 发布完整性 | **已实现 / 已验证** | SHA-256、SPDX SBOM、构建来源证明、关键 Action 固定、发布检查表 |

## 驱动覆盖矩阵

| 能力 | MySQL | PostgreSQL | ODBC / SQL Server | Oracle OCI |
| --- | --- | --- | --- | --- |
| 参数绑定/类型转换 | 已验证 | 已验证 | 已验证，含 Unicode 路径 | 已验证，含标量/LOB |
| 事务/保存点 | 已验证 | 已验证 | 已验证 | 已验证 |
| Prepared 复用 | 已验证 | 已验证 | 已验证 | 已验证 |
| 原子批量 | 分块快速路径 + fallback | Pipeline + fallback | 参数数组 + fallback | Array DML + fallback |
| 游标 | 非缓冲 | 服务端 | 原生 ODBC | OCI 前向 |
| Native async query/execute | 部分合格路径 | 合格叶子路径 | 能力门控轮询；FreeTDS fallback | 合格 OCI nonblocking 路径 |
| Future fallback | 已验证 | 已验证 | 已验证 | 已验证 |
| 实库发布验证 | 自动，含 macOS | 自动，含 macOS | Linux FreeTDS/Driver 18；Windows LocalDB 2022/Microsoft ODBC 实库门禁 | OCI 环境手工验证 |

1.0.0 发布验证通过 MySQL 8.4.11（181 项）、PostgreSQL 18.6（321 项）、
SQL Server 2022 + unixODBC/FreeTDS（79 项），以及 Oracle Database Free + OCI 23.26.3
（85 项）。数量只是当前快照，不属于兼容契约。平台和客户端矩阵见
[版本支持](../SUPPORT.md)，精确排除项见[已知限制](known_limitations.md)。

1.0.1 验证通过了 SQL Server 2022 + FreeTDS fallback（116 项）、Microsoft ODBC
Driver 18 native 轮询（123 项），以及 Oracle Database Free + OCI native/fallback（119 项）。
新增覆盖包括并发、deadline、取消、取消后连接复用、多字节文本和大 LOB/二进制值。

## 正在扩大验证的内容

下列功能已经实现，当前工作重点是增加测试和加固，而不是重新设计公共入口：

- 网络中断、取消失败、重连、池耗尽和关闭竞争；
- 长时间并发、反复 reload、游标遗弃和 prepared cache 淘汰；
- 四种驱动的大体积、多字节、二进制参数及批量中途失败；
- MySQL native async 在 Oracle MySQL 与兼容 MariaDB 客户端版本间的差异；
- ODBC Unicode、参数数组和取消在 FreeTDS/Microsoft ODBC Driver 上的差异；
- Oracle LOB、隐式结果、Array DML fallback 和 OCI 客户端版本组合；
- 持续扩展已通过的 macOS MySQL/PostgreSQL、Windows LocalDB/Microsoft ODBC 实库组合；
- Benchmark 历史、方差控制和跨版本性能回归阈值。

## 后续 1.x 迭代方向

以下按优先级排序；只有进入 release milestone 后才确定具体版本和日期。

| 工作项 | 状态 | 规划阶段 | 保持冻结入口的方式 |
| --- | --- | --- | --- |
| 故障注入与四驱动测试扩展 | **进行中** | 1.0.x 加固 | 只增加测试并在现有契约后修复 |
| 依赖/安装诊断与配置工具 | **已实现，验证扩展中** | 1.1.0 | 离线 CLI、运行时快照、已安装组件信息及本地 Conan Core 配方 |
| 历史性能回归门禁 | **已实现** | 1.1.0 | 同机配对比较、噪声检查及 JSON/Markdown 历史报告 |
| 分配、连接池竞争、批量和游标优化 | **已排期** | 贯穿 1.x 逐步交付 | 保持现有方法和结果语义 |
| `StreamSource` 增量消费 | **已排期** | 后续 1.x | 复用当前类型和重载 |
| ODBC/Oracle native async 基线 | **已实现 / 已验证** | 1.0.1 | 复用 future API；能力门控选择模式，并覆盖取消、并发、大字段和连接复用 |
| SQL Builder 方言扩展 | **已排期** | 后续 1.x | 新增扩展类型，可移植 Builder 继续有效 |
| 可选 Tracing 适配器 | **已实现，验证扩展中** | 1.1.0 | 独立 OpenTelemetry 组件、安全属性及显式上下文捕获 |
| 可选协程适配器 | **评估中** | 未分配版本 | 在 future 上增加独立可选头 |

### A — 可靠性与采用体验

1.1 开发版的用法见[诊断说明](diagnostics_zh.md)和[包管理说明](package_managers.md)。新增
Windows LocalDB 与 macOS 实库任务属于候选版本需要运行的门禁，不能仅凭工作流定义声称已验证。

- 扩大故障注入与四库集成场景，增加升级/重连和事务结果不确定性测试；
- 改善依赖发现和错误提示，增加可维护的包管理器消费方式，但不捆绑厂商 SDK；
- 保存可复现的性能历史，并对超过约定阈值的稳定回归设置发布门禁；
- 围绕现有版本化 Schema 和错误模型增加配置检查/迁移工具；
- 补充运维排障文档和更可执行的厂商错误上下文。

### B — 吞吐与内存

- 减少参数转换、行物化、SQL 指纹和 mapping 分配；
- 扩展驱动原生批量快速路径，但保持 `executeBatch` 原子契约和事务 fallback；
- 厂商 API 允许时实现真正的增量 `StreamSource`，仍复用现有类型与重载；
- 优化游标预取和背压，不改变 `Cursor` 所有权和 fetch 语义；
- 增加缓存/连接池竞争和尾延迟基准，以测量结果驱动优化。

### C — Native 异步覆盖

- 将已完成的 Microsoft ODBC Driver 18 基线扩大到更多受支持驱动/服务端版本、Windows 实库、
  故障注入和多小时取消/并发 soak；FreeTDS 继续按能力探测走 fallback；
- 将已完成的 Oracle OCI nonblocking 基线扩大到更多受支持客户端版本及故障/soak 场景，
  临时 LOB 输入绑定保留 fallback；
- 厂商能力允许时，把带参数 MySQL 移出兼容 worker；继续扩大已完成异步拓扑状态机的故障与 soak 验证；
- 评估基于现有 future 的可选协程适配头，future 入口继续保留且不变。

### D — SQL 构造与观测

- 分页与 Keyset 已在 1.2/1.3 实现；后续通过方言扩展对象支持生成键、Upsert 和锁；可移植 Builder 不静默猜方言；
- 只有在参数顺序和标识符安全可机械验证时，才新增 JOIN/表达式组合；原始 SQL 始终保留；
- 在现有 Observer event 上增加可选 tracing/export adapter，例如 OpenTelemetry；现有指标名和
  稳定标签不改变；
- 增强 fallback 原因诊断，让生产环境能确认为什么没有进入 native/优化路径。

## 评估中，尚未承诺

- 自定义 executor 注入及 sender/receiver 集成；
- 具有 C ABI 的动态二进制驱动插件；
- 新增更多数据库驱动；
- 自动数据库 Schema 迁移规划。

项目不计划成为完整 ORM，不推断实体关系、不提供懒加载、不翻译任意 SQL 方言、不内置指标
HTTP server，也不承诺 exactly-once 写入。

## 如何保持冻结入口不变

最终规则以[公共 API 稳定性约定](api_stability.md)为准，后续迭代遵守以下限制：

- 1.x 内现有 `Client`、`Session`、`Cursor`、`Builder`、结果和状态签名继续有效；
- 新能力使用新增重载/类型或可选配置，默认值必须保持当前行为；
- Driver SPI 新增能力必须提供默认实现，1.x 内不把可选能力变成新的纯虚函数要求；
- 性能优化放在现有契约背后，native/fallback 仍通过 `AsyncMode` 和统计可见；
- 错误码数值、配置键、指标名/类型/标签不得复用或不兼容修改；
- 先弃用、后移除，不兼容删除等待 2.0；
- 无法保持语义的优化继续使用安全 fallback，或者新增显式 opt-in，不静默改变行为。

每个发布版本在能力状态发生变化时，必须同时更新本文、已知限制和发布检查表。
