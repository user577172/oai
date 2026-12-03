#!/bin/sh
# 香山 FPGA 客机内启动 RFsim 仿真：5G gNB(nr-softmodem) + 软件 UE(nr-uesoftmodem)
#
#   前置：241 上核心网已启动（start-cn5g.sh），客机 eth0 已接好网线
#   产物：/tmp/rfsim/logs/gnb.log、/tmp/rfsim/logs/ue.log（回传就拷这两个）
#   停止：stop-rfsim.sh      检查/测 ping：check-rfsim.sh
#
#   常用环境变量（都可选）：
#     RFSIM_BW=24|106          带宽，默认 24 RB（4 核 FPGA 上验证过能入网的那套）
#     AMF_IP=10.19.112.132    核心网 AMF 地址
#     GUEST_IP=10.128.157.200  客机 eth0 地址（也是 gNB 的 N2/N3 地址）
#     GNB_CORES=0,1 UE_CORES=2 绑核，默认 gNB 吃 2 核、UE 吃 1 核
#     ATTACH_TIMEOUT=900       等入网的最长秒数
set -u

SELF_DIR=$(cd "$(dirname "$0")" && pwd)
B=${OAI_BUILD:-/opt/apps/oai/cmake_targets/ran_build/rv64-cross-kmh-v-release}
L=${OAI_LD:-/opt/apps/oai/runtime-libs/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1}
P=${OAI_LIBPATH:-$B:/opt/apps/oai/runtime-libs/usr/lib/riscv64-linux-gnu:/opt/apps/oai/runtime-libs/lib/riscv64-linux-gnu}
RUN=${RFSIM_DIR:-/tmp/rfsim}
LOG="$RUN/logs"
TEMPL="$SELF_DIR/rfsim"

RFSIM_BW=${RFSIM_BW:-24}
AMF_IP=${AMF_IP:-10.19.112.132}
GUEST_IP=${GUEST_IP:-10.128.157.200}
GNB_CORES=${GNB_CORES:-0,1}
UE_CORES=${UE_CORES:-2}
WAIT_LISTEN=${WAIT_LISTEN:-180}
ATTACH_TIMEOUT=${ATTACH_TIMEOUT:-900}

die() { printf 'STOP %s\n' "$*" >&2; exit 1; }
say() { printf '%s\n' "$*"; }
count() { c=$(grep -c "$1" "$2" 2>/dev/null); [ -n "$c" ] || c=0; echo "$c"; }

say "== 1/6 环境检查 =="
[ -x "$B/nr-softmodem" ] || die "缺少 $B/nr-softmodem（镜像里没有 OAI 程序？）"
[ -x "$B/nr-uesoftmodem" ] || die "缺少 $B/nr-uesoftmodem（打包时没带进来？见手册第 2 章）"
[ -f "$L" ] || die "缺少动态加载器 $L"
[ -f "$B/librfsimulator.so" ] || die "缺少 $B/librfsimulator.so（gNB 会报 'Library rfsimulator couldn't be loaded'）"
[ -f "$TEMPL/gnb-${RFSIM_BW}rb.conf" ] || die "缺少配置模板 $TEMPL/gnb-${RFSIM_BW}rb.conf"
[ -f "$TEMPL/ue.conf" ] || die "缺少配置模板 $TEMPL/ue.conf"
say "  二进制: $B"
say "  带宽  : ${RFSIM_BW} RB"

say "== 2/6 准备配置与网络 =="
mkdir -p "$RUN" "$LOG" || die "无法创建 $RUN"
cp -f "$TEMPL/gnb-${RFSIM_BW}rb.conf" "$RUN/gnb.conf"
cp -f "$TEMPL/ue.conf" "$RUN/ue.conf"
[ -f "$TEMPL/channelmod_rfsimu.conf" ] && cp -f "$TEMPL/channelmod_rfsimu.conf" "$RUN/"
[ -f "$TEMPL/channelmod_rfsimu_LEO_satellite.conf" ] && cp -f "$TEMPL/channelmod_rfsimu_LEO_satellite.conf" "$RUN/"
for f in gnb.conf channelmod_rfsimu.conf channelmod_rfsimu_LEO_satellite.conf; do
  [ -f "$RUN/$f" ] && sed -i -e "s/__AMF_IP__/$AMF_IP/g" -e "s/__GNB_IP__/$GUEST_IP/g" "$RUN/$f"
done
say "  配置: $RUN/gnb.conf  $RUN/ue.conf"

ip link set lo up 2>/dev/null || true
ip -6 addr replace ::1/128 dev lo 2>/dev/null || true
ip link set eth0 up 2>/dev/null || true
if ! ip -4 addr show dev eth0 2>/dev/null | grep -q "inet $GUEST_IP/"; then
  ip addr replace "$GUEST_IP/24" dev eth0 2>/dev/null || say "  WARN 给 eth0 配 $GUEST_IP/24 失败"
