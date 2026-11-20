# MAIR Barrier SPEC

## 问题与适用范围

MAIR 在一个 LLVM 函数内移动、合并或删除内存访问的 Observation。例如，两次读同一地址，中间只有一次 acquire。第一次检查能否代表第二次，取决于 acquire 是否能让第二次访问看到新的检测状态。ASan 观察实际字节的可访问性，TSan 还记录访问相对于线程同步的位置。函数内分析也必须考虑其他线程经同步发布的状态。

本规范约束图上的覆盖与移动。一次变换还须满足区域覆盖、访问类型、执行路径、guard、地址可用性和循环迭代条件。允许跨边只授予该步传播的权限。允许直接删除界内检查需要单独的对象可访问性保证。见[主 SPEC §3–4](../SPEC.md)和[对象边界消除](mair-object-bounds.md)。

## 对象与访问范围

每个 Observation 关联一个 `MemoryObject` 和一个 `MemoryRegion`。判断屏障时分别使用以下事实。

| 事实 | 现实现可用的证明 | 证明缺失时 |
| --- | --- | --- |
| 对象种类 | 唯一 `alloca` 根为栈，唯一 `GlobalVariable` 根为全局，LLVM `isAllocationFn` 识别的唯一分配或重分配根为堆 | 参数、多根、无法解析的派生等按 `Unknown` 处理 |
| 捕获 | 对唯一栈根，或有 `noalias` 返回值且 `isAllocLikeFn` 成立的新堆分配根，调用 `PointerMayBeCaptured`。返回也计入捕获 | 其他对象按可能捕获处理。注册方可指定所有对象均可能捕获 |
| 整段界内 | 对连续访问 `[offset, offset + width)`，要求访问基址就是分配根，偏移与宽度均为已知非负常量，且 `offset ≤ size`、`width ≤ size − offset` | 未知范围、跨末端、masked 或 periodic 区域保留可能的别名与屏障 |

追溯 PHI、select 时合计最多展开 16 个指针输入。栈大小采用已知的固定分配大小，排除非默认地址空间、`inalloca` 和 `swifterror`。全局须有精确定义及固定大小，排除 TLS、COMDAT 和非默认地址空间。堆使用 LLVM `getAllocSize` 可证明的大小。相同对象上的四字节访问和跨末端的八字节访问可以采用不同规则。堆对象即使未捕获，借用方仍可在调用内释放它或改变它的 shadow。[对象实现](../src/instrumentation/MAIR/MAIR.cpp)

`containsRegion` 只证明分配成功时整段访问落在已知容量内。`allocsize` 给出的是容量下界。同根 PHI 或 select 若仍是访问基址，或者堆容量只有符号下界，当前实现都可能保留检查。对象种类和整段界内分别判定。

## 屏障的原因和方向

**正向**指较早的见证经 Dom 边覆盖较晚的访问。**反向**指较晚的见证经 PostDom 边覆盖较早的访问。对于同一执行区间，要在所用方向上排除每一种相关影响。

| 原因 | 何时计入 | 哪些访问受限 |
| --- | --- | --- |
| 同步 `sync` | acquire/release 或更强的原子 load、store、RMW、cmpxchg、fence，以及缺少函数属性 `nosync` 的普通调用。cmpxchg 的失败顺序也计入 acquire | 可能通过同步观察到状态改变的对象。线程无法取得的私有对象可忽略单纯的同步。普通调用双向判定，含可执行 acquire 的 `memory(read)` 调用 |
| 释放 `free` | 普通调用可能写内存且缺少函数属性 `nofree`，保守视为可能释放已有堆存储 | 按对象判定时，堆（含未捕获堆）和未知对象双向受限，整段位于已知栈或全局对象内的访问可放行。Clang `-O3` 的 TSan 对所有对象忽略这一原因 |
| 栈生命周期 `lifetime` | `llvm.lifetime.start/end` 关联操作数的栈槽。`llvm.stackrestore` 保守关联本函数所有非静态 alloca。`inalloca` 调用关联相应实参槽 | 启用槽跟踪时双向生效。同槽或不能排除别名则阻断，整段位于其他已知分配则放行。未解析的标记保守阻断，`poison` 标记操作数不产生槽 |
| ASan shadow 改写 | 当前线程可能 poison、unpoison 或经其他途径写 shadow，包括经借用指针和容器注解的调用 | 可以影响目标字节时双向阻断。`nosync`、`nofree`、`captures(none)` 各自都不能排除这种写入 |
| 控制流 | `isGuaranteedToTransferExecutionToSuccessor` 无法保证执行到后继，例如调用可能提前退出或抛异常 | 后面的见证不能替代前面的访问，适用于所有对象。向循环外移动还需满足执行次数和 guard 条件 |

例如一次调用既可能同步也可能释放。确认访问在栈槽内，只能排除其中的释放原因。`memory(read)` 可以排除调用的直接写入和释放，是否同步仍取决于 `nosync`。[共用判定](../src/instrumentation/MAIR/MAIRBarrierAnalysis.cpp)

