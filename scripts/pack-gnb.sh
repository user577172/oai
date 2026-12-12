#!/usr/bin/env bash
# 241 / cachefix. Run as xsai-6g.
set -euo pipefail
S=$(dirname "$(readlink -f "$0")")
ROOT=$(dirname "$S")
P=$HOME/scope-kmh-minimal4-cachefix-20261110
fail() { echo "停止：$*" >&2; exit 1; }
[[ $EUID != 0 ]] || fail '请用普通用户执行此脚本，脚本会在需要时调用 sudo。'

# Prepare the cachefix image. Never stop a running FPGA or reload the driver.
mode=${1:-pack}
case "$mode" in pack|--build|--stage) ;; *) fail '用法 ~/oai/scripts/pack-gnb.sh [--build|--stage]' ;; esac
rel=cmake_targets/ran_build/rv64-cross-kmh-v-release
A=$P/guest-apps/oai
B=$ROOT/$rel
D=$A/$rel
[[ -d $D && -x $P/rebuild_guest.sh ]] || fail '检查 cachefix 工程和 guest-apps'
cache=$HOME/.cache/oai-kmh
mkdir -p "$cache"
exec 9>"$cache/pack.lock"
flock -n 9 || fail '有其他打包任务'
if [[ $mode != --stage ]]; then
  (cd "$P" && ./rebuild_guest.sh --inspect) || fail '预检未通过。若板卡正在运行，请待本轮测试结束后再打包。'
fi
libs=(libcoding.so libdfts.so libldpc.so libldpc_orig.so libparams_libconfig.so libparams_yaml.so)
if [[ $mode == --build ]]; then
  gcc=$HOME/riscv-toolchain/oai-jammy-gcc16/gcc16-wrappers/gcc
  grep -Fqx "CMAKE_C_COMPILER:STRING=$gcc" "$B/CMakeCache.txt" || fail '构建目录和 GCC16 不匹配'
  "$gcc" --version | head -n 1
  cmake --build "$B" --target nr-softmodem oai_usrpdevif -j8
  for f in nr-softmodem liboai_usrpdevif.so "${libs[@]}"; do
    file -L "$B/$f" | grep -F 'RISC-V' >/dev/null || fail "非 RISC-V 文件 $f"
  done
  for f in nr-softmodem liboai_usrpdevif.so "${libs[@]}"; do
    install -m0755 "$B/$f" "$D/$f"; cmp "$B/$f" "$D/$f"
  done
fi
for f in nr-softmodem liboai_usrpdevif.so "${libs[@]}"; do
  file -L "$D/$f" | grep -F 'RISC-V' >/dev/null || fail "检查 $D/$f"
done
[[ $(readlink -f "$D/liboai_device.so") == "$D/liboai_usrpdevif.so" ]] || fail '检查设备驱动软链接'
for f in "$A"/runtime-libs/usr/share/uhd/images/{usrp_b200_fw.hex,usrp_b210_fpga.bin} \
         "$A"/runtime-libs/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1 \
         "$A"/ext/cn5gcorenetwork/config/{rf.env,runtime.env} \
         "$A"/ext/cn5gcorenetwork/scripts/run-xiangshan-cn5g.sh \
         "$P/guest-overlay/usr/lib/oai-fourcore/gnb-fourcore.conf"; do
  [[ -s $f ]] || fail "缺少 $f"
done
for f in "$S"/{gnb,run-cfg40}.sh "$A/scripts/b210-window.sh"; do sh -n "$f"; done
install -m0755 "$S/gnb.sh" "$S/run-cfg40.sh" "$A/"
out=$(mktemp -d "$cache/apps-XXXXXXXX")
trap 'rm -f -- "$out/apps.squashfs"; rmdir -- "$out"' EXIT
img=$out/apps.squashfs
mksquashfs "$P/guest-apps" "$img" -noappend -all-root -no-xattrs -comp zstd -Xcompression-level 15 -processors 4 -no-progress -quiet
for f in gnb.sh run-cfg40.sh scripts/b210-window.sh "$rel/nr-softmodem" "$rel/liboai_usrpdevif.so"; do
  unsquashfs -processors 4 -cat "$img" "oai/$f" | cmp - "$A/$f"
done
echo 'SquashFS OK'
if [[ $mode == --stage ]]; then
  mv -- "$img" "$cache/verified.squashfs"
  echo '已验证 guest-apps，当前固件未切换。停板后运行 ~/oai/scripts/pack-gnb.sh。'; exit 0
fi
cd "$P"
./rebuild_guest.sh --apps-image "$img"
./deploy.sh --check
echo 'CACHEFIX READY'
