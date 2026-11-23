# MAIR Barrier SPEC

## 问题与适用范围

MAIR 在一个 LLVM 函数内移动、合并或删除内存访问的 Observation。例如两次读同一地址，中间只有一次 acquire。第一次检查能否代表第二次，取决于这次 acquire 是否可能让被访问的内存在 sanitizer 眼中改变状态。ASan 观察字节的可访问性，TSan 还记录访问相对于线程同步的位置。

本规范约束图上的覆盖与移动。一次变换还须满足区域覆盖、访问类型、执行路径、guard、地址可用性和循环迭代条件。允许跨边只授予该步传播的权限。见[主 SPEC §3–4](../SPEC.md)和[对象边界消除](mair-object-bounds.md)。

## 内存对象

每个 Observation 关联一个 `MemoryObject`。barrier 的判定只看对象，不看本次访问的区间。同一对象的所有 Observation 对每条边的结论相同。

| 事实 | 证明方式 | 证明缺失时 |
| --- | --- | --- |
| 种类 | 基址的 underlying object 唯一追溯到一个分配根：`alloca` 为栈，`GlobalVariable` 为全局，LLVM `isAllocationFn` 识别的分配或重分配调用为堆 | 参数、多根、无法解析的派生等归为 `Unknown` |
| 捕获 | 对栈根，或返回值为 `noalias` 且 `isAllocLikeFn` 成立的堆根，调用 `PointerMayBeCaptured`。返回也计入捕获 | 其余对象（含全局）视为可能被捕获。策略可声明所有对象都可能被捕获 |

追溯 PHI 和 select 时合计最多展开 16 个指针输入。判断分配函数用的是 FAM 的 `TargetLibraryInfo`，因此 `-fno-builtin` 之类的函数属性会生效。图在没有 FAM 时才回退到目标三元组的默认库。按对象判定意味着，从栈或全局基址越界很远、落进别的活跃对象的访问，仍按原对象处理。[对象实现](../src/instrumentation/MAIR/MAIR.cpp)

## 屏障的原因

**正向**指较早的见证经 Dom 边覆盖较晚的访问。**反向**指较晚的见证经 PostDom 边覆盖较早的访问。

| 原因 `BarrierCause` | 何时计入 | 可以无视它的对象 |
| --- | --- | --- |
| `Sync` | acquire/release 或更强的原子 load、store、RMW、cmpxchg、fence（cmpxchg 的失败顺序也计入 acquire），以及缺少 `nosync` 的调用。调用双向生效，原子指令按策略给定的方向生效 | 明确未被捕获的对象 |
| `Free` | 既非只读又缺少 `nofree` 的调用 | 明确不在堆上的对象，即栈和全局 |
| `Always` | 内建分类不产生它，只有 trait 写法把两个 trait 都阻断的指令记为它 | 无 |

不透明调用就是一个 `Sync` 加 `Free` 屏障，除非能推出 `nosync` 或 `nofree`。`nosync` 加 `nofree` 的调用不是屏障，无论它写什么内存。内存 intrinsic 本身就是 Observation，SanitizerCoverage 的 `__sanitizer_cov_trace_*`、`__sanitizer_cov_load*`、`__sanitizer_cov_store*` 回调假定不改变状态且会返回，两者都不是屏障。[分类实现](../src/instrumentation/MAIR/MAIRBarrierAnalysis.cpp)

**事实（fact）。** 除了通用原因，策略还可以记录成对的事件：`start` 打开一个生命周期，`end` 关闭它。核心只做配对与归约——一个 `end` 抵消此前一个未配对的 `start`，剩下的就是未配对的 `end` 或 `start`——并询问策略“这些事件是否限制该对象”；核心不理解事件的含义。**Clang 发出的标记严格嵌套**（同一作用域的变量按声明顺序 `start`、按逆序 `end`），所以按计数配对与按嵌套配对一致，不需要记录事件属于哪个槽：

- 未配对的 `end` 表示区间内关闭了一个在较早点仍然打开的生命周期：较早的检查不再能代表较晚的访问，阻断**正向**。
- 未配对的 `start` 表示较晚点仍有一个生命周期打开：较晚的检查不再能代表较早的访问，阻断**反向**。

