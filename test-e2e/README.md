# MAIR 端到端测试

`test-e2e/run` 从固定版本的项目构建实际程序，用相同输入比较原生 sanitizer 和启用 MAIR 的构建。需要 Linux ELF 环境、Python 3.11+、Git、CMake、Ninja、GNU Make、zlib 开发包、已构建的 `build/xclang` 和 `build/xclang++`，以及 LLVM 23 的 Clang、LLD、libc++ 和 sanitizer runtime。`--llvm-bin` 或 `LLVM_BIN` 用来选择 LLVM 工具目录。

```sh
test-e2e/run --list
test-e2e/run --case libpng --opt Og
test-e2e/run --case libpng libxml2 --opt O0 O1 O2 O3 Og --cache-dir /data/mair-e2e
test-e2e/run --case sqlite3 --offline --sanitizer asan --repeat 1
```

默认使用 O2，运行 ASan 和 TSan 的 baseline、MAIR 两种构建，各记录五次耗时。`--variant` 可选择单侧，`--repeat 1` 用于快速验收。O0 下编译器关闭 MAIR，仍执行两侧功能校验，报告中的变化率显示 `N/A`。`Og` 始终按实际传给编译器的级别标记。7zip 支持含空格的缓存根目录，源码和构建目录按默认布局放在同一缓存根下。

## 目录和缓存

`cases/<name>/` 存放构建配方、固定版本、功能断言及自有小样例。`metrics/` 负责 ELF 和硬件指标，`report.py` 生成 Markdown。运行时默认使用仓库根目录的 `.cache/test-e2e/`。通过 `--cache-dir` 可更换整个缓存根，多个运行可共享同一份源码。

| 缓存目录 | 内容 |
|---|---|
| `sources/<依赖>/<版本>/` | 被选用例需要的 Git 提交或经 SHA-256 校验的 ZIP 及解压目录。`--offline` 要求已填好缓存。 |
| `builds/<用例>/<优化级别>/<sanitizer>/<variant>/<配置摘要>/` | 编译日志、链接映射、目标程序和已验证的构建配置。源码配方、优化选项、编译器或插件变化会产生新的构建目录。 |
| `runs/<运行编号>/` | `manifest.json` 记录运行状态，`results.json` 保存每次耗时和原始指标，`summary.md` 汇总各组配对结果。每次工作负载使用独立目录保存输出。 |

## 测量范围

| 用例 | 固定工作负载 |
|---|---|
| 7zip | 生成确定性输入，压缩、测试、解压并逐字节校验。计时包含 Python、输入准备和文件系统操作。 |
| JsonCpp | 核对字段、类型及错误输入，重复解析五个固定的上游 JSON 文件。 |
| libpng | 以 `pngtest --strict` 对上游固定图像执行读写往返。 |
| libxml2 | 对固定 XML 查询节点数量、顺序、转义后的内容和属性。 |
| RE2 | 验证匹配与捕获，重复扫描固定文本并核对计数及总和。 |
| SQLite | 先用本地 SQL 检查查询结果，再重放 SQLite 3.33.0 的内存数据库 `speedtest1` 主测试集。 |

每组先执行功能校验，然后交替运行两种变体。逐次 wall time 以纳秒保存，报告展示中位数、范围及样本数。计时包含目标进程启动和表中工作负载，单次采样标为 `smoke`。构建、静态指标和额外的 perf 运行在计时区间外。比较性能时应在相同机器和输入上使用多次采样。

`binary_bytes` 是 ELF 文件大小，`text_bytes` 是最终 ELF 的 `.text` 节大小。`static_check_refs` 统计 LLD 链接映射中进入该节的项目对象和归档成员里、指向已识别 sanitizer 内存访问回调的重定位引用。该口径仅覆盖这些直接引用。硬件事件按可用性逐项显示数值或原因，负载失败时运行返回非零。

运行测试框架自身的回归检查：

```sh
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s test-e2e/tests -v
```
