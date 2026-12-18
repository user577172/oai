#!/usr/bin/env bash
# 构建含 RISC-V V 扩展（RVV）的 OAI（gNB + nrUE + librfsimulator）
#
#   用途：产出一套能在香山 FPGA / TRACERTL 里跑的 RV64V 二进制
#   产物：$ROOT/cmake_targets/ran_build/rv64-cross-kmh-v-release/
#         （x86 主机交叉编译）或 rv64-kmh-v-release/（在 RISC-V 主机上原生编译）
#   用法：
#     ./build-oai-native.sh                  # 默认使用 GCC 16 全量构建（-march=rv64gcv）
#     OAI_USE_GCC16=0 ./build-oai-native.sh  # 回退到 ext/toolchain 自带的 gcc-12
#     OAI_RISCV_ARCH=rv64gcv_zba ./build-oai-native.sh
#     JOBS=16 ./build-oai-native.sh          # 限制并行度
#
#   说明：openair1/PHY/CODING/3gpplte_turbo_decoder_sse_{8,16}bit.c 的向量声明
#   只对 x86/ARM 开放，RISC-V 会 "undeclared" 编译失败；本脚本会自动补
#   `|| defined(__riscv)`（已补过则跳过），走 simde 仿真路径。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
ok() { printf '  [ok] %s\n' "$*"; }

HOST_ARCH="$(uname -m)"
SIMDE_INCLUDE="$ROOT/ext/simde"
ARCH="${OAI_RISCV_ARCH:-rv64gcv}"
ABI="${OAI_RISCV_ABI:-lp64d}"
JOBS="${JOBS:-}"
USE_GCC16="${OAI_USE_GCC16:-1}"
GCC16_ROOT="${OAI_GCC16_ROOT:-$HOME/riscv-toolchain/opt/riscv-gcc16}"
B2_RVV=0
# Ubuntu cross packages are unpacked privately. Keep the host and target C libraries separate.
if [[ "$HOST_ARCH" == x86_64 && "$USE_GCC16" == 1 && -x "$HOME/.local/oai35/stonking/tool/usr/bin/riscv64-linux-gnu-gcc-16" && -z ${OAI_GCC16_ROOT:-} ]]; then
  B2_RVV=1
  GCC16_ROOT=$HOME/.local/oai35/stonking/tool/usr
  OAI_CROSS_PREFIX=${OAI_CROSS_PREFIX:-$HOME/riscv-toolchain/oai-jammy-gcc16}
  JOBS=${JOBS:-18}
  export CPM_SOURCE_CACHE=${CPM_SOURCE_CACHE:-$HOME/.cache/cpm}
fi

JOBS=${JOBS:-$(nproc)}
[[ "$ARCH" =~ ^rv64.*v ]] || die "本脚本只构建含 V 扩展的 RV64（当前 OAI_RISCV_ARCH=$ARCH）"
[[ -f "$SIMDE_INCLUDE/simde/x86/gfni.h" ]] || die "缺少项目内 SIMDe 头文件：$SIMDE_INCLUDE"