因此一个作用域贡献的 `start` 与 `end` 相互抵消，`a = p[i]; { ... } b = p[i]` 中两次访问看到相同的生命周期状态，一次检查即可覆盖两者。`end` 之后又 `start`（同一槽先销毁再重建）不是作用域：两者都不配对，两向都阻断。

归约按**连续指令区间**精确进行；跨块的路径在汇合处只取并集（任一侧存在未配对事件即视为存在），因此跨块的一个 `start` 与 `end` 不抵消，这是保守选择。循环与子作用域的汇总同样按块汇总，块内成对的事件不抵消：块摘要要回答经过该块的所有路径，包括在两个标记之间停止的那条。含成对事件但两端状态相同的区间仍可优化，见下文的验收用例。

一个对象能跨过的屏障由 `BarrierRestriction` 描述：它不能无视的原因，以及策略的事件是否限制它。`MemoryObject::canCross` 与 ROE 的可达关系都用它判定。[判定实现](../src/instrumentation/MAIR/MAIRBarrierAnalysis.h)

## Sanitizer 策略

`MAIRBarrierPolicy` 包含四项：指令分类函数（返回原因和事实）、sanitizer 追加的可无视原因 `AlsoIgnores`、事实规则 `FactsRestrict`、捕获假设 `AssumeCaptured`。

| | 原子指令的同步方向 | 追加可无视 | 捕获 | 事实 |
| --- | --- | --- | --- | --- |
| ASan | 双向 | 栈对象和全局对象无视 `Sync` | 按分析 | 栈生命周期事件；限制栈和 `Unknown` 对象 |
| TSan | release 阻断正向，acquire 阻断反向 | Clang `-O3` 下所有对象无视 `Free` | 全部视为可能被捕获 | 不记录 |

**ASan。** 堆对象的可访问性是唯一可能在函数内随同步改变的：别的线程可能释放或分配它。栈和全局对象在函数返回前保持可访问性，MAIR 又只做函数内分析，所以它们无视同步。按通用规则它们本来就无视释放，因此栈和全局对象可以跨过任意调用，只受生命周期事实限制。全局对象包括动态初始化的、由其他模块定义的和 weak 的：init-order 检查在模块初始化期间 poison 它们，而这段检查和它的状态切换只存在于模块构造函数里，早于任何用户函数。[ASan 注册](../src/instrumentation/llvm23/AddressSanitizer.cpp)

**ASan 的栈生命周期事实。** `llvm.lifetime.start/end` 分别记为一次 `start` 和一次 `end`，`llvm.stackrestore` 记为一次不会被闭合的 `start`（它 unpoison 一批动态 alloca，没有对应的 `end`）。`inalloca` 调用既把槽交给被调方、又在返回后 poison 它，记为一次 `end` 和一次 `start`。堆和全局对象不可能落在栈槽内，不受事件限制；栈对象和 `Unknown` 对象受限制，因为无法证明一个根未知的指针不指向被标记的槽。`poison` 操作数不产生事件。

**已知代价。** 三个保守之处：

1. 跨块的 `start`/`end` 不抵消，因此跨基本块的作用域仍会阻断。
2. `end` 后紧跟 `start`（同一槽重建）两向都阻断，尽管两端都可访问。
3. 由栈对象派生却越界落进另一个槽的访问是未定义行为；跨作用域合并时这种程序可能少报告一次，保留下来的检查仍报告可访问性错误本身。

**TODO：可能不返回的指令。** 反向覆盖依赖后面的检查执行到。指令若可能提前退出（`exit`、抛异常、volatile store 触发信号），后面的检查可能根本不跑。当前不把这种情况当作屏障，`classifyBarrier` 不产生 `Always`；现有用例里它只影响检查落点，不影响报告次数。等出现必须区分它的实际例子再实现。

**TODO**：libc++ 的容器注解（例如 `pmr` 容器把栈或全局缓冲区交给 `monotonic_buffer_resource`）能改变栈或全局对象的可访问性，可能被跨过的检查漏掉。这类用法可选且少见，暂不处理。`__asan_poison_memory_region` 等接口不属于用户程序的契约：用户程序不必假定 ASan 存在，测试也不应依赖它们。

