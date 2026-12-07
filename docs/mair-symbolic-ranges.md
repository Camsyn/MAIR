# MAIR 符号区间与零快路开销关系求解（SymbolicRangeOracle）

`SymbolicRangeOracle`（`src/instrumentation/MAIR/Analysis/SymbolicRangeOracle.{h,cpp}`）为 `RedundantObservationEliminationPass`（`roe`）和 `LocationMergePass`（`locationmerge`）提供按需、Pass 作用域级的符号区间归一化与两区间关系求解能力。

## 1. 零非符号快路开销约束

- **内存布局零增长**：64-bit 下 `sizeof(AbstractAccess) == 56`、`sizeof(Observation) == 168`（4KB `BumpPtrAllocator` Slab 容纳 24 个 `Observation`，利用率 98.4%，由 `SymbolicRangeOracleTest.cpp` 的 `static_assert` 固化）。
- **按需构造**：仅当同一作用域内某个多使用 `MemoryObject`（或同一 `ProgramPoint`）存在非混凝土（`!hasConcreteRange()`）观测时才实例化 `SymbolicRangeOracle`；纯常量偏移+常量长度的快路完全不触碰符号求解器。

## 2. 四级分层求解管线与默认门控

在 `SymbolicRangeOracle` 内部，连续区间（及 Masked 包络）按需归一化为基址相对仿射端点 `[StartAnchor + StartDelta, EndAnchor + EndDelta)`：

1. **Tier 0（内联混凝土快路）**（默认开启）：纯 `uint64_t` 区间比较与 $O(C)$ 线性扫描。
2. **Tier 1 / 1.5（`DataLayout` 结构仿射 + 单叶子 `KnownBits` + `FAM` 共享惰性 `LazyValueInfo`）**（默认开启）：
   - 无须触发 `ScalarEvolution` 谓词查询或 `ConstraintSystem` 线性规划，先剥离 GEP 常量链（含负常量偏移 `p[-k]` 统一归入 `SymbolicAnchor::Zero`）、`collectOffset`、`or disjoint` 与缓存的单叶子位掩码上界（如 `p[i & 63]` 被 `[p, p + 64)` 覆盖，0 次控制流遍历），并通过单因子哈希锚点表保持 $O(1)$ 驻留；
   - 当存在具体见证区间 `[Begin, End)`（或同程序点动态前缀拼接）且局部 `KnownBits` 不足以证明包含时，按需复用 `FunctionAnalysisManager` 中跨 Pass 共享的 `LazyValueAnalysis`（`LVI->getConstantRange(V, Ctx, /*UndefAllowed=*/false)`，带 `{Obs, Ctx}` 缓存与每作用域 32 次查询预算），在毫秒级零额外开销下直接覆盖分支条件（`if (idx < 64)`）、跨分支 `PHI` 区间合并、`switch` 分支表、有符号负偏移内部指针及 IPSCCP/前端留下的 `!range` 元数据。
3. **Tier 2（惰性 `ScalarEvolution` 仿射剥离与宽位差值证明）**（默认关闭，通过 `-mair-symbolic-solver` 开启）：
   - 递归剥离 `SCEVAddExpr`、`SCEVAddRecExpr::Start`、`SCEVMulExpr` 的常量偏移，并在 $M = \max(\text{IndexBits}, w_1, w_2) + 2$ 位宽下证明 $\widetilde{\Delta} \ge_s 0 \land \widetilde{\Delta} + \widetilde{S}_2 - \widetilde{S}_1 \le_s 0$ 及见证无截断条件。
4. **Tier 3（LLVM 23 `llvm::ConstraintSystem` 支配链双系统线性求解）**（默认关闭，通过 `-mair-symbolic-solver` 开启）：
   - 沿 `DomTree` 祖先链收集支配边上的 `icmp` 条件、`@llvm.assume` 与叶子 `KnownBits` 上界，构建 `UnsignedCS` 与 `SignedCS`（内置 500 行上限与每作用域 256 次深度谓词预算）。
   - 解决跨 CFG 菱形汇合块支配条件及多变量线性关系（如 `len >= 4 && off <= len - 4` 下 `[p + off, +4) ⊆ [p, +len)`，以及 `n >u 0` 下 `LPOC` 动态区间覆盖 `a[0]`、`a[n - 1]` 或与末尾哨兵写 `dst[len] = 0` 紧邻合并）。
   - 实测 11 个大型真实 C/C++ TU 表明，全量开启 Tier 2/3 会带来约 `+12.3%~+16.7%` 的 `SanitizerPass` 编译开销，而在 34 个真实 `-O2` TU 上相对 Tier 1 增量收益不足 `0.15%`，因此默认保持关闭，按需通过 `-mllvm -mair-symbolic-solver`（或 `mair-opt -mair-symbolic-solver`）开启。

## 3. 34 个真实 C/C++ TU 实测效果（`-O2`，`default<O1>`）

跨 `sqlite3`、`libxml2`、`7zip`、`re2`、`jsoncpp`、`libpng` 共 34 个 TU（ASan 4,257 个函数 / TSan 4,184 个函数）：

- **ASan**：`roe#1` 消除数 `11,259 → 11,377`（`+118`：块内 `+38`、跨块 `+80`），`roe#2` `141 → 143`（`+2`），最终发射观测 `select.lowered` `73,637 → 73,528`（**`-109`**），`native` 回退保持 `37` 不变。
- **TSan**：`roe#1` 消除数 `7,791 → 7,898`（`+107`：块内 `+30`、跨块 `+77`），`roe#2` `88 → 93`（`+5`），最终发射观测 `select.lowered` `81,176 → 81,069`（**`-107`**），`native` 回退保持 `419` 不变。

## 4. 测试入口

- 单元测试：`src/instrumentation/MAIR/unittests/SymbolicRangeOracleTest.cpp`
- 图级回归：`test/MAIR/TestCases/roe-symbolic-range.ll`
- ASan IR 与运行期越界回归：`test/MAIR/TestCases/asan/mair-roe-symbolic-range.c`