echo "== 1/4 选择工具链 =="
case "$HOST_ARCH" in
  riscv64)
    MODE=native
    TOOLCHAIN="$ROOT/ext/toolchain/rv64-gcc-16"
    SYSROOT="$TOOLCHAIN/sysroot"
    BUILD="${K3_OAI_BUILD:-$ROOT/cmake_targets/ran_build/rv64-kmh-v-release}"
    CC_BIN="$TOOLCHAIN/bin/riscv64-linux-gnu-gcc"
    CXX_BIN="$TOOLCHAIN/bin/riscv64-linux-gnu-g++"
    [[ -x "$CC_BIN" ]] || CC_BIN="$TOOLCHAIN/bin/gcc"
    [[ -x "$CXX_BIN" ]] || CXX_BIN="$TOOLCHAIN/bin/g++"
    CROSS_PREFIX="$(dirname "$CC_BIN")/riscv64-linux-gnu-"
    cmake_cross_args=()
    ;;
  x86_64|amd64)
    MODE=cross
    TOOLCHAIN="${OAI_CROSS_PREFIX:-$ROOT/ext/toolchain/x86_64-riscv64}"
    SYSROOT="$TOOLCHAIN/sysroot"
    BUILD="${OAI_BUILD_DIR:-$ROOT/cmake_targets/ran_build/rv64-cross-kmh-v-release}"
    if [[ "$USE_GCC16" == "1" ]]; then
      gcc_prefix="$GCC16_ROOT/bin/riscv64-unknown-linux-gnu-"
      gcc_suffix=""
      if [[ -x "$GCC16_ROOT/bin/riscv64-linux-gnu-gcc-16" ]]; then
        gcc_prefix="$GCC16_ROOT/bin/riscv64-linux-gnu-"
        gcc_suffix="-16"
      fi
      [[ -x "${gcc_prefix}gcc$gcc_suffix" ]] || die "缺少 GCC 16 交叉编译器：${gcc_prefix}gcc$gcc_suffix"
      [[ -x "${gcc_prefix}g++$gcc_suffix" ]] || die "缺少 G++ 16 交叉编译器：${gcc_prefix}g++$gcc_suffix"
      [[ -f "$SYSROOT/usr/lib/gcc/riscv64-linux-gnu/12/libstdc++.so" ]] || die "sysroot 缺少 jammy libstdc++-12：$SYSROOT/usr/lib/gcc/riscv64-linux-gnu/12/libstdc++.so"

      WRAP_DIR="$TOOLCHAIN/gcc16-wrappers"
      HOST_TOOLS_DIR="$WRAP_DIR/host-tools"
      mkdir -p "$WRAP_DIR" "$HOST_TOOLS_DIR"

      # GCC 16 生成的 RVV 1.0 指令无法在旧版 qemu-riscv64-static 6.2 中执行；
      # 为构建期代码生成工具 genids / _check_vcd 编译原生 x86_64 版本，避免 SIGILL
      HOST_CC="$(command -v gcc-11 || command -v gcc)"
      if [[ ! -x "$HOST_TOOLS_DIR/genids" || "$ROOT/common/utils/T/genids.c" -nt "$HOST_TOOLS_DIR/genids" ]]; then
        "$HOST_CC" -O2 "$ROOT/common/utils/T/genids.c" -o "$HOST_TOOLS_DIR/genids"
      fi
      if [[ ! -x "$HOST_TOOLS_DIR/_check_vcd" || "$ROOT/common/utils/T/check_vcd.c" -nt "$HOST_TOOLS_DIR/_check_vcd" ]]; then
        "$HOST_TOOLS_DIR/genids" "$ROOT/common/utils/T/T_messages.txt" "$HOST_TOOLS_DIR/T_IDs.h"
        (cd "$ROOT/common/utils/T" && xxd -i T_messages.txt "$HOST_TOOLS_DIR/T_messages.txt.h")
        "$HOST_CC" -O2 -Wall \
          -I"$HOST_TOOLS_DIR" -I"$ROOT" -I"$ROOT/common/utils/T" \
          -I"$ROOT/common/utils" \
          -I"$ROOT/common/utils/itti" \
          -I"$ROOT/openair2/COMMON" \
          -I"$ROOT/common/utils/T/tracer" \
          "$ROOT/common/utils/T/check_vcd.c" \
          "$ROOT/common/utils/T/tracer/database.c" \
          "$ROOT/common/utils/T/tracer/utils.c" \
          -o "$HOST_TOOLS_DIR/_check_vcd" -lm -pthread
      fi

      emulator="$TOOLCHAIN/bin/qemu-riscv64-static"
      if (( B2_RVV )); then
        emulator="$GCC16_ROOT/bin/qemu-riscv64"
        [[ -x "$emulator" ]] || die "缺少 RVV 模拟器：$emulator"
      fi
      cat <<WRAP_EOF > "$WRAP_DIR/qemu-emu"