fi
say "  网络: eth0 $(ip -4 addr show dev eth0 2>/dev/null | awk '/inet /{print $2}')"
if ping -c 1 -W 3 "$AMF_IP" >/dev/null 2>&1; then
  say "  核心网 $AMF_IP 可达"
else
  say "  WARN ping 不通 $AMF_IP（网线/对端？核心网没起？仍继续启动）"
fi

say "== 3/6 清理上一轮进程 =="
"$SELF_DIR/stop-rfsim.sh" >/dev/null 2>&1 || true
: >"$LOG/gnb.log"
: >"$LOG/ue.log"

say "== 4/6 启动 gNB（taskset $GNB_CORES）=="
setsid nohup taskset -c "$GNB_CORES" "$L" --library-path "$P" \
  "$B/nr-softmodem" -O "$RUN/gnb.conf" --rfsim \
  --rfsimulator.[0].serveraddr server \
  >"$LOG/gnb.log" 2>&1 </dev/null &
i=0
GNB_PID=
while [ "$i" -lt 10 ]; do
  GNB_PID=$(pgrep -f "nr-softmodem -O $RUN/gnb.conf" 2>/dev/null | head -n 1)
  [ -n "$GNB_PID" ] && break
  sleep 1
  i=$((i + 1))
done
[ -n "$GNB_PID" ] || { tail -n 20 "$LOG/gnb.log"; die "gNB 没起来，见上面日志"; }

say "  等 RFsim 端口 4043 监听（最多 ${WAIT_LISTEN}s）"
i=0
while [ "$i" -lt "$WAIT_LISTEN" ]; do
  if awk '$2 ~ /:0FCB$/ && $4 == "0A" {found=1} END {exit !found}' /proc/net/tcp6 2>/dev/null; then
    say "  gNB 已监听 4043（${i}s）"
    break
  fi
  kill -0 "$GNB_PID" 2>/dev/null || { tail -n 20 "$LOG/gnb.log"; die "gNB 在等监听时退出"; }
  sleep 1
  i=$((i + 1))
done
[ "$i" -lt "$WAIT_LISTEN" ] || { tail -n 20 "$LOG/gnb.log"; die "gNB 未在 ${WAIT_LISTEN}s 内监听 4043"; }

say "== 5/6 启动 nrUE（taskset $UE_CORES）=="
if [ "$RFSIM_BW" = "106" ]; then
  UE_BW_ARGS="-C 3319680000 -r 106 --numerology 1 --ssb 516"
else
  UE_BW_ARGS="-C 3320400000 -r 24 --numerology 1 --ssb 0"
fi
# shellcheck disable=SC2086
setsid nohup taskset -c "$UE_CORES" "$L" --library-path "$P" \
  "$B/nr-uesoftmodem" -O "$RUN/ue.conf" --rfsim \
  --rfsimulator.[0].serveraddr 127.0.0.1 \
  --band 78 $UE_BW_ARGS \
  >"$LOG/ue.log" 2>&1 </dev/null &
i=0
UE_PID=
while [ "$i" -lt 10 ]; do
  UE_PID=$(pgrep -f "nr-uesoftmodem -O $RUN/ue.conf" 2>/dev/null | head -n 1)
  [ -n "$UE_PID" ] && break
  sleep 1
  i=$((i + 1))
done
[ -n "$UE_PID" ] || { tail -n 20 "$LOG/ue.log"; die "UE 没起来，见上面日志"; }
say "  gNB pid=$GNB_PID  UE pid=$UE_PID  日志 $LOG/{gnb,ue}.log"

say "== 6/6 等 UE 入网（最多 ${ATTACH_TIMEOUT}s；可 Ctrl-C，之后用 check-rfsim.sh 继续看）=="
i=0
last=0
while [ "$i" -lt "$ATTACH_TIMEOUT" ]; do
  if grep -q 'PDU Session Establishment' "$LOG/ue.log" 2>/dev/null; then
    say "  UE 已建立 PDU 会话（${i}s）"
    break
  fi
  kill -0 "$UE_PID" 2>/dev/null || { tail -n 20 "$LOG/ue.log"; die "UE 进程退出了"; }
  if [ $((i % 30)) -eq 0 ]; then
    n=$(wc -l <"$LOG/ue.log" 2>/dev/null || echo 0)
    if [ "$n" != "$last" ]; then
      say "  [${i}s] ue.log ${n} 行，MIB $(count MIB "$LOG/ue.log") 处"
      last=$n
    fi
  fi
  sleep 1
  i=$((i + 1))
done

"$SELF_DIR/check-rfsim.sh" || true
cat <<EOF

仿真已在后台运行：
  gNB 日志 $LOG/gnb.log   pid=$GNB_PID
  UE  日志 $LOG/ue.log    pid=$UE_PID
看状态/测外网： check-rfsim.sh --ping baidu.com
停止仿真    ： stop-rfsim.sh
EOF