对栈生命周期，「无关」要求能够排除目标字节与该槽重叠。当前实现对整段界内的访问只比较分配根与槽的 SSA 身份。对独立的分配，这足以区分异槽。对于接收调用方栈缓冲区的自定义分配器，要区分 `allockind("alloc")` 的新块约定、`allocsize` 的容量约定与返回值 `noalias` 的独立存储约定。在审查输入上，BasicAA 对返回值和该槽给出 `MayAlias`，加返回值 `noalias` 后给出 `NoAlias`。前一个结果只说明本次查询未排除重叠。这类分配器能否在符合属性契约的执行中实际与槽重叠，仍待证明。[槽判定](../src/instrumentation/MAIR/MAIRBarrierAnalysis.h) · [访问判定](../src/instrumentation/MAIR/MAIRObservation.cpp)

## Sanitizer 策略

| 提交给 MAIR 的访问 | 纯 acquire 或 release | 单纯的可能释放 | 栈生命周期关联 |
| --- | --- | --- | --- |
| ASan，整段界内的普通栈或精确定义全局 | 双向放行，库注解的边界见下文 | 放行 | 跟踪相关槽 |
| ASan，整段界内且明确未捕获的新堆分配 | 双向放行 | 双向阻断 | 可排除已知异槽 |
| ASan，其他访问 | 双向阻断 | 双向阻断 | 不能排除别名时阻断 |
| TSan，整段界内的普通栈或精确定义全局 | release 阻断正向，acquire 阻断反向 | 放行 | 各级均忽略 |
| TSan，其他访问（含堆和未知对象） | 同上 | Clang `-O3` 双向放行，其余 MAIR 流水线双向阻断 | 各级均忽略 |

表中纯同步和纯释放各指只有该原因的情形。acq_rel、seq_cst 等同时带有 acquire 和 release 效果时，TSan 两向均受限。可能同步的普通调用对 TSan 的所有对象双向生效。TSan 注册 `AssumeCaptured=true`，原生预过滤是否省略私有栈访问由 TSan 自己决定。ASan 开启动态初始化插桩时，带 `IsDynInit` 标记的全局回到共享对象规则。[ASan 注册](../src/instrumentation/llvm23/AddressSanitizer.cpp) · [TSan 注册](../src/instrumentation/llvm23/ThreadSanitizer.cpp)

**TSan 观察线程间的内存访问。** 单纯的栈槽生命周期变化不建立线程同步，各优化级别均关闭槽跟踪。同一已发布栈槽先 `lifetime.end` 再 `lifetime.start`，两侧的访问仍可在满足其余覆盖条件时共用见证。

Clang `-O3` 仅调整 TSan 的 barrier 注册。若两次访问之间只有可能释放的调用，堆、未知基址及其余所有对象都可跨过该原因，可能减少依赖释放前后分别记录访问的诊断。调用若还可能同步，双向仍受阻。若它可能提前退出或抛异常，仍禁止后面的见证覆盖前面的访问。其他 Clang 级别沿用各自策略（`-O0` 走原生插桩），没有 Clang 优化级别的 `opt` 仍按对象判定 `free`。TSan 的部分覆盖 ROE 保持关闭。

**ASan 的检测保持契约面向 sanitizer-unaware 的普通业务代码。** 应用可以调用公开的 `__asan_poison_memory_region` 和 `__asan_unpoison_memory_region`。应用主动管理 shadow 的执行超出本契约，包括经同步把这些变化发布给其他线程。[ASan 接口](../src/runtime/include/sanitizer/asan_interface.h)

**TODO**：普通业务代码使用 libc++ `pmr` 容器时，库可按配置间接注解其栈或全局底层缓冲区。如果这个 shadow 变化经同步发布，跨同步复用旧检查可能错过它。此场景仍待覆盖。

ASan 对普通调用另查直接写入。可写任意内存的调用保留屏障。仅写 `argmem` 时，当前实现要求各个可能用于写入的指针实参都追溯到普通栈分配，才排除写 shadow。`llvm.assume`、`prefetch`、`stacksave`、`experimental.noalias.scope.decl` 单列为对本地 shadow 透明。两个后端把 `AnyMemIntrinsic` 作为被观察的访问处理。对于名字匹配 `__sanitizer_cov_trace_*`、`__sanitizer_cov_load*`、`__sanitizer_cov_store*` 的回调，两者沿用“状态透明且返回”的假设。可替换的回调以及仓内会 `exit(1)` 的弃用 libFuzzer 入口需要独立的返回保证。[回调实现](../src/runtime/lib/fuzzer/FuzzerTracePC.cpp)

## 注册、图和变换

`MAIROptimizationConfig::setBarrierPolicy` 一次注册各组正反向指令判定、按 `(MemoryObject, MemoryRegion)` 选择组的函数、捕获假设，以及是否跟踪栈生命周期。当前最多八组。图边存储 `BarrierSummary`。位掩码表示被阻断的组，另附关联的栈槽集合。位号由注册顺序决定。`Always` 阻断全部组，`None` 且槽集合为空才表示无条件开放。[注册与边摘要](../src/instrumentation/MAIR/MAIRBarrierAnalysis.h)

