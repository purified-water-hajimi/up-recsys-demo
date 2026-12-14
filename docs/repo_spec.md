# UP 主推荐服务 Demo 仓库工程规范

本文档定义本仓库的目录职责、模块调用边界、代码风格约束、自动化校验门禁及后续迭代的任务拆解规范。所有新增功能、策略优化与缺陷修复均须遵守本规范并通过自动化门禁校验。

---

## 1. 目录职责

| 目录 / 文件 | 唯一职责 | 禁止事项 |
| :--- | :--- | :--- |
| `src/` | 核心 C++17 推荐服务源码（模型、存储、召回、排序、线上服务、离线 A/B 评估、HTTP 服务与 CLI 入口） | 禁止存放测试代码、脚本、数据文件或文档；禁止硬编码本机绝对路径 |
| `tests/` | 独立 C++ 单元测试与回归测试（`test_recsys.cpp`） | 测试生成的临时文件必须在退出前关闭句柄并删除，严禁遗留到 `data/` |
| `scripts/` | 离线数据生成与仓库自动化门禁脚本（`generate_data.py`、`check_repo.py`） | 禁止在脚本内直接修改线上 C++ 业务逻辑或绕过单测 |
| `sql/` | 只读离线分析与质量稽核 SQL 查询集（`analytics_queries.sql`） | 禁止包含破坏性 DDL/DML（`DROP`、`DELETE`、`UPDATE`） |
| `data/` | SQLite 运行时数据库文件（`recsys.db`） | 禁止提交临时测试报告（`data/test_*`）与临时 SQLite 副本 |
| `docs/` | 技术方案、实验报告与工程规范文档 | 禁止在此目录放置可执行脚本或源码 |
| `bin/` | 编译产物（`.obj`、`.exe`、`sqlite3.dll`，由 `.gitignore` 忽略） | 禁止提交二进制产物进入 Git 历史 |
| `build.ps1` | 跨机器可移植的 Windows MSVC + SQLite 一键编译脚本 | 禁止写死个人用户名、盘符或特定 IDE 安装路径 |

---

## 2. 模块调用边界

本仓库采用**严格单向分层架构**，严禁反向依赖与跨层直连：

```mermaid
flowchart TD
    L4A["main.cpp (CLI 与压测入口)"] --> L3["recsys_service.{h,cpp} (线上推荐与 Trace)"]
    L4A --> L4B["http_server.{h,cpp} (HTTP 线程池与路由)"]
    L4A --> L1["data_store.{h,cpp} (SQLite 读写与内存索引)"]
    L4B --> L3
    L3 --> L2A["recall.{h,cpp} (AB 分流、多路召回与硬过滤)"]
    L3 --> L2B["ranker.{h,cpp} (多因子打分、打散重排与理由生成)"]
    L3 --> L2C["ab_eval.h (A/B 指标与统计模型)"]
    L3B["ab_eval.cpp (离线 A/B 模拟、Delta/SRM、消融与报告)"] --> L3
    L2A --> L1
    L2B --> L1
    L2C --> L1
    L1 --> L0["models.h (核心数据结构与枚举)"]
    L2A --> L0
    L2B --> L0
    L2C --> L0
```

### 2.1 允许与禁止规则（由 `scripts/check_repo.py` 静态强制拦截）

| 模块 | 允许包含的本地头文件 | 明确禁止 |
| :--- | :--- | :--- |
| `models.h` | 无（`[]`） | 禁止依赖任何项目内头文件、SQLite 或网络库 |
| `data_store.{h,cpp}` | `models.h`（`.cpp` 含 `data_store.h`） | **唯一允许 `#include <sqlite3.h>` 的生产模块**；禁止依赖策略层或 HTTP 层 |
| `recall.{h,cpp}` | `data_store.h`, `models.h` | 禁止包含 `sqlite3.h`、`ranker.h`、`recsys_service.h`、`ab_eval.h`、`http_server.h` |
| `ranker.{h,cpp}` | `data_store.h`, `models.h` | 禁止包含 `sqlite3.h`、`recall.h`、`recsys_service.h`、`ab_eval.h`、`http_server.h` |
| `ab_eval.h` | `data_store.h`, `models.h` | 仅定义评估与统计结构体，禁止依赖网络层 |
| `recsys_service.{h,cpp}` | `ab_eval.h`, `data_store.h`, `models.h`, `ranker.h`, `recall.h` | 禁止直接操作 SQLite 句柄或 WinSock2 套接字 |
| `ab_eval.cpp` | `recsys_service.h` | 禁止直接调用 `sqlite3_*`，写库与审计必须经由 `DataStore` 公开接口 |
| `http_server.{h,cpp}` | `recsys_service.h` | 禁止绕过 `RecSysService` 直接查库或调用 `RecallEngine` / `RankEngine` |
| `main.cpp` | `data_store.h`, `http_server.h`, `recsys_service.h` | 仅负责参数解析与模式分发，不承载核心推荐算法 |

### 2.2 冻结的对外契约（变更须单独评审）

