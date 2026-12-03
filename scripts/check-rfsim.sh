#!/bin/sh
# 检查香山 FPGA 客机内 RFsim 仿真是否正常；加 --ping 就顺手测外网。
#
#   check-rfsim.sh                 只看状态
#   check-rfsim.sh --wait 240      最多等 240s 等 UE 建 PDU 会话，再判断
#   check-rfsim.sh --ping          状态正常则配路由 + DNS 并 ping baidu.com
#   check-rfsim.sh --ping 8.8.8.8  同上，指定目标
set -u

RUN=${RFSIM_DIR:-/tmp/rfsim}
LOG="$RUN/logs"
GNB_LOG="$LOG/gnb.log"
UE_LOG="$LOG/ue.log"
DNS=${RFSIM_DNS:-159.226.39.1}
PING_HOST=""
WAIT=0

usage() {
  sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
  case "$1" in
    --ping)
      shift
      case "${1:-}" in
        '' | --*) PING_HOST=baidu.com ;;
        *) PING_HOST=$1; shift ;;
      esac
      ;;
    --wait) shift; WAIT=${1:-60}; shift ;;
    -h | --help) usage; exit 0 ;;
    *) echo "未知参数: $1（用 --help 看用法）" >&2; exit 2 ;;
  esac
done

pass=0
fail=0
ok() { printf '  [ OK ] %s\n' "$*"; pass=$((pass + 1)); }
no() { printf '  [FAIL] %s\n' "$*"; fail=$((fail + 1)); }
say() { printf '%s\n' "$*"; }
cnt() { c=$(grep -c "$1" "$2" 2>/dev/null); [ -n "$c" ] || c=0; echo "$c"; }

say "== RFsim 状态检查（日志目录 $LOG）=="

if [ ! -f "$GNB_LOG" ] || [ ! -f "$UE_LOG" ]; then
  no "找不到日志 $GNB_LOG / $UE_LOG（还没启动过？先跑 start-rfsim.sh）"
  say "CHECK_RFSIM=FAIL"
  exit 1
fi

say "-- 进程 --"
pgrep -f "nr-softmodem -O $RUN/gnb.conf" >/dev/null 2>&1 && ok "gNB 进程在跑" || no "gNB 进程不在"
pgrep -f "nr-uesoftmodem -O $RUN/ue.conf" >/dev/null 2>&1 && ok "UE 进程在跑" || no "UE 进程不在"

say "-- RFsim 端口 --"
if awk '$2 ~ /:0FCB$/ && $4 == "0A" {f=1} END {exit !f}' /proc/net/tcp6 2>/dev/null; then
  ok "gNB 已在 4043 监听（/proc/net/tcp6 state=0A）"
else
  no "4043 没有监听（注意：busybox netstat 不显示 IPv6 监听，别用它判断）"
fi
n=$(cnt "Connection to 127.0.0.1:4043 established" "$UE_LOG")
[ "$n" -ge 1 ] && ok "UE 已连上 rfsim server（$n 次）" || no "UE 尚未连上 rfsim server"

say "-- gNB 侧 --"
n=$(cnt "NGSetupResponse" "$GNB_LOG")
[ "$n" -ge 1 ] && ok "AMF 已接受 gNB（NGSetupResponse）" || no "没等到 NGSetupResponse（241 核心网没起？AMF_IP 不对？）"
n=$(cnt "Client connects" "$GNB_LOG")
[ "$n" -ge 1 ] && ok "gNB 看到 UE 接入（Client connects x$n）" || no "gNB 没看到 UE 接入"

say "-- UE 侧 --"
if [ "$WAIT" -gt 0 ]; then
  say "  等待 UE 入网，最多 ${WAIT}s ……"
  i=0
  while [ "$i" -lt "$WAIT" ]; do
    grep -q 'PDU Session Establishment' "$UE_LOG" 2>/dev/null && break
    sleep 5
    i=$((i + 5))
  done
fi
mib=$(cnt "MIB" "$UE_LOG")
[ "$mib" -ge 1 ] && ok "UE 已解到 MIB（$mib 处）" || no "UE 还没解到 MIB（空口没同步；看 ue.log 行数与 CPU 占用）"
n=$(cnt "NR_RRC_CONNECTED" "$UE_LOG")
[ "$n" -ge 1 ] && ok "UE 进入 RRC_CONNECTED（$n 处）" || no "UE 未进入 RRC_CONNECTED"
n=$(cnt "PDU Session Establishment" "$UE_LOG")
[ "$n" -ge 1 ] && ok "UE 已建立 PDU 会话（$n 处）" || no "UE 未建立 PDU 会话（未分配 12.1.1.x）"

say "-- UE 地址 --"
addr=$(ip -4 addr show dev oaitun_ue1 2>/dev/null | awk '/inet /{print $2; exit}')
if [ -n "$addr" ]; then ok "oaitun_ue1 = $addr"; else no "没有 oaitun_ue1 地址（说明 PDU 会话没成）"; fi
gw=$(ip route show dev oaitun_ue1 2>/dev/null | awk '/default/{print $3; exit}')
[ -n "$gw" ] && ok "oaitun_ue1 上有默认路由（via ${gw:-dev}）" || no "oaitun_ue1 上没有默认路由（BusyBox 不支持 OAI 的 table 10001，见下面 ping 步骤）"

say "======================================"
say "通过 $pass 项，失败 $fail 项"

if [ -n "$PING_HOST" ]; then
  say ""
  say "== 配路由/DNS 后 ping $PING_HOST =="
  if [ -z "$addr" ]; then
    say "没有 UE 地址，跳过 ping"
  else
    ip route replace default dev oaitun_ue1 2>/dev/null && say "  已设默认路由 dev oaitun_ue1" || say "  设默认路由失败"
    printf 'nameserver %s\noptions timeout:30 attempts:3\n' "$DNS" >/etc/resolv.conf 2>/dev/null &&
      say "  DNS: $DNS" || say "  WARN 写 /etc/resolv.conf 失败"
    say "  首包要 6-7 秒，-W 用 120；最多等 3 个包 ……"
    if ping -c 3 -W 120 "$PING_HOST"; then
      ok "ping $PING_HOST 成功"
      say "PING_OK"
    else
      no "ping $PING_HOST 失败（看 241 上 NAT/ip_forward，或 UE 侧路由）"
      say "PING_FAIL"
    fi
  fi
fi

if [ "$fail" -gt 0 ]; then
  say "CHECK_RFSIM=FAIL"
  say "排查：tail -n 40 $UE_LOG ； grep -E 'NGSetupResponse|Client connects' $GNB_LOG ； 241 上 check-cn5g.sh"
  exit 1
fi
say "CHECK_RFSIM=OK"