- 建图保留带屏障的边。块内相邻程序点按指令区间汇总。跨块边对所经 CFG 路径取并集，包含绕开见证块而再次到达被覆盖块时可能执行的事件。同一对程序点间的 Dom、PostDom 边分别判定，其中一条仍可为访问提供覆盖路径。父子索引中同一条边的摘要须一致。
- 完整 ROE 在同一程序点直接比较访问。跨程序点时，目标和所选见证必须能共用一条开放的 MAIR 路径。部分覆盖沿唯一的正向 Dom 链传递最近保留的 load，经过空程序点也逐边核对见证，并对目标检查累计屏障。
- COM 在各分支上匹配可移动的等价访问。在受限边上，输入须可跨越该屏障，在带迭代标记的边上还须对相应循环不变。若共同输出的对齐与该输入不同，须按输出对齐重新判定屏障。图收缩则要求候选 Dom 边和返回的 PostDom 边均无屏障限制，跨块收缩还要求两块属于同一 LLVM `Loop` 或均在循环外。
- 循环层级分别汇总本层及子循环的正反向屏障和槽集合。LIOM/LPOC 跨层时对源访问检查两向摘要。LPOC 在提交前对拟导出的聚合区域 `Plan->Region` 再查一次，通过后才可能与出口已有的等价访问合并。执行、地址可用性和迭代条件仍须成立。关于终止条件见[循环说明](mair-loops.md#终止假设)。

**跨块建图。** 每个基本块按方向缓存一份摘要，包含各 profile 和生命周期槽。对共享见证块的一批端点，沿 CFG 反向找出能到达其中至少一个端点的区域。每项屏障从它的全部发生点沿区域内的边传播，只记入实际可达的端点。传播从发生点的下一条边开始，所以块内标记只有在绕回本块时才计入本块入口。跨块边另外计入对应终结指令的屏障。[建图](../src/instrumentation/MAIR/MAIRGraphBuilder.cpp) · [批量路径查询](../src/instrumentation/MAIR/MAIRBarrierAnalysis.cpp)

**ROE 的可达性缓存。** 同一组迭代限制和 profile 共用一张强连通分量可达表。无法证明访问界内时，使用关闭全部生命周期边的共享条件。访问关联到具体槽时，先用共享表筛出能覆盖目标的候选见证，再从目标沿允许的前驱边搜索该见证，排除标有该槽的边。这样只为发生的候选查询支付按槽搜索的代价。[见证查询](../src/instrumentation/MAIR/Analysis/RedundantObservationAnalysis.cpp)

## 验收

用 `ninja -C build check-mair` 跑图和最终 IR 的回归。下列观测区分各项独立条件。

| 对照 | 应核对的结果 | 仓内入口 |
| --- | --- | --- |
| 同槽、异槽、可能指向两槽，加上嵌套循环 | 同槽与未知别名保留检查，异槽可合并。子循环事件到达父层 | [ASan lifetime lit](../test/MAIR/TestCases/asan/mair-object-lifetime.ll)、[图单测](../src/instrumentation/MAIR/unittests/MAIRBarrierObjectTest.cpp) |
| 仅启用槽跟踪的 `inalloca` 调用 | 两个方向均记录实参槽，同槽和未知基址受阻，已知异槽的界内访问可跨过 | [图单测](../src/instrumentation/MAIR/unittests/MAIRBarrierObjectTest.cpp) |
| TSan 在同一栈槽的两段 lifetime 中各写一次 | `same_slot_two_lifetimes` 保留两次 volatile 写，`-O1/-O2/-O3` 均可共用一次写回调 | [TSan barrier lit](../test/MAIR/TestCases/tsan/mair-sync-barriers.ll) |
| 未知指针的 release/acquire 手递、readonly 同步调用、显式借用 | acquire 成功后才检查，可能同步的只读调用和可能改 shadow 的借用各保留相应两侧检查 | [手递](../test/MAIR/TestCases/asan/mair-sync-handoff.c)、[ASan 同步](../test/MAIR/TestCases/asan/mair-sync-barriers.ll) |
| TSan 已知全局和未知基址跨纯释放 | 已知全局在 `-O1/-O2/-O3` 都只记录一次。未知基址在 `-O1/-O2` 记录两次，在 `-O3` 记录一次 | [TSan barrier lit](../test/MAIR/TestCases/tsan/mair-sync-barriers.ll) |
| TSan 可能释放且可能同步或提前退出的调用 | 各级均保留同步调用两侧的记录。可能提前退出时，后面的宽读不能覆盖前面的窄读。另有 release 与 cmpxchg 失败序 acquire 的方向对照 | [TSan barrier lit](../test/MAIR/TestCases/tsan/mair-sync-barriers.ll) |
| ASan 非堆对象跨同步调用或直接 poison 调用 | `synchronizing_call` 可复用先前检查，`explicit_poison` 则在直接更新 shadow 的调用两侧各保留一次检查 | [非堆策略 lit](../test/MAIR/TestCases/asan/mair-stack-global-call-barriers.ll) |