- **HTTP 端点**：`GET /health`、`GET /recommend?user_id=&limit=&debug=&ab=`、`GET /trace?trace_id=`
- **JSON 响应字段**：`trace_id`、`user_id`、`scene`、`ab_group`、`latency_us`、`item_count`、`items`（含 `rank`、`creator_id`、`name`、`category`、`is_new_creator`、`recall_source`、`hit_sources`、`score`、`reason`、`score_breakdown`）、`debug`（含 `merged_candidates`、`filtered_count`、`rerank_swaps`、`recall_counts`、`filter_sample`）
- **SQLite 表结构**：`users`、`creators`、`follow_edges`、`interaction_logs`、`exposure_logs`
- **CLI 参数**：`--mode`（`demo` / `bench` / `bench-http` / `simulate-ab` / `serve`）、`--db`、`--report`、`--user`、`--limit`、`--port`、`--threads`、`--requests`、`--http-requests`、`--rounds`

---

## 3. 代码风格与体量约束

1. **零注释**：`src/*`、`tests/*`、`scripts/*.py`、`sql/*.sql`、`build.ps1` 保持 0 注释，用清晰的函数拆分与命名自解释。
2. **短命名（≤3 个英文词）**：所有自定义类、结构体、函数、变量、常量名不超过 3 个英文单词（按 `_`、驼峰、数字分段计数），鼓励常见自然缩写（如 `cat_aff`、`dup_pairs`、`eval_resp_prob`、`save_exp_batch`），保持命名简洁。外部契约字符串（JSON key、SQL 列名、CLI 参数）与第三方/系统宏不受此限。
3. **禁止硬编码环境路径**：构建与脚本必须优先读取环境变量（`SQLITE_ROOT`、`VCVARS_BAT`）并支持本机自动探测（`conda`、`vswhere.exe`）。
4. **体量警戒线**：新增或重构生产文件单文件建议 ≤500 行，单函数建议 ≤80 行；若职责混杂（如线上服务混入离线评估），须拆分为独立文件或私有辅助函数。

---

## 4. 自动化校验规则

所有分支合并回 `main` 前，必须运行仓库内置门禁脚本并全部 `[PASS]`：

```powershell
python scripts/check_repo.py
```

快速静态检查（跳过重新编译，仅做编码与边界检查）：

```powershell
python scripts/check_repo.py --skip-build
```

### 门禁清单（7 项强制规则）

| 编号 | 校验项 | 判定标准 |
| :---: | :--- | :--- |
| G1 | 零注释检查 | `src/*`、`tests/*`、`scripts/*.py`、`sql/*.sql`、`build.ps1` 注释数 == `0` |
| G2 | 标识符长度检查 | `src/*`、`tests/*`、`scripts/*.py` 超 3 英文词自定义标识符数 == `0` |
| G3 | 构建可移植检查 | `build.ps1` 不含个人用户目录或写死盘符路径 |
| G4 | 模块调用边界检查 | `src/*` 所有 `#include` 严格符合第 2.1 节分层白名单，且仅 `data_store.cpp` 可引入 `sqlite3.h` |
| G5 | 工程编译检查 | `build.ps1` 返回码 == `0` |
| G6 | 单元测试与洁净度 | `bin\test_recsys.exe data\recsys.db` 返回码 == `0`、0 失败，且 `data\test_*` 残留数 == `0` |
| G7 | SQL 分析脚本检查 | `sql/analytics_queries.sql` 全部查询针对 `data/recsys.db` 可执行且无报错 |

---

## 5. 后续任务拆解与验收规范

严禁对仓库发起“一口气大重写”或单次混改多类问题。后续每次开发、重构或修 Bug 必须遵守以下串行闭环：

1. **小任务拆分**：单次任务只解决**1 个明确目标**（例如仅调整某一路召回权重、仅补 1 类单测、仅新增 1 个统计指标），预估改动文件控制在 1–4 个核心文件内。
2. **独立分支隔离**：从干净的 `main` 切出语义化分支（`feat/<short-name>`、`fix/<short-name>`、`refactor/<short-name>`、`docs/<short-name>`）。
3. **改前基线 → 改动 → 改后门禁**：改动前先跑 `python scripts/check_repo.py` 确认基线全绿；改动后补齐对应单测，再跑全量 `python scripts/check_repo.py`。
4. **异常即回滚**：若任一门禁失败且无法在当前分支小步修清，立即中止合并并回滚（`git checkout -- .` 或丢弃/回退该分支），绝不把失败状态合入 `main`。
5. **标准合并**：确认 `git diff --stat` 范围干净且门禁全绿后，使用 `git merge --no-ff` 合回 `main`。

### 标准小任务单模板

```markdown
- 任务名称：<一句话说清单一目标>
- 分支名：<feat|fix|refactor|docs>/<short-topic>
- 改动范围：<列明允许修改的文件清单>
- 不触碰边界：<明确不改的对外 JSON/SQL/CLI 契约与无关模块>
- 改前基线：python scripts/check_repo.py -> 7/7 PASS
- 验收标准：
  1. 新增/更新的单元测试在 tests/test_recsys.cpp 中可稳定复现并通过
  2. python scripts/check_repo.py -> 7/7 PASS（0 注释、0 超3词、边界合规、0 临时残留）
  3. <如涉及策略/性能，补充具体的 simulate-ab 或 bench 指标对照>
- 回滚预案：异常时 git checkout main && git branch -D <branch-name>
```
