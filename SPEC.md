# MAIR：内存访问观测的中间表示

## 1. 问题与范围

Sanitizer 需要决定在程序执行中的哪些位置、以何种访问语义观测哪些内存字节。若直接以源指令或 runtime callback 表达优化，访问的语义、执行条件和观测位置容易被混为一谈。MAIR 将 memory access observation 作为独立的高阶 IR 对象，使这些关系能被显式表述和检验。

本文定义当前实现的语义模型及变换的正确性义务。它不指定某种 LLVM 指令、回调 ABI、图算法或完整的 sanitizer 语义；也不宣称当前实现已经证明了所有义务。

## 2. 静态 MAIR 实例

MAIR 每层的包含关系为 `MAIRGraph -> ProgramPoint (PP) -> Observation (o)`。函数根图唯一拥有自然循环的子图，嵌套循环逐层拥有；每层只包含本层直接内容。PP 承载位置与执行条件，Observation 描述要观测的内存行为。它们类比 LLVM 的 `CFG -> BasicBlock -> Instruction` 包含关系，但不一一映射；一个 basic block 可产生多个 PP，PP 内 Observation 的列表顺序不表示原指令执行次序。

`LoopProgramPoint` 在父图中关联循环 body：每个循环有一个位于真实 preheader `BBExit` 的 `LoopPreheader`，以及零个或多个位于 dedicated exit `BBEntry` 的 `LoopExit`。普通优化边限于同层；只有循环专用变换经过独立证明，才可将 Observation 导出到父层。构图前需由 LLVM LoopSimplify 建立这些真实边界；不可归约环不建立循环层，其块留在外围层，PostDom 边记录它可能迭代的环。具体生命周期、遍历与输入约束见 [循环结构说明](docs/mair-loops.md)。

令 $L$ 为符号内存区域的集合，$T=\{r,w,rw\}$ 为访问类型集合。一个 Observation $o$ 的核心描述是

$$
\operatorname{core}(o)=(\ell_o,t_o)\in L\times T.
$$

访问类型 $r$、$w$、$rw$ 分别表达读、写、读写。将它们解释为读写能力集合时，类型合并为集合并：

$$
\kappa(r)=\{R\},\quad \kappa(w)=\{W\},\quad
\kappa(rw)=\{R,W\},\qquad
\kappa(t_1\sqcup t_2)=\kappa(t_1)\cup\kappa(t_2).
$$

这个合并运算描述合并后应保留的访问类型，**不**定义任意 sanitizer 的冗余覆盖关系。

对函数 $f$，其有限静态 MAIR 实例定义为

$$
\mathcal M_f=
(\mathsf{PP}_f,O_f,\operatorname{site},\operatorname{guard},
 \operatorname{payload},\operatorname{desc},\operatorname{src}).
$$

其中 $P_f$ 是可用的放置位置集合，$\Gamma_f$ 是执行条件集合，$Q$ 是访问属性集合，$I_f$ 是来源指令集合；各映射满足

$$
\begin{aligned}
\operatorname{site}&:\mathsf{PP}_f\to P_f,&
\operatorname{guard}&:\mathsf{PP}_f\to\Gamma_f,\\
\operatorname{payload}&:\mathsf{PP}_f\to O_f^*,&
\operatorname{desc}&:O_f\to L\times T\times Q,\\
\operatorname{src}&:O_f\to\mathcal P(I_f).
\end{aligned}
$$

具体地：

- $\mathsf{PP}_f$ 是有身份的 Program Point（PP）集合；$\operatorname{site}$ 给出放置位置，$\operatorname{guard}$ 给出该 PP 的执行条件。
- $O_f$ 是有身份的静态 Observation 集合；$\operatorname{payload}(pp)$ 是 PP $pp$ 所承载的 Observation，每个 Observation 在所有 payload 中恰出现一次。
- $\operatorname{desc}(o)=(\ell_o,t_o,q_o)$ 给出区域、访问类型及影响观测的属性；其核心投影为 $\operatorname{core}(o)=(\ell_o,t_o)$。$\operatorname{src}(o)$ 记录该 Observation 代表的来源，而不是其当前放置位置。

静态身份不能用描述值代替：两个 Observation 可以有相同的 $\operatorname{core}(o)$，同一个 site 也可以承载执行条件不同的多个 PP。当前 site 可位于内存指令、基本块入口或出口，以及控制流边；guard 可以是恒真，也可以依赖来源是否曾执行。属性至少保留原访问的原子性、易变性及需要独立处理的调用式访问语义。

### 区域的解释

区域 $\ell\in L$ 可以包含符号值。给定某次动态执行的环境 $\eta$，其含义是被观测的字节集合 $\llbracket\ell\rrbracket_\eta$。当前模型可表达连续区间、由 mask 选择的 lane 集合，以及周期区域；后者的抽象含义是