#!/usr/bin/env bash
prog="\$1"
shift
case "\$(basename "\$prog")" in
  genids)
    exec "$HOST_TOOLS_DIR/genids" "\$@"
    ;;
  _check_vcd)
    exec "$HOST_TOOLS_DIR/_check_vcd" "\$@"
    ;;
  *)
    exec "$emulator" -L "$SYSROOT" "\$prog" "\$@"
    ;;
esac
WRAP_EOF

      cat <<WRAP_EOF > "$WRAP_DIR/gcc"
#!/usr/bin/env bash
compiling=0
for arg in "\$@"; do
  case "\$arg" in
    -c|-S|-E|-M|-MM|-MM*|--version|-v|-dumpmachine|-dumpversion)
      compiling=1
      break
      ;;
  esac
done
if [[ "\$compiling" -eq 1 ]]; then
  exec "${gcc_prefix}gcc$gcc_suffix" \\
    --sysroot="$SYSROOT" \\
    -mcmodel=medany \\
    -isystem "$SYSROOT/usr/include/riscv64-linux-gnu" \\
    "\$@"
else
  exec "${gcc_prefix}gcc$gcc_suffix" \\
    --sysroot="$SYSROOT" \\
    -mcmodel=medany \\
    -isystem "$SYSROOT/usr/include/riscv64-linux-gnu" \\
    -B"$SYSROOT/usr/lib/riscv64-linux-gnu" \\
    -L"$SYSROOT/usr/lib/gcc/riscv64-linux-gnu/12" \\
    -L"$SYSROOT/usr/lib/riscv64-linux-gnu" \\
    -Wl,-rpath-link,"$SYSROOT/usr/lib/riscv64-linux-gnu:$SYSROOT/lib/riscv64-linux-gnu" \\
    "\$@" \\
    -Wl,--as-needed -lm
fi
WRAP_EOF

      cat <<WRAP_EOF > "$WRAP_DIR/g++"
#!/usr/bin/env bash
compiling=0
for arg in "\$@"; do
  case "\$arg" in
    -c|-S|-E|-M|-MM|-MM*|--version|-v|-dumpmachine|-dumpversion)
      compiling=1
      break
      ;;
  esac
done
if [[ "\$compiling" -eq 1 ]]; then
  exec "${gcc_prefix}g++$gcc_suffix" \\
    --sysroot="$SYSROOT" \\
    -mcmodel=medany \\
    -nostdinc++ \\
    -isystem "$SYSROOT/usr/include/c++/12" \\
    -isystem "$SYSROOT/usr/include/riscv64-linux-gnu/c++/12" \\
    -isystem "$SYSROOT/usr/include/c++/12/backward" \\
    -isystem "$SYSROOT/usr/include/riscv64-linux-gnu" \\
    "\$@"
else
  exec "${gcc_prefix}g++$gcc_suffix" \\
    --sysroot="$SYSROOT" \\
    -mcmodel=medany \\
    -nostdinc++ \\
    -isystem "$SYSROOT/usr/include/c++/12" \\
    -isystem "$SYSROOT/usr/include/riscv64-linux-gnu/c++/12" \\
    -isystem "$SYSROOT/usr/include/c++/12/backward" \\
    -isystem "$SYSROOT/usr/include/riscv64-linux-gnu" \\
    -B"$SYSROOT/usr/lib/riscv64-linux-gnu" \\
    -L"$SYSROOT/usr/lib/gcc/riscv64-linux-gnu/12" \\
    -L"$SYSROOT/usr/lib/riscv64-linux-gnu" \\
    -Wl,-rpath-link,"$SYSROOT/usr/lib/riscv64-linux-gnu:$SYSROOT/lib/riscv64-linux-gnu" \\
    "\$@" \\
    -Wl,--as-needed -lm
