#!/bin/sh
# 香山 FPGA 客机内停止 RFsim 仿真（gNB + nrUE）。日志保留，便于回传。
set -u

RUN=${RFSIM_DIR:-/tmp/rfsim}
LOG="$RUN/logs"

say() { printf '%s\n' "$*"; }

say "== 停止 RFsim =="
for pat in "nr-uesoftmodem -O $RUN/ue.conf" "nr-softmodem -O $RUN/gnb.conf"; do
  if pgrep -f "$pat" >/dev/null 2>&1 || pkill -0 -f "$pat" 2>/dev/null; then
    pkill -f "$pat" 2>/dev/null || true
    sleep 2
    pkill -9 -f "$pat" 2>/dev/null || true
    say "  已停止: ${pat%% *}"
  else
    say "  未运行: ${pat%% *}"
  fi
done

# 兜底：把任何残留的软 modem 清掉（客机里只跑这两个）
pkill -9 -f nr-uesoftmodem 2>/dev/null || true
pkill -9 -f nr-softmodem 2>/dev/null || true
sleep 1

left=$(ps 2>/dev/null | grep -c '[n]r-uesoftmodem\|[n]r-softmodem')
[ -n "$left" ] || left=0
if [ "$left" -gt 0 ]; then
  say "WARN 仍有 ${left} 个 softmodem 进程残留（可再执行一次本脚本）"
else
  say "  无残留进程"
fi

if [ -d "$LOG" ]; then
  say "  日志保留在: $LOG/gnb.log  $LOG/ue.log"
  [ -s "$LOG/ue.log" ] && say "  UE 日志 $(wc -l <"$LOG/ue.log") 行"
  [ -s "$LOG/gnb.log" ] && say "  gNB 日志 $(wc -l <"$LOG/gnb.log") 行"
fi
say "RFSIM_STOPPED"