$$
\llbracket\operatorname{Periodic}(p,d,b,n)\rrbracket_\eta
=\bigcup_{0\leq i<n_\eta}
[p_\eta+i\,d_\eta,\ p_\eta+i\,d_\eta+b_\eta).
$$

这里 $p$ 是完整起始地址；当 $n_\eta=0$ 时区域为空。区域表达、精确比较以及在目标 site 求值是三个不同条件：具有某种符号描述，不意味着可以在任意位置构造该描述，或与另一描述比较、合并。

## 3. 动态语义与正确性目标

令 $\pi$ 是原程序在约定观测作用域内的一次完整、可比较的真实执行，包含线程交错及 sanitizer 所需的其他环境事件。记 $g_{pp}=\operatorname{guard}(pp)$。对每次到达 $\operatorname{site}(pp)$ 的动态实例 $d$，只有在 $g_{pp}(d)$ 成立时，$\operatorname{payload}(pp)$ 才贡献观测事件。对其中的 Observation $o$，动态事件由

$$
\bigl(d,o,\llbracket\ell_o\rrbracket_{\eta_d},t_o,q_o\bigr)
$$

描述。按实际执行及发射次序形成 $\operatorname{Trace}(\mathcal M_f,\pi)$。同一个静态 Observation 可以出现零次或多次；相同的符号表达式在不同循环迭代中也可能指向不同字节。

Sanitizer $s$ 的解释记为

$$
\operatorname{Err}_s(\pi,\mathcal M_f)
=\operatorname{Run}_s\bigl(\pi,\operatorname{Trace}(\mathcal M_f,\pi)\bigr),
$$

其中 $\operatorname{Run}_s$ 可依赖此前状态、线程同步和内存生命周期，不要求每个 MAIR Observation 独立地产生一个固定状态。错误按约定的程序错误身份比较；报告文本或源码位置变化不自动等同于错误消失或新增。

对优化 $\mathcal M_f\Rightarrow\mathcal M'_f$，最低限度的无漏报义务是

