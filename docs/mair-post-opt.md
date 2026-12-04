# MAIR 物化后的清理（post-opt）

sanitizer 在 Clang 的 sanitizer 位置实例化 MAIR，此时优化流水线已经跑完，后面只剩 codegen。`MAIRGraph::instantiate`（`src/instrumentation/MAIR/Materialization/MAIRMaterialization.cpp`）按图里的表达式逐个降低，留下的 IR 欠优化：

- 长度与次数按表达式需要的宽度计算，出现 `i65`、`i67`，以及 `mul 4, udiv(x, 4)` 这类可化简的链；
- guard 是常量入边的 `mair.executed` phi，拆边后有空块；
- 同一处检查的地址按 base + offset 重建，与访问自己已经算好的地址重复（`mair.observation.gep`、`mair.expr.gep`）；同一子式在一个 program point 内重复（`lowerExpr` 的缓存按表达式节点，不按值）；sanitizer 对同一地址的 shadow 地址计算也重复。

`mair::MAIRPostOptPass`（`src/instrumentation/MAIR/MAIRPostOpt.{h,cpp}`）在 sanitizer 之后清理前两类。第三类是重复的廉价计算，刻意留给 codegen：在这里合并只会延长活跃区间（见“不做 CSE”）。

## 范围与开关

- **只处理 MAIR 降低过的函数，并按物化产物分级按需清理。** `instantiate` 降低了至少一个 program point 时，在函数上加属性 `"mair-post-opt"`；pass 只处理带属性的函数，并去掉属性。默认流水线下，属性值按 `instantiate` 的实际产物选择最小必要的清理阶段：
  - `"mem2reg"`：入口块新增了可提升（`isAllocaPromotable`）的 alloca 时，运行 `PromotePass → InstCombine → SimplifyCFG`（当前 MAIR 的 guard 用 SSAUpdater 直接生成 phi，ASan/TSan 后端也不建 alloca，e2e 的 29 个大 TU 中这种情况为 0）；
  - `""`（空值）：同时物化了标量表达式（`LoweredExpressions > 0`）且修改了 CFG（拆边或插入执行守卫）时，运行 `InstCombine → SimplifyCFG`；
  - `"instcombine"`：仅物化了标量表达式、未修改 CFG 时，只运行 `InstCombine` 并保留 `CFGAnalyses`；
  - `"cfg"`：仅修改了 CFG（如拆关键边或插入混凝土范围守卫）、未物化标量表达式时，只运行 `SimplifyCFG`；
  - `"none"`：既未物化标量表达式、也未修改 CFG 或新增可提升栈槽时（占常见编译单元被降低函数的 70%–90%），默认只移除属性，不运行任何清理 pass（当显式指定配置文件时，所有带标记函数仍运行配置流水线）。
- **优化级别。** Clang 流水线中，pass 跟在 sanitizer 之后（`PassRegistry.cpp: addSanitizerForClang`）。O0 不启用 MAIR，没有函数带属性；O1、O2、O3（含 Og、Os、Oz）用同一组 pass，理由见下文测量。opt 流水线（`-passes=asan/tsan`）没有级别，按 O0 只去属性，不让它留在输出中。
- **配置文件。** `-mllvm -mair-post-opt-config=<file>`，或环境变量 `MAIR_POST_OPT_CONFIG=<file>`（构建系统常不透传 `-mllvm`；两者都给时选项优先）。每行 `KEY = PIPELINE`，`#` 起注释；KEY 为 `O1`、`O2`、`O3`，或 `default`（未列出的级别）；PIPELINE 为 `opt -passes` 语法的函数级流水线，可含空白，可为空（不跑任何 pass）。Os、Oz 按加速级别 2 取 O2 的配置；没有配置的级别跑默认流水线；mem2reg 照旧在 MAIR 要求时先跑。文件读不了、级别不认识、同一级别写两次、流水线解析失败，都是致命错误，报文件与行号，不会悄悄回到默认流水线（`MAIRPostOptConfig`，测试 `asan/mair-post-opt.c`、`MAIRPostOptTest.cpp`）。注意带断言的 LLVM 上，文本形式的 `instcombine` 默认校验 fixpoint，大项目里可能中止，宜写 `instcombine<no-verify-fixpoint>`。例：

  ```
  # 只改 O2，其余级别用默认流水线
  O2 = early-cse, instcombine<no-verify-fixpoint>, simplifycfg
  ```