fi
WRAP_EOF
      chmod +x "$WRAP_DIR/gcc" "$WRAP_DIR/g++" "$WRAP_DIR/qemu-emu"

      TC_CMAKE="$WRAP_DIR/oai-riscv64-gcc16-toolchain.cmake"
      cat <<CMAKE_EOF > "$TC_CMAKE"
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR riscv64)
set(CMAKE_SYSROOT "$SYSROOT")
set(CMAKE_C_COMPILER "$WRAP_DIR/gcc")
set(CMAKE_CXX_COMPILER "$WRAP_DIR/g++")
set(CMAKE_ASM_COMPILER "$WRAP_DIR/gcc")
set(CMAKE_AR "${gcc_prefix}ar")
set(CMAKE_RANLIB "${gcc_prefix}ranlib")
set(CMAKE_STRIP "${gcc_prefix}strip")
set(CMAKE_FIND_ROOT_PATH "$SYSROOT")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_CROSSCOMPILING_EMULATOR "$WRAP_DIR/qemu-emu")
set(CMAKE_LIBRARY_ARCHITECTURE "riscv64-linux-gnu")
set(CMAKE_C_LIBRARY_ARCHITECTURE "riscv64-linux-gnu")
set(CMAKE_CXX_LIBRARY_ARCHITECTURE "riscv64-linux-gnu")
CMAKE_EOF

      CC_BIN="$WRAP_DIR/gcc"
      CXX_BIN="$WRAP_DIR/g++"
      CROSS_PREFIX="$gcc_prefix"
      cmake_cross_args=(-DCMAKE_TOOLCHAIN_FILE="$TC_CMAKE")
    else
      CC_BIN="$TOOLCHAIN/bin/riscv64-linux-gnu-gcc"
      CXX_BIN="$TOOLCHAIN/bin/riscv64-linux-gnu-g++"
      [[ -x "$CC_BIN" ]] || CC_BIN="$TOOLCHAIN/bin/gcc"
      [[ -x "$CXX_BIN" ]] || CXX_BIN="$TOOLCHAIN/bin/g++"
      CROSS_PREFIX="$(dirname "$CC_BIN")/riscv64-linux-gnu-"
      cmake_cross_args=(-DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN/oai-riscv64-toolchain.cmake")
    fi
    ;;
  *) die "不支持的构建主机架构：$HOST_ARCH" ;;
esac

CMAKE_BIN="$(command -v cmake || true)"
NINJA_BIN="$(command -v ninja || true)"
PKG_CONFIG_BIN="$TOOLCHAIN/bin/pkg-config"
[[ -x "$PKG_CONFIG_BIN" ]] || PKG_CONFIG_BIN="$(command -v pkg-config || true)"
# asn1c 必须与构建主机同架构：交叉编译时用 x86_64 版，本地编译时用 pinned 版
HOST_ASN1C="$ROOT/ext/asn1c/install-host-x86_64/bin/asn1c"
PINNED_ASN1C="$ROOT/ext/asn1c/install-oai-pinned/bin/asn1c"
if [[ "$MODE" == cross && -x "$HOST_ASN1C" ]]; then
  ASN1C="$HOST_ASN1C"
elif [[ -x "$PINNED_ASN1C" ]]; then
  ASN1C="$PINNED_ASN1C"
else
  ASN1C="$HOST_ASN1C"
fi

for tool in "$CC_BIN" "$CXX_BIN" "$CMAKE_BIN" "$NINJA_BIN" "$PKG_CONFIG_BIN" "$ASN1C"; do
  [[ -n "$tool" && -x "$tool" ]] || die "缺少构建工具：$tool"
done
[[ -d "$SYSROOT/usr/include" ]] || die "目标 sysroot 不完整：$SYSROOT"
[[ "$("$CC_BIN" -dumpmachine)" == riscv64* ]] || die "$CC_BIN 不是 RISC-V 编译器"
ok "模式 $MODE，编译器 $CC_BIN ($("$CC_BIN" --version | head -n 1))"