$$
\forall\pi\in\Pi_s,\qquad
\operatorname{Err}_s(\pi,\mathcal M_f)
\subseteq
\operatorname{Err}_s(\pi,\mathcal M'_f).
$$

$\Pi_s$ 是该 sanitizer 与 backend 明确支持、且采用相同观测作用域的执行集合；若要比较任意有限前缀或延迟报告，需要另行定义报告时序关系。当前实现中，$\Pi_s$ 只含默认运行时选项与默认编译期开关下的执行；其他选项的适配列为 TODO（`docs/mair-loops.md` 的“适用范围”）。上述包含关系只表达检测保持；避免新增误报、保持原程序行为及其他可观测性质还需要相应约束。此式是变换与物化共同承担的目标，不是由图可达、结构 verifier 或现有测试自动推出的定理。

ASan 假定栈和全局对象的可访问性在函数内只随生命周期标记改变。经 `__asan_poison_memory_region` 或 libc++ 容器注解（如 `pmr` 容器）改变栈或全局缓冲区的执行超出 $\Pi_s$，列为 TODO。对 Clang `-O3` 的 TSan，上式的错误集合排除依赖释放屏障、分别记录释放前后访问的诊断。

## 4. 用于优化的带类型图

对选定的 sanitizer 策略 $s$，从 $\mathcal M_f$ 导出辅助图

$$
G_{f,s}=(\mathsf{PP}_f,E^{D}_{f,s},E^{P}_{f,s}),
$$

其中 $E^D$ 与 $E^P$ 分别记录沿 dominance 方向和沿 post-dominance 方向可传播的候选事实。初始边结合控制流结构与对应方向的 barrier 条件构造；变换后仍保留边的方向语义，但不要求每条边都重新等同于原始控制流的直接支配关系。

Sanitizer 策略还决定访问类型的覆盖关系、Observation 是否可删除、合并或移动，以及哪些边可用于覆盖传播。这些条件彼此独立。例如当前 ASan 策略把读写类型视为同一覆盖级别，当前 TSan 策略使用 $r\preceq_s w\preceq_s rw$；两者都允许移动普通 Observation，并沿两种方向在各自的 barrier 条件下传播覆盖。两者仍需检查区域、属性与执行条件。

每条边按方向记录其间可能改变检测状态的原因：同步 `sync`、释放 `free`，以及 sanitizer 附加的事实。可能不执行到后继的指令暂不记为原因（TODO）。内存对象按其分配根分为栈、堆、全局和未知。明确未被捕获的对象无视 `sync`，明确不在堆上的对象无视 `free`；sanitizer 可追加可无视的原因。ASan 的栈和全局对象还无视 `sync`，并把栈生命周期标记记为成对的打开与关闭事件：连续区间内一个 `end` 抵消此前一个 `start`，未配对的 `end` 阻断正向、未配对的 `start` 阻断反向；栈和未知对象受这些事件限制。TSan 视所有对象为可能被捕获、不附加事实，Clang `-O3` 下所有对象无视 `free`。对象分类、注册和验收见[独立 Barrier SPEC](docs/mair-barriers.md)。

记 $E^{\mathrm{cov}}_{f,s}(B)\subseteq E^D_{f,s}\cup E^P_{f,s}$ 为对内存对象 $B$ 开放的覆盖传播边集。见证 $o_1$ 与目标 $o_2$ 观察同一对象 $B$，每条边的两端必须属于同层 MAIR，跨 PP 覆盖需要在该边集上找到一条从见证到目标的路径。只有独立保留的 Observation $o_1$ 对 $o_2$ 满足 sanitizer 特定的 $\operatorname{covers}_s(o_1,o_2)$，且相应动态实例的区域与效果确实匹配，$o_1$ 才能作为删除 $o_2$ 的见证。$\operatorname{covers}_s$ 要求 $o_2$ 可删除，并要求区域包含、类型覆盖及属性兼容。$o_1$ 自身不可删除时仍可作为见证。区域包含必须针对被配对的动态实例解释。

## 5. 已实现变换的抽象边界

一次 pass 的抽象判断记为

$$
P\vdash_s(\mathcal M_f,G_{f,s})
\Rightarrow(\mathcal M'_f,G'_{f,s}).
$$

下列规则只陈述各类变换不能省略的前提。具体静态判定可以比这些语义前提更保守；一次规则应用仍需满足第 3 节的整体正确性义务。

**图收缩（SimplifyGraph）。** 若 $u\,E^D\,v$ 且 $v\,E^P\,u$，两个 PP 的 site 与 guard 具有兼容的执行语义，且 $u$ 的全部 Observation 可移动，则可将 $u$ 的 payload 下沉至 $v$ 并收缩图。跨基本块时，当前实现还要求两端处于同一最内层循环。互有无类型边并不足以允许收缩。

**冗余观测删除（ROE）。** 若独立且保留的 $o_1$ 在同一 PP 内或经允许的覆盖传播到达 $o_2$，并满足 $\operatorname{covers}_s(o_1,o_2)$，则可删除 $o_2$ 这一 Observation。覆盖必须同时处理动态区域包含、访问类型、属性和目标 Observation 的删除能力。当前实现中，两个常量大小的连续区间若不以相同的值命名地址，可以用 ScalarEvolution 证明两个起始地址之差为常量 $\Delta$，再按 $0\le\Delta$、$\Delta+|o_2|\le|o_1|$ 判断包含；此时还要求 $o_1$ 在 $o_2$ 不变的每个被迭代环中也不变。论证见 `docs/mair-loops.md` 的“常量差覆盖”段。

**同 PP 区域合并（LocationMerge）。** 只有在两个 Observation 属于同一 PP、语义兼容且可合并，并且 $\ell_1\cup\ell_2$ 可在目标处精确表达时，才能用一个 Observation 替代二者。替代 Observation 的类型为 $t_1\sqcup t_2$，并保留必要属性与来源。不能以包含未观测空隙的外包区间代替精确并集；当前 pass 不聚合周期区域。

**共同观测移动（CommonObservationMotion，CLI 名称 `com`）。** 若某个完整控制流分支集合的每条分支均有等价的可移动 Observation，并且带类型的图关系、目标值可用性和执行覆盖均成立，可在共同 PP 合并这些 Observation。提升和下沉分别使用各自方向的事实；任取一部分分支或仅凭共同支配节点不足以成立。

对基址和偏移相同的连续区域，若两侧长度都是 `SizeExpr`，则按表达式结构比较，包括类型、操作、叶子和操作数顺序。仅一侧使用 `SizeExpr` 时跳过该配对。移动前还需确认表达式中的 SSA 值在目标插入点可用，`BackedgeCount` 的循环头支配该处。例如 `callbr` 的结果可以在两个后继中用作长度，但使用这个结果的观测不能提升到 `callbr` 之前。

**循环不变观测移动（LIOM）。** 区域在循环中不变只是候选条件。移动还要求源与目标之间有合法的方向关系、目标处可求值，并保持原 PP 的执行条件。移至循环前时需证明适当的必执行关系；移至循环后时，条件执行与零次执行需由 guard 或等价条件处理。

**循环周期观测合并（LPOC）。** 对仿射地址序列 $p+i\,d$，只有在 Observation 可移动、源 PP 每轮恰执行一次、能给出合法的 trip count 表达式 $n$，并且存在通往出口的合法 post-dominance 与 barrier 关系、出口位置及所需值合法时，才可用相应的周期区域代表其所有动态观测。只有当区域的精确并集为连续区间时，才能改写为连续区域。知道地址可由循环表达式描述，并不等于知道该 PP 实际执行了多少次。

$n$ 不必是编译期可算的量，可以是运行时值。合法是指：$n$ 的操作数在出口处可用，且循环的每次调用经该出口离开时，$n$ 在出口处的值都恰等于源 PP 在这次调用中执行的次数。例如循环按读到的数据决定何时退出时，归纳变量在出口处的值为 $s+\mathrm{BTC}\cdot c$，在它不回绕的前提下，$n$ 可由该值反推（源 PP 在退出判断之前为 $\mathrm{BTC}+1$，之后为 $\mathrm{BTC}$）。不回绕须有依据：SCEV 证明的 no-wrap 标志，或变量至少 64 位且 $|c|=1$（循环跑不到 $2^{64}$ 轮）；不能依赖地址空间布局一类的推断。没有这样的变量时，$\mathrm{BTC}$ 由物化插入循环的 64 位计数器给出（表达式叶子 $\mathrm{backedges}(h)$，$h$ 为循环表头），与 XSan 自建循环计数器的做法相同；插入只发生在 apply 阶段。这样的观测在全部访问之后才发生：若原程序在到达出口之前就因这些访问而崩溃（如 SEGV），崩溃本身即视为可诊断的信号，不要求在崩溃前报告（第 3 节的延迟报告）。具体条件见 [循环结构说明](docs/mair-loops.md) 的“数据相关的出口”。

地址也可以是窄下标 $p+c\cdot\operatorname{zext}(i)$：$i=\{S,+,s\}$ 是本循环的 $w$ 位归纳变量，可能回绕；$c$ 循环不变，符号已知且 $|c|(2^w-1)<2^{N-1}$（$N$ 为地址索引宽度）。若 $s=2^q$ 且 $S<2^q$（或 $s=-2^q$ 且 $S\ge 2^w-2^q$），下标在回到 $S$ 之前不回绕，$n$ 次访问恰好访问 $p+c\,(S+k\,s)$（$0\le k<\min(n,2^{w-q})$），因此以 $\min(n,2^{w-q})$ 为 trip count、步长 $c\,s$ 的区域精确代表它们。其余起点、步长不是 $\pm 2^q$、符号扩展或 $c$ 不满足条件时，回绕后的足迹不是一个递推的前缀，不得用整个 $2^w$ 窗口代替，只能证明不回绕（此时地址本就是仿射的）或拒绝。具体条件见 [循环结构说明](docs/mair-loops.md) 的“窄下标回环访问”。

**对象边界消除（ObjectBoundsElimination，CLI 名称 `obe`，显式开启）。** 若 sanitizer 声明对象 $B$ 的前 $N$ 个字节在整个运行期间的任何访问都不会被报告（信任对象），且能证明 $o$ 可删除、在其 PP 的每次动态实例 $d$ 中都有 $\llbracket\ell_o\rrbracket_{\eta_d}\subseteq[B,B+N)$，则可删除 $o$。删除不需要见证 Observation：$o$ 的事件在 $\operatorname{Run}_s$ 下本来就不产生错误。区域包含针对 PP 处的值证明，对所有到达该 site 的执行成立，因而不依赖 guard。默认没有信任对象，该 pass 不改变任何 Observation，默认流水线也不含它。当前只有 ASan 在 `-mair-asan-obe` 下提供信任对象：大小精确（不可被其他定义替换）的常量全局，在 §3 的应用契约内，它们的界内字节不会被 init-order 检查或容器注解 poison。TSan 不检查越界，不提供信任对象。可变全局与堆对象不满足前提（容器注解、释放与并发 use-after-free），不在范围内。规则、证明方法与度量见 `docs/mair-object-bounds.md`。

以上是当前 MAIR graph pass 的范围。

## 6. 物化边界

MAIR 实例经目标选择与优化后，由 backend 将受支持的 PP 及其 Observation 物化为具体检查。物化前须确认 site 与 guard 合法、区域表达所需的操作数在目标位置可用、来源关联有效，并确认 backend 能发射所需语义；不满足条件的 PP 不能仅因 MAIR schema 可表达就被视为可物化。

在 clang 的 -O0 流水线中，sanitizer 不经过 MAIR，直接使用原生插桩（见 `docs/mair-loops.md` 的“适用范围”）。

因此，MAIR 的表达能力、各优化 pass 的适用域、具体 sanitizer 的目标选择与 backend 支持域分别定义。完整正确性要将这些阶段组合起来，在第 3 节的动态执行上验证；本文只给出这一义务及当前抽象的边界。