**TSan。** TSan 关心的是线程间的访问顺序，与具体内存对象无关，所以注册 `AssumeCaptured=true`，没有对象能无视同步。栈和全局对象按通用规则仍无视释放。Clang `-O3` 进一步让所有对象都无视释放，代价是同一线程在释放后访问时，可能少报一次对释放内存的访问。栈生命周期不建立线程同步，各级都不跟踪。[TSan 注册](../src/instrumentation/llvm23/ThreadSanitizer.cpp)

## 建图与变换

- **建图。** `MAIRBarrierSites` 对每条指令在两个方向各分类一次，只记录有屏障的指令和块。块内相邻程序点之间的边，汇总两点之间的指令，包含前一点的访问指令本身。跨块边对所经 CFG 路径取并集，包括绕开见证块、再次到达被覆盖块时会执行的事件；正向另计见证块的终结指令，反向另计被覆盖块的终结指令。批量查询先沿 CFG 反向找出能到达被覆盖块的区域，再让各块的屏障在区域内流动到不动点。整块为 `Always` 且不被覆盖的块会截断区域。[建图](../src/instrumentation/MAIR/MAIRGraphBuilder.cpp) · [路径查询](../src/instrumentation/MAIR/MAIRBarrierAnalysis.cpp)
- **边。** 每条边存一个 `BarrierSummary`：原因位掩码加“是否存在未配对事件”。`Always` 吸收其他一切。块内相邻程序点之间的边按指令顺序精确归约，跨块路径在汇合处取并；父子索引中同一条边的摘要必须一致。dump 中写作 `barrier(sync,free)`、`fact(?)`。区块遍历按函数中的块顺序进行，dump 与 `.ma` 基线因此可复现。
- **循环层级。** 每层分别汇总本层及子循环的正、反向屏障。LIOM 和 LPOC 要求被移动的对象能跨过两者。
- **ROE。** 见证与目标是同一对象的 Observation，所以开放给目标的路径也开放给见证。可达关系按（关闭的循环，被阻断的原因，事件是否限制对象）分别计算。前两项先约简为图中实际出现的原因，事件一项再约简为图中是否真的有事件：没有事件的图，或不受事件限制的对象，共用一张表。[ROE 分析](../src/instrumentation/MAIR/Analysis/RedundantObservationAnalysis.cpp)
- **COM 与图收缩。** COM 要求受限边对被移动的对象开放。图收缩要求 Dom 边和返回的 PostDom 边都没有屏障。

## 验收

用 `ninja -C build check-mair` 回归。

| 对照 | 预期 | 入口 |
| --- | --- | --- |
| 各种对象分别遇到 `Sync`、`Free`、`Always` 和槽 | 通用规则和 sanitizer 追加规则 | [对象单测](../src/instrumentation/MAIR/unittests/MAIRBarrierObjectTest.cpp) |
| 随机 CFG 上的原因与槽 | 批量路径查询与逐对搜索一致 | [路径单测](../src/instrumentation/MAIR/unittests/MAIRBarrierAnalysisTest.cpp) |
| ASan：已发布的栈对象、变址栈访问、跨末端的全局访问、TLS 全局跨过可能同步并释放的调用 | 只保留一次检查 | [非堆策略 lit](../test/MAIR/TestCases/asan/mair-stack-global-call-barriers.ll) |
| ASan：堆和未知对象跨过可能释放的调用；weak 全局和动态初始化全局跨过同步 | 堆和未知对象两侧各保留检查；两种全局只保留一次 | 同上 |
| ASan：一个作用域、单侧 `end`、`end` 后 `start`、可能指向两个槽的标记 | 作用域（`start` 与 `end`）抵消，只保留一次检查；单侧 `end` 只阻断正向；`end` 后 `start` 两向都阻断；`Unknown` 对象受所有事件限制 | [ASan lifetime lit](../test/MAIR/TestCases/asan/mair-object-lifetime.ll) |
| ASan：循环外有无关的 lifetime 标记 | 循环内的覆盖读照样合并并外提 | [无关 lifetime lit](../test/MAIR/TestCases/asan/mair-unrelated-lifetime-motion.ll) |
| TSan：纯释放、同步调用、同一槽的两段 lifetime | `-O1/-O2` 按对象判定释放，`-O3` 无视释放 | [TSan barrier lit](../test/MAIR/TestCases/tsan/mair-sync-barriers.ll) |