- `-mllvm -mair-post-opt=false`：只去属性、不清理。用于检查 sanitizer 发射形状的测试（`asan/mair-inline-range.c`、`asan/mair-roe-partial.ll`）和 A/B 对比。
- XSan 组合 sanitizer（`XSAN_PASS`）不走 MAIR，有自己的 `createPostOptimizationPasses`，不受影响。

## 流水线

```
[mem2reg]  →  [InstCombine]  →  [SimplifyCFG]
```

默认按函数上的 `"mair-post-opt"` 分级值运行对应子集（见上文“范围与开关”）：按需跳过无 `MAIRScalarExpr` 函数的 `InstCombine` 与无拆边/守卫函数的 `SimplifyCFG` 后，11 个代表性大 TU（`sqlite3.c`、`libxml2`、`7-Zip`、`re2`、`jsoncpp`、`libpng`，`-O2`，四方拉丁方轮换实测）上 post-opt 的 `InstCombine + SimplifyCFG` 总耗时减少 **69.6%（ASan，`1.110s → 0.338s`）/ 67.5%（TSan，`0.449s → 0.146s`）**，后端 `Machine code generation` 耗时无回退（ASan `-0.28s`、TSan `+0.05s`），同时 `.text` 保持不变（TSan `0.00%`，ASan `-0.21% ~ +0.24%`；详见 `.archive/mair_cache_ds_postopt_20261204_1713/worklog.md`）。三个 pass 均用 C++ 默认构造。注意：用 pipeline 文本写的 `instcombine` 在带断言的 LLVM 上默认校验 fixpoint，7-Zip `Aes.c` 会因一轮不收敛而 `report_fatal_error`；C++ 的 `InstCombinePass()` 不校验。SimplifyCFG 默认不 hoist/sink 公共指令，不会合并两处检查的运行时调用；ASan 的报告调用另有 `nomerge`。

**不做 CSE。** 这里之后只有 codegen。EarlyCSE、GVN 会把 MAIR 重建的地址、sanitizer 的 shadow 地址计算并到更早、更远处已有的值上：IR 少了，活跃区间却变长，寄存器分配要溢出更多值（见下文“EarlyCSE 的副作用”）。重复的廉价计算留给 codegen：寄存器分配可以就地重算，MachineCSE 会权衡寄存器压力再合并（`llvm/lib/CodeGen/MachineCSE.cpp`，`MayIncreasePressure`）。LLVM 自己的流水线末段同样不做 CSE，只有 LoopSink、InstSimplify、DivRemPairs（`llvm/lib/Passes/PassBuilderPipelines.cpp`）。

## 测量

数据与脚本：`.archive/mair_post_opt_20261125_2050/`（`worklog.md`，`passes/`）。

**候选 pass 的 IR 简化收益。** e2e 各项目最大的 29 个 TU（sqlite3.c、libxml2、libpng、jsoncpp、re2/abseil、7-Zip，含 LzmaEnc/LzmaDec/Sha256/Ppmd7/BwtSort）。只在带属性的函数上运行，统计最终 IR 的指令数（不含 `#dbg_`）与基本块数，并用 `llc` 统计 `.text`。

| 相对仅 InstCombine，O2 ASan | 指令 | 基本块 | `.text` |
|---|---:|---:|---:|
| EarlyCSE → InstCombine | −8.45% | 0 | −0.49% |
| EarlyCSE（MemorySSA）→ InstCombine | −8.53% | 0 | −0.55% |
| GVN / NewGVN → InstCombine | −8.35% / −8.56% | +0.17% / 0 | −0.36% / −0.48% |
| InstCombine → SimplifyCFG | −0.49% | **−2.20%** | 0 |
| JumpThreading → InstCombine | −0.34% | −1.70% | +0.24% |
| LICM → InstCombine | 0 | 0 | +0.50% |
| SCCP、DSE、BDCE、ADCE、MLDST、AggressiveInstCombine、CVP、Reassociate、再一次 InstCombine | 0 | 0 | 0 |

相对不清理（29 个 TU，O2）：

