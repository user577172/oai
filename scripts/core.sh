#!/usr/bin/env bash
# Run as xsai-6g.
set -euo pipefail
S=$(dirname "$(readlink -f "$0")")
C=$(dirname "$S")/ext/x86_cn5g_and_mariaDB
fail() { echo "错误：$*" >&2; exit 1; }
usage() { echo "用法：./${0##*/} 启动核心网，./${0##*/} --stop 先停止实验 UE，再停止网元并清除 tun0，保留 MariaDB。"; }

wait_db() {
  local status=$1 msg deadline
  if ! grep -q '^mariadb RUNNING' <<< "$status"; then
    # A stale socket can fool the launcher's -S check during a cold start.
    if ! msg=$(./scripts/start-mariadb.sh 9>&- 2>&1); then
      [[ $msg == *'ERROR 2002'* ]] || fail "MariaDB 启动失败。$msg"
    fi
  fi
  deadline=$((SECONDS + 30))
  until timeout 3 ./mariadb/rootfs/usr/bin/mariadb --no-defaults --protocol=socket \
      --socket="$C/run/mariadb.sock" --connect-timeout=2 -uroot -D oai_db \
      -e 'SELECT 1; SELECT 1 FROM users, pdn LIMIT 0' >/dev/null 2>&1; do
    (( SECONDS < deadline )) || fail "MariaDB 或签约表未就绪，请查看 $C/logs/mariadb.log"
    sleep 1
  done
}

start_core() {
  local status n nf
  status=$(./scripts/status-cn5g.sh)
  wait_db "$status"
  n=$(awk '/^(upf|smf|amf) RUNNING/{i++} END{print i+0}' <<< "$status")
  if (( n == 0 )); then
    # The supervisor reads PID files as the lab user, including during --stop.
    for nf in upf smf amf; do
      if [[ ! -e "run/$nf.pid" ]]; then
        (umask 077; set -C; : > "run/$nf.pid")
      fi
    done
    sudo ./scripts/start-cn5g.sh 9>&-
  elif (( n != 3 )); then
    echo "$status"
    fail '部分网元在运行，请检查核心网日志，未重启。'
  fi
  status=$(./scripts/status-cn5g.sh)
  echo "$status"
  [[ $(grep -c ' RUNNING' <<< "$status") == 4 ]] || fail '核心网未就绪'
  check_tun
  ip -4 -br addr show dev tun0
}

check_tun() {
  if ! ip tuntap show dev tun0 | grep -q '^tun0: tun ' ||
     ! ip -4 -o addr show dev tun0 | grep -qw '12\.1\.1\.1/24'; then
    fail 'tun0 缺失或与实验网配置不符，请检查 UPF。'
  fi
}

stop_core() {
  local n pid exe deadline
  local -A managed=()
  # Validate ownership before touching the radio or any processes.
  for n in amf smf upf; do
    [[ -f run/$n.pid ]] || continue
    pid=$(<"run/$n.pid")
    [[ $pid =~ ^[1-9][0-9]*$ && $pid != 1 ]] || fail "$n 的 PID 文件无效。"
    [[ -d /proc/$pid ]] || continue
    exe=$(sudo readlink -f "/proc/$pid/exe") || fail "无法核实 $n 进程。"
    [[ $exe == "$C/bin/$n" ]] || fail "PID $pid 不属于本实验的 $n，未停止。"
    managed[$n]=$pid
  done
  if ip link show dev tun0 &>/dev/null; then check_tun; fi
  # Release the UE before AMF teardown, including when the user skipped ue.sh --stop.
  local ue="$S/ue.sh"
  if [[ ${0##*/} == core35.sh ]]; then ue="$S/ue35.sh"; fi
  "$ue" --stop || fail 'UE 停止未完成，保留网元以便重试。'
  for n in amf smf upf; do
    pid=${managed[$n]:-}
    if [[ -n $pid && -d /proc/$pid ]]; then
      [[ $(sudo readlink -f "/proc/$pid/exe") == "$C/bin/$n" ]] || fail "$n 已变化，请重新检查。"
      sudo kill -TERM "$pid" || [[ ! -d /proc/$pid ]] || fail "无法停止 $n。"
    fi
  done
  deadline=$((SECONDS + 40))
  for n in amf smf upf; do
    pid=${managed[$n]:-}
    while [[ -n $pid && -d /proc/$pid ]]; do
      (( SECONDS < deadline )) || fail "$n 未退出，保留 PID 和 tun0 以便复查。"
      sleep 0.2
    done
    if [[ -f run/$n.pid ]]; then
      pid=$(<"run/$n.pid")
      [[ $pid =~ ^[1-9][0-9]*$ && ! -d /proc/$pid ]] || fail "$n 的 PID 有变化，未清理。"
      rm -f -- "run/$n.pid"
    fi
  done
  if ip link show dev tun0 &>/dev/null; then
    check_tun
    sudo ip tuntap del dev tun0 mode tun
  fi
  if ip link show dev tun0 &>/dev/null; then fail 'tun0 仍然存在。'; fi
  echo 'AMF、SMF、UPF 已停止，tun0 已清除。MariaDB 保持原状态。'
}

if (( $# > 1 )); then usage >&2; exit 2; fi
case ${1-} in
  '') action=start_core ;;
  --stop) action=stop_core ;;
  -h|--help) usage; exit 0 ;;
  *) usage >&2; exit 2 ;;
esac
[[ $EUID != 0 ]] || fail '请用普通用户执行此脚本，脚本会在需要时调用 sudo。'
cd "$C"
mkdir -p run
# Do not let background services inherit the lock.
exec 9>run/core.lock
flock -n 9 || fail '已有核心网启停任务正在执行。'
"$action"
