# libxml2 端到端验收

在仓库根目录执行以下命令，使用本机的 XSan 源码离线验收。需要已构建的 `build/xclang`、LLVM 23 工具链及对应的 sanitizer runtime、CMake 和 Ninja。

```sh
LIBXML2_E2E_SOURCE=/home/camsyn/projects/XSan/evaluation/libxml2/repo \
  JOBS=4 METRICS_REPEAT=1 bash test-e2e/libxml2/run.sh
```

省略 `LIBXML2_E2E_SOURCE` 时，公共 runner 使用 `test-e2e/libxml2/source/` 缓存 GNOME libxml2 提交 `962bd10d01151d29190567e2d15ccf641be55063`。可通过 `LLVM_BIN` 选择 LLVM 工具目录。默认增量构建，更换编译器或 MAIR 插件后可设置 `E2E_REBUILD=1` 重新构建。

每个 ASan/TSan × baseline/MAIR 变体独立编译静态库和上游 `xmllint`，并用同一个 XPath 查询读取 `catalog.xml`。查询检查书的数量和顺序、实体解码后的书名、总页数及版次。全部匹配时输出 `edition="spring"` 属性并返回 0。若合法 XML 的内容不满足这些条件，节点集为空，`xmllint` 返回 11。

四种变体的体积、插桩、耗时及 perf 结果保存在 `test-e2e/libxml2/build/metrics/`。计时包含 `xmllint` 进程启动和文件读取。