# 切换编译器时保留既有产物，要求为新工具链单独指定构建目录。
if [[ -f "$BUILD/CMakeCache.txt" ]]; then
  OLD_CC="$(awk -F= '/^CMAKE_C_COMPILER:/ {print $2; exit}' "$BUILD/CMakeCache.txt" || true)"
  if [[ -n "$OLD_CC" && "$OLD_CC" != "$CC_BIN" ]]; then
    echo "  [info] 检测到编译器变更 ($OLD_CC -> $CC_BIN)，保留旧构建目录 $BUILD"
    die "编译器变更。请通过 OAI_BUILD_DIR 指定新的构建目录。"
  fi
fi

echo "== 2/4 给 SSE 解码器补 RISC-V 分支 =="
PATCHED=0
for f in openair1/PHY/CODING/3gpplte_turbo_decoder_sse_8bit.c \
         openair1/PHY/CODING/3gpplte_turbo_decoder_sse_16bit.c; do
  [[ -f "$ROOT/$f" ]] || die "缺少源文件：$ROOT/$f"
  if grep -q 'defined(__riscv)' "$ROOT/$f"; then
    ok "$(basename "$f") 已有 __riscv 分支"
    continue
  fi
  sed -i \
    -e 's/#if defined(__x86_64__) *|| *defined(__i386__)/#if defined(__x86_64__) || defined(__i386__) || defined(__riscv)/g' \
    "$ROOT/$f"
  PATCHED=$((PATCHED + 1))
done
[[ $PATCHED -eq 0 ]] || ok "已补丁 $PATCHED 个文件"

echo "== 3/4 配置并编译（-march=$ARCH -mabi=$ABI，-j$JOBS）=="
ISA_FLAGS="-march=$ARCH -mabi=$ABI"
export CFLAGS="${CFLAGS:+$CFLAGS }$ISA_FLAGS -fno-var-tracking-assignments -I$SIMDE_INCLUDE"
export CXXFLAGS="${CXXFLAGS:+$CXXFLAGS }$ISA_FLAGS -fno-var-tracking-assignments -I$SIMDE_INCLUDE"
export ASFLAGS="${ASFLAGS:+$ASFLAGS }$ISA_FLAGS"
export LDFLAGS="${LDFLAGS:+$LDFLAGS }$ISA_FLAGS"
extra=()
targets=()
checked=(nr-softmodem nr-uesoftmodem librfsimulator.so libdfts.so libldpc.so libparams_libconfig.so)
if (( B2_RVV )); then
  # Use Jammy startup objects. The toolchain's own crt objects require RVA23.
  LDFLAGS+=" -B$SYSROOT/usr/lib/gcc/riscv64-linux-gnu/12/ -Wl,--as-needed"
  extra=(-DCMAKE_MODULE_LINKER_FLAGS="$LDFLAGS" -DCMAKE_SHARED_LINKER_FLAGS="$LDFLAGS" -DENABLE_TELNETSRV=ON)
  targets=(--target nr-softmodem oai_usrpdevif coding dfts ldpc ldpc_orig params_libconfig params_yaml telnetsrv nr-uesoftmodem rfsimulator)
  checked+=(liboai_usrpdevif.so libcoding.so libldpc_orig.so libparams_yaml.so libtelnetsrv.so)
fi
export PKG_CONFIG_SYSROOT_DIR="$SYSROOT"
export PKG_CONFIG_LIBDIR="$SYSROOT/usr/lib/riscv64-linux-gnu/pkgconfig:$SYSROOT/usr/lib/pkgconfig:$SYSROOT/usr/share/pkgconfig"
if [[ "$MODE" == cross && "$USE_GCC16" == "1" ]]; then
  export PATH="$GCC16_ROOT/bin:$TOOLCHAIN/bin:$PATH"
else
  export PATH="$TOOLCHAIN/bin:$PATH"
fi

