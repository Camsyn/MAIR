# libpng E2E

在仓库根目录运行 `bash test-e2e/libpng/run.sh`。需要已构建的 `build/xclang`、LLVM 23 工具与 sanitizer runtime、CMake、Ninja、系统 zlib 开发包和 GNU coreutils。

公共 runner 首次取回提交 `92c853c34e41570504baa48b8a8169e53b188324`，缓存在本目录的 `source/`。已有该版本检出时可以离线运行。

```sh
LIBPNG_E2E_SOURCE=/home/camsyn/projects/XSan/evaluation/libpng/repo \
  JOBS=4 METRICS_REPEAT=1 bash test-e2e/libpng/run.sh
```

`evaluation/libpng` 用静态库和 OSS-Fuzz driver 运行模糊测试。本 case 同样静态链接 libpng，driver 使用上游 `pngtest.c`。ASan 和 TSan 的 baseline、MAIR 四个变体分别运行 `pngtest --strict`，读取该提交自带的 91×69 交错 RGBA 样本 `pngtest.png`，重新编码并按上游严格模式校验。每个变体在自己的 `build/<sanitizer>/<variant>/` 下生成 `pngout.png`，以进程退出码判定验收结果。

再次运行时 Ninja 增量构建。更换编译器或 MAIR 插件后使用 `E2E_REBUILD=1` 从头构建。体积、插桩点数、耗时与 perf 指标位于 `build/metrics/`。`METRICS_REPEAT=1` 适合功能验收。