| 流水线 | 指令 ASan / TSan | `mair.expr` | 基本块 ASan / TSan |
|---|---:|---:|---:|
| InstCombine → SimplifyCFG（采用） | −1.8% / −2.3% | −54% / −58% | −2.2% / −5.4% |
| InstSimplify → SimplifyCFG | −0.9% / −1.4% | ≈0 | −2.2% / −5.4% |
| EarlyCSE → InstCombine → SimplifyCFG | −10.1% / −11.0% | −69% | −2.3% / −5.4% |

InstCombine 把奇宽整数与 `udiv`/`mul` 链折成移位与掩码；InstSimplify 只化简、不改写这些链。O1 与 O2、ASan 与 TSan 结果一致，各级别用同一组 pass。

**EarlyCSE 的副作用。** 同一 bitcode 用 `llc -O2` 统计汇编里的 Spill/Reload 注释，`-time-passes` 统计 Greedy 寄存器分配时间（3 次交替中位数），相对不清理（O2 ASan）：

| TU | EarlyCSE → IC → SCFG：spill / reload / RA 时间 | IC → SCFG（采用） | InstSimplify → SCFG |
|---|---|---|---|
| 7-Zip ZstdDec.c | +24% / +67% / +42% | +6.6% / +5.9% / −3% | 0 / 0 / +2% |
| 7-Zip LzmaEnc.c | +11.7% / +18.7% / +33% | +7.7% / +1.9% / +5% | 0 / +0.8% / +6% |
| sqlite3.c | +3.3% / +4.3% / +21% | +2.0% / +1.6% / −1% | 0 / 0 / −1% |
| libxml2 xmlschemas.c | +2.3% / +4.0% / +6% | +0.5% / 0 / −1% | 0 / 0 / −2% |
| re2 parse.cc | +5.1% / −0.3% / +4% | +1.5% / +2.3% / −2% | 0 / 0 / +4% |
| 7-Zip Bench.cpp | +3.1% / −3.0% / — | −7.2% / −6.4% / — | — |

EarlyCSE 版的机器指令反而多 0.6%–2.7%。EarlyCSE 放在 InstCombine 之后（IC → ECSE → SCFG 或 IC → SCFG → ECSE）结果相同：IR 少 8.43%（放在前面为 8.45%），sqlite3.c spill +3.5%、寄存器分配 +21%，LzmaEnc.c +11.4% / +32%，ZstdDec.c reload +40%、寄存器分配 +40%、机器指令 +3.8%。问题在于 CSE 本身，与顺序无关。InstCombine 在循环密集的 C 代码上也让 spill 增加约 7%，在 Bench.cpp 上减少约 7%；InstSimplify 版的机器码与不清理逐条相同。

**CSE 之后再 sink。** 测了 `instcombine, simplifycfg, early-cse<memssa>, instcombine, sink`（P1）与把 `early-cse<memssa>` 换成 `early-cse`（P2），看 `sink` 能否抵消 CSE 拉长的活跃区间。spill 直接数 clang `-S` 的汇编（与 `llc` 的计数一致），O1/O2/O3 均为完整的优化与 codegen：

| 相对默认流水线 | P1 | P2 |
|---|---|---|
| IR 指令（29 TU，O2 ASan / TSan） | −8.56% / −8.90% | −8.48% / −8.89% |
| reload（O2 ASan）：ZstdDec / LzmaEnc / sqlite3 / xmlschemas | +66% / +21% / +5.2% / +2.3%（默认：+5.9% / +1.9% / +1.6% / 0，均相对不清理） | +64% / +22% / +5.4% / +3.3% |
| 寄存器分配时间（O2 ASan）：ZstdDec / LzmaEnc / sqlite3 | +34% / +53% / +22%（相对不清理） | +35% / +37% / +25% |
| O1 ASan ZstdDec reload；O3 ASan sqlite3 reload；O2 TSan sqlite3 spill | +49.5%；+6.6%；+7.2% | 同左 |
| 编译时间（O2 ASan sqlite3 / LzmaEnc / xmlschemas；TSan sqlite3） | +4.1% / +7.6% / +3.3%；+3.3% | +4.7% / +9.1% / +3.0%；+4.1% |
| `.text`（e2e，O2） | ASan −0.2%~−0.6%，TSan +0.07%~+0.38% | 同左 |
| 运行时间（e2e，O2，交替 11 次几何平均） | +0.78% | +0.76% |

