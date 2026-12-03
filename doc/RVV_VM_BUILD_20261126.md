# VM (Ubuntu 22.04 x86_64) RISC-V RVV 交叉编译记录（2026-11-26）

## 结果
- 构建目录：`cmake_targets/ran_build/rv64-cross-kmh-v-release`
- `bash scripts/build-oai-native.sh` -> `BUILD_OK: RVV 构建完成`
- 产物（ELF64 RISC-V，Tag_RISCV_arch 含 v1p0/zvl128b）：
  | 文件 | 字节 | md5 |
  |---|---|---|
  | nr-softmodem | 141322296 | 62de79b93386939e919336e71db58373 |
  | nr-uesoftmodem | 53456744 | 07b9cc75b7d046b0e8ee760f7a77c48a |
  | librfsimulator.so | 1027104 | bb6459b9618fab5123831fd4fc99ff01 |
  | libdfts.so | 937816 | - |
  | libldpc.so | 3986760 | - |
  | libparams_libconfig.so | 113976 | - |

## 工具链
安装脚本：`ext/install-x86-riscv64-toolchain.sh`（已按本机 jammy 修改）
- 交叉编译器：jammy `gcc-12-riscv64-linux-gnu` 12.3.0（241 上为 noble gcc-13.3，故产物尺寸/md5 不同）
- sysroot：`ext/toolchain/x86_64-riscv64/sysroot`（**jammy** riscv64 ports 包，与 gcc-12 同代）
- asn1c：`ext/asn1c/install-host-x86_64/bin/asn1c`（由 `ext/asn1c/source-oai-pinned` 构建）

## 为跑通做的修改（重要）
1. `git submodule update --init --depth 1 ext/simde/source ext/asn1c/source-oai-pinned`
2. 安装脚本：
   - host 包改为 `gcc-12/g++-12/cpp-12-riscv64-linux-gnu`（jammy 上 noble 交叉 gcc 需 glibc>=2.38，跑不起来）
   - 目标 sysroot 由 noble 改为 **jammy**（noble sysroot 的 libconfig 需要 `__isoc23_strtol@GLIBC_2.38`，与 jammy gcc-12 不匹配，ld 还会 2.38 assertion/segfault）
   - ports 镜像改为 `https://mirrors.aliyun.com/ubuntu-ports`（ports.ubuntu.com 约 49KB/s）
   - host deb 下载加 `.done` 标记，重跑不重复下载
   - **解包 host deb 时跳过 i386 包**（i386 的 gcc/cc1 会覆盖 amd64 版本）
3. `ext/toolchain/x86_64-riscv64/bin/{gcc,g++,pkg-config}` 包装脚本加
   `export LD_LIBRARY_PATH=$PREFIX/usr/lib/x86_64-linux-gnu`（cc1 需要 libisl.so.23 等）
4. 生成的 `oai-riscv64-toolchain.cmake` 追加
   `set(CMAKE_LIBRARY_ARCHITECTURE "riscv64-linux-gnu")`（否则 cmake 找不到 sysroot 下 multiarch 的 libsctp 等）
5. GCC 12 构建需要 SIMDe 的 RISC-V `pause` 兼容补丁。在仓库根目录执行一次：
   ```bash
   git -C ext/simde/source apply "$PWD/ext/simde/simde-riscv-gcc12-pause.patch"
   ```
   GCC 13 及以上使用 `__builtin_riscv_pause()`，较低版本使用 `nop`。
6. 根 `CMakeLists.txt`（`add_library(PHY_UE ...)` 之后）：`openair1/PHY/LTE_UE_TRANSPORT/dlsch_llr_computation.c`
   用 gcc-12 `-O3` 时单函数超过 1MiB，链接报 `R_RISCV_JAL ... truncated to fit`；
   为该文件单独设置 `COMPILE_OPTIONS "-O1;-fno-inline-functions;-fno-inline"`（只影响 LTE 仿真器 ulsim/dlsim/lte-uesoftmodem）

## 校验
- `readelf -h`：ELF64 / Machine: RISC-V
- `readelf -A`：Tag_RISCV_arch 含 `v1p0`、`zve64d`、`zvl128b`
- `qemu-riscv64-static -L sysroot -E LD_LIBRARY_PATH=<build> nr-uesoftmodem --help` 可运行（qemu 6.2 无 RVV1.0，故不带 -cpu v）
- 源码补丁仍在：`executables/nr-ue.c:907` warmup_rounds、两个 SSE 文件的 `|| defined(__riscv)`
