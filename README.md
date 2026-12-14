# UP-RecSys-Demo：C++17 UP 主推荐与关注页策略服务

对标内容社区关注页与 UP 主推荐场景的端到端 C++17 推荐服务，采用 **原生 C++17 + SQLite C API + WinSock2 固定线程池 HTTP 服务** 实现，覆盖多路召回、硬过滤零泄漏保障、多目标排序、多样性打散、可解释推荐理由、离线 A/B 实验统计（用户聚类 Delta Method + SRM 检验）与单变量消融评估。

## 系统架构

```mermaid
flowchart LR
    Req["HTTP GET /recommend (user_id, limit, debug, ab)"] --> Parser["请求解析 (8KB 请求头上限 / 431 / 严格参数校验)"]
    Parser --> Pool["固定线程池 + 256 有界队列 (满队/超时 503 背压)"]
    Pool --> AB["FNV-1a 64-bit 确定性 A/B 分流"]
    AB --> Recall["4 路召回 (二度图 / 标签倒排 / 热门 / 新 UP 冷启动)"]
    Recall --> Filter["硬过滤 0 泄漏 (已关注 / status=0 / 近期曝光 / 会话去重)"]
    Filter --> Rank["多目标线性加权打分 + 亲和度门控冷启动"]
    Rank --> Rerank["分区打散 + 约束感知冷启补位 + 单桥精确同好理由"]
    Rerank --> Resp["JSON 返回 + 分片 Trace 缓存 (/trace 反查)"]
    Resp --> SQL["SQLite WAL 原子发布 -> SQL 稽核 & Delta Method A/B 报告"]
```

## 环境要求

- **操作系统**：Windows 10 / 11（64 位）
- **C++ 编译器**：Visual Studio Build Tools（MSVC C++17，构建脚本通过 `vswhere.exe` 或环境变量 `VCVARS_BAT` 自动发现）
- **SQLite C 库**：支持通过环境变量 `SQLITE_ROOT` 指定包含 `include/lib/bin` 的目录，或自动探测本机 Conda `Library` 目录
- **Python 3**：用于生成模拟业务数据（`scripts/generate_data.py`）与执行仓库自动化门禁（`scripts/check_repo.py`）

## 快速上手与使用说明

### 1. 生成模拟数据库（仓库已内置 `data/recsys.db`，如需重置可重新运行）

```powershell
python scripts\generate_data.py
```

### 2. 一键编译服务与测试程序

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

如本机未安装 Conda 或需自定义依赖路径，可先指定环境变量再编译：

```powershell
$env:SQLITE_ROOT = "C:\path\to\sqlite"
$env:VCVARS_BAT  = "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

### 3. 启动本地 HTTP 推荐服务

```powershell
.\bin\up_recsys.exe --mode serve --db data\recsys.db --port 18080
```

> 若默认端口被占用，更换 `--port` 参数即可（按 `Ctrl + C` 优雅停机）。

启动后可直接在浏览器或通过 `curl` 访问以下接口：

| 接口 | 说明 | 示例 |
| :--- | :--- | :--- |
| `GET /health` | 服务健康状态、线程池队列与统计信息 | `http://127.0.0.1:18080/health` |
| `GET /recommend` | 获取指定用户的 Top-K UP 主推荐结果 | `http://127.0.0.1:18080/recommend?user_id=1&limit=6&debug=1` |
| `GET /recommend`（强制分组） | 对比同一用户在对照组与实验组的推荐差异 | `http://127.0.0.1:18080/recommend?user_id=1&limit=6&debug=1&ab=treatment` |
| `GET /trace` | 按 `trace_id` 回溯召回量、过滤明细与打分拆解 | `http://127.0.0.1:18080/trace?trace_id=<返回的trace_id>` |

查询参数说明：
- `user_id`：必填正整数（默认样本库覆盖 `1`–`500`，传入未知 ID 自动触发新用户冷启动兜底）
- `limit`：可选返回条数（默认 `6`，范围 `1`–`50`）
- `debug`：`1` 时返回完整 `score_breakdown`、各路 `recall_counts` 与 `filter_sample`
- `ab`：可选 `control` / `treatment`，省略时按 `user_id` 做 FNV-1a 确定性 50/50 分流

### 4. 其他常用 CLI 模式

```powershell
# 单次命令行推荐演示（直接输出 JSON）
.\bin\up_recsys.exe --mode demo --db data\recsys.db --user 1 --limit 6

# 内存推荐引擎多线程并发压测
.\bin\up_recsys.exe --mode bench --db data\recsys.db --threads 8 --requests 16000

# 端到端 HTTP 服务端并发压测
.\bin\up_recsys.exe --mode bench-http --db data\recsys.db --port 18088 --http-requests 900

# 跑完整离线 A/B 模拟（WAL 原子落库 + 消融实验 + 双压测）并更新实验报告
.\bin\up_recsys.exe --mode simulate-ab --db data\recsys.db --report docs\ab_experiment_report.md --rounds 6 --threads 8 --requests 16000 --http-requests 900
```

### 5. 运行单元测试与全量校验门禁

```powershell
# 运行 22 个测试套件（76 项 C++ 自动化单元测试）
.\bin\test_recsys.exe data\recsys.db

# 一键运行全部 7 项仓库校验（静态规范、模块边界、编译、单测、SQL 稽核）
python scripts\check_repo.py
```

## 核心指标与验收结果

- **单元测试**：22 个测试套件共 **76 passed, 0 failed**（覆盖分流均衡、硬过滤 0 泄漏、顺序无关归因、高阶桥接去重、SQLite WAL 原子发布与跨表快照隔离、HTTP 拆包/431/503 背压、Delta Method 边界情形等）。
- **0-泄漏保障**：独立 SQL 实时查库核验已关注漏过滤 = **0**、异常 UP（`status=0`）泄漏 = **0**、同实验期重复 `(user_id, creator_id)` 曝光 = **0**。
- **推荐理由核验**：全库 500 用户实测 **1,906 条带人数单桥推荐理由 0 误差**。
- **实测性能（8 线程，MSVC `/O2`）**：
  - 内存引擎直接压测（16,000 请求）：**~18,794 req/s，P50 = 0.35 ms，P99 = 1.54 ms**
  - 端到端 HTTP 压测（8 工作线程 + 256 队列，900 TCP/HTTP 请求）：**~6,885 req/s，P50 = 0.75 ms，P99 = 2.05 ms，0 失败**

## 目录导航

- `src/`：核心 C++17 服务源码（`models.h`、`data_store.*`、`recall.*`、`ranker.*`、`recsys_service.*`、`ab_eval.*`、`http_server.*`、`main.cpp`）
- `tests/test_recsys.cpp`：22 套 76 项 C++ 自动化单元测试
- `sql/schema.sql`、`sql/analytics_queries.sql`：建表 DDL 与 6 条排障/实验分析 SQL
- `scripts/generate_data.py`、`scripts/check_repo.py`：模拟数据生成与仓库自动化校验脚本
- `docs/ab_experiment_report.md`：离线 A/B 实验、单变量消融与并发压测报告
- `docs/acceptance_criteria.md`：功能、数据与性能验收标准
- `docs/repo_spec.md`：仓库目录职责、模块调用边界与工程协作规范