printf 'OAI root : %s\n构建目录 : %s\nISA      : %s / %s\nsysroot  : %s\n' \
  "$ROOT" "$BUILD" "$ARCH" "$ABI" "$SYSROOT"

"$CMAKE_BIN" -S "$ROOT" -B "$BUILD" -G Ninja \
  "${cmake_cross_args[@]}" "${extra[@]}" \
  -DCMAKE_MAKE_PROGRAM="$NINJA_BIN" \
  -DPKG_CONFIG_EXECUTABLE="$PKG_CONFIG_BIN" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$CC_BIN" \
  -DCMAKE_CXX_COMPILER="$CXX_BIN" \
  -DCMAKE_C_FLAGS="$CFLAGS" \
  -DCMAKE_CXX_FLAGS="$CXXFLAGS" \
  -DCMAKE_ASM_FLAGS="$ASFLAGS" \
  -DCMAKE_EXE_LINKER_FLAGS="$LDFLAGS" \
  -DASN1C_EXEC="$ASN1C" \
  -DOAI_ENABLE_RVV=ON -DOAI_RISCV_ARCH="$ARCH" \
  -DOAI_RISCV_ABI="$ABI" \
  -DOAI_USRP=ON \
  -DUHD_DIR="$SYSROOT/usr/lib/riscv64-linux-gnu/cmake/uhd" \
  -DENABLE_SCOPE=OFF \
  -DENABLE_LDPC_CUDA=OFF \
  -DAVX2=OFF \
  -DAVX512=OFF \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# T_IDs.h 由 genids 生成；部分目标未声明该依赖，-j 并行时会竞态，先单独生成
"$CMAKE_BIN" --build "$BUILD" --target generate_T -j 4
if ! "$CMAKE_BIN" --build "$BUILD" "${targets[@]}" -j "$JOBS"; then
  echo "并行构建失败，重试一次"
  "$CMAKE_BIN" --build "$BUILD" "${targets[@]}" -j "$JOBS"
fi

echo "== 4/4 校验产物 =="
READELF="${CROSS_PREFIX}readelf"
OBJDUMP="${CROSS_PREFIX}objdump"
[[ -x "$READELF" ]] || READELF="$(command -v readelf || true)"
[[ -x "$OBJDUMP" ]] || OBJDUMP="$(command -v objdump || true)"
for f in "${checked[@]}"; do
  elf="$BUILD/$f"
  [[ -f "$elf" ]] || die "缺少产物：$elf"
  machine="$("$READELF" -h "$elf" 2>/dev/null | awk -F: '/Machine:/ {gsub(/^ +/,"",$2); print $2}')"
  case "$machine" in
    *RISC-V*) ;;
    *) die "$elf 不是 RISC-V ELF（Machine=$machine）" ;;
  esac
  if "$READELF" -A "$elf" 2>/dev/null | grep -q 'Tag_RISCV_arch:.*_v[0-9]'; then
    vflag="V-ext:yes"
  else
    die "$elf 未标记 RVV"
  fi
  rvv_cnt="n/a"
  if [[ -n "$OBJDUMP" && -x "$OBJDUMP" ]]; then
    rvv_cnt="$("$OBJDUMP" -d "$elf" 2>/dev/null | grep -cE '[[:space:]]v(set[i]?vli|le[0-9]|se[0-9])' || true)"
  fi
  if (( B2_RVV )) && [[ "$f" == nr-softmodem || "$f" == nr-uesoftmodem ]]; then
    [[ "$rvv_cnt" =~ ^[1-9][0-9]*$ ]] || die "未在 $elf 中确认 RVV 指令"
  fi
  printf '  [ok] %-24s %10s 字节  %s  RVV(vset/vle/vse):%s\n' "$f" "$(stat -c%s "$elf")" "$vflag" "$rvv_cnt"
done

cat <<EOF

BUILD_OK: RVV 构建完成（编译器：$("$CC_BIN" --version | head -n 1)）
  构建目录 : $BUILD
  架构 : $ARCH / $ABI
EOF