`sink` 在 sqlite3、parse.cc、Bench.cpp 上挽回一部分 spill，在循环密集的 ZstdDec、LzmaEnc 上更差；整体抵消不了 CSE 延长的活跃区间。不影响活跃区间的 CSE 只能是块内的，而块内 CSE 本就由 SelectionDAG 完成；跨块合并正是延长活跃区间的部分。

**块内 CSE。** LLVM 的 IR 层没有块内 CSE pass：EarlyCSE 按支配树作用域工作，没有限制到块内的选项；GVN、NewGVN 是全局的。块内 CSE 在 codegen 里自动发生：SelectionDAG 按基本块建图，节点经 `CSEMap` 去重（`SelectionDAG.h`）；GlobalISel 用 `CSEMIRBuilder`。MachineCSE 按支配树合并，但 `isProfitableToCSE` 对廉价计算只在定义位于同一块或直接前驱时合并，理由正是不增加寄存器压力（`MachineCSE.cpp`）。为确认，写了一个块内 CSE 原型（无副作用、不访存、完全相同的指令，用块内较早的替换较晚的；`.archive/mair_post_opt_20261125_2050/final/MAIRPostOpt.local-cse-prototype.cpp`），放在 InstCombine 前、后或末尾：在默认流水线之上 IR 只再少 0.21%–0.36%（ASan）/ 0.45%–1.08%（TSan），`.text` 变化 ≤0.03%，spill 与默认相差 ±1.6% 以内。EarlyCSE 删掉的 8.5% 几乎全是跨块冗余，也就是延长活跃区间的那部分；块内那一点已由 SelectionDAG 处理。收益太小，原型未并入。

**按 LLVM 后段的做法逐项核对。** LLVM 流水线末段（`PassBuilderPipelines.cpp` 的 `buildModuleOptimizationPipeline` 与 `addVectorPasses` 尾部）在 InstCombine 之后跑 LICM 修正 InstCombine 下沉进循环的计算，然后是 LoopSink、InstSimplify、DivRemPairs、MergeICmps/ExpandMemCmp、TailCallElim，最后是带后段选项的 SimplifyCFG；SROA 以 `PreserveCFG` 运行，理由是之后没有 pass 清理 CFG。`docs/Passes.rst` 的 licm 条目说明分工：中端做规范化，为寄存器压力重算由后端负责。逐项在 MAIR 降低过的函数上测（29 个 TU 的 IR、6 个 TU 的 spill，O2 ASan/TSan）：

| 在 InstCombine → SimplifyCFG 上 | IR | spill / reload |
|---|---|---|
| SimplifyCFG 用后段选项（switch-range-to-icmp、switch-to-arithmetic、speculate-unpredictables） | 不变 | 不变 |
| 前加 InferAlignment；末尾加 InstSimplify | 不变 | 不变 |
| InstCombine 后加 `sink` | +0.01% | 不稳定：ZstdDec −3%、xmlschemas −1.6%，LzmaEnc +4%、Bench +9% |
| InstCombine 后加 LICM | +2.2% / +0.8%，`.text` +0.5% | **+13%~+63%**（sqlite3 +21.5%，ZstdDec +63%） |

LoopSink 只按 profile 把指令沉到冷块，没有 profile 时不动作；DivRemPairs、MergeICmps、TailCallElim 处理的不是 MAIR 产生的形态。后段 LICM 与 CSE 一样只会延长活跃区间，后端在这个位置补不回来。所以只保留 InstCombine 与 SimplifyCFG。

**编译时间。** 同一编译器，`-mllvm -mair-post-opt=true/false` 交替编译，`-ftime-report` 按 pass 拆分（sqlite3.c 5 次、其余 10 次，完整 `-c`，`-g`）：

| TU | 总增量（95% 置信区间） | 其中两个 pass 本身 | 含 EarlyCSE 时的总增量 |
|---|---:|---:|---:|
| sqlite3.c O2 ASan | +2.2% ±0.7% | +2.4% | +4.9% |
| sqlite3.c O2 TSan | +1.8% ±1.2% | +1.4% | +2.9% |
| libxml2 xmlschemas.c O2 ASan / TSan | +2.7% ±1.8% / +2.1% ±1.5% | +2.7% / +1.4% | +3.4% / +1.5% |
| 7-Zip LzmaEnc.c O2 ASan / TSan | +2.9% ±0.8% / +0.6% ±0.9% | +2.4% / +1.7% | +8.2% / +8.5% |
| re2 parse.cc O2 ASan | −0.3% ±2.9% | +1.3% | +3.1% |
| jsoncpp json_value.cpp O2 ASan | +1.6% ±1.7% | +1.8% | +0.5% |
| 7-Zip LzmaEnc.c / xmlschemas.c O1 ASan | +4.8% ±1.3% / +4.0% ±4.0% | +3.0% / +2.7% | — |

两个 pass 本身约占 1.3%–3%：它们处理的是插桩后的 IR（ASan 插桩后约为原来的两倍）。sqlite3.c ASan 上一次 InstCombine 约 0.47 s，对照整个 O2 流水线约 8 次 InstCombine 共 1.31 s。去掉 EarlyCSE 后，codegen 的连锁增量（寄存器分配、Live DEBUG_VALUE）基本消失。

**最终二进制与运行时间。** 同一编译器，用 `CCC_OVERRIDE_OPTIONS="# +-mllvm +-mair-post-opt=false"` 构建关闭清理的对照组，e2e 6 个项目 × ASan/TSan × O1/O2/O3 全部通过功能 oracle；两组交替运行 11 次取中位数：

| 级别 | 运行时间几何平均（开 vs 关） | `.text` | 静态检查引用 |
|---|---:|---|---|
| O1 | −0.31% | −1.66%（7-Zip ASan）~ +0.40% | ±0.13% 以内 |
| O2 | −0.50% | −1.19% ~ +0.28% | ±0.08% 以内 |
| O3 | +0.04% | −1.13% ~ +0.32% | ±0.08% 以内 |

单项差异都在各自 IQR 之内：**运行时间不变**。含 EarlyCSE 的版本同样测得 +1.1% / +1.3% / +0.6%，也在噪声内。codegen 本就消掉了大部分冗余：SelectionDAG 的块内化简、MachineCSE、MachineLICM 在 O1 以上都运行，`demo.c` 的 `mat_mul` 清理前后的汇编只差栈槽编号与寄存器分配。清理的收益在 IR：折掉奇宽整数和表达式链（`mair.expr` 少一半以上）、去掉 guard 产生的空块与常量 phi，交给 codegen 的 IR 是规整的，编译代价约 1.3%–3%。

## 未采用的方案

- **EarlyCSE / GVN / NewGVN**：IR 指令再少约 8.5%，但 spill、寄存器分配时间增加，机器指令反而变多（见“EarlyCSE 的副作用”）。EarlyCSE 加 MemorySSA 同样。
- **LICM 等后段外提**：spill +13%~+63%。
- **InstSimplify 代替 InstCombine**：机器码与不清理逐条相同，但不折叠奇宽整数与 `udiv`/`mul` 链（`mair.expr` 几乎不变）。
- **上游 MSan 的组合**（EarlyCSE(MemorySSA)、InstCombine、JumpThreading、GVN、InstCombine，并要求 GlobalsAA，`clang/lib/CodeGen/BackendUtil.cpp`）：含 CSE 与 GVN，问题同上；第一阶段在整个模块上测得编译时间 0%~+14%。MSan 要处理的是复制了整条数据流的 shadow 传播，规模远大于 MAIR 的地址与长度表达式。
- **XSan 的 `createPostOptimizationPasses`**（16 个 pass，含 SCCP、GVN、LICM、LoopLoadElim、LoopSink）：编译时间 −1%~+25%，`.text` 与运行时间都不比轻量组合好。
- **对整个模块运行**：MAIR 降低过的函数占绝大多数（sqlite3.c 中 1294 个里有 1125 个），但只处理它们使未插桩、未降低的用户函数保持原样。

## 遗留

- InstCombine 在循环密集的 C 代码上让 spill 增加约 7%（7-Zip LzmaEnc.c、ZstdDec.c），在 Bench.cpp 上减少约 7%；原因未定位。
- 第三类冗余与奇宽整数可在物化时从源头避免：同一 program point 内按值共享子式，直接按目标宽度生成算术。这样清理只剩 CFG 与少量化简。
