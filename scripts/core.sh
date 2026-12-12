#!/usr/bin/env bash
# 241 / cachefix. Run as xsai-6g.
set -euo pipefail
S=$(dirname "$(readlink -f "$0")")
ROOT=$(dirname "$S")
C=$ROOT/ext/x86_cn5g_and_mariaDB
fail() { echo "停止：$*" >&2; exit 1; }
[[ $EUID != 0 ]] || fail '请用普通用户执行此脚本，脚本会在需要时调用 sudo。'
core() {
  cd "$C"
  status=$(./scripts/status-cn5g.sh)
  if ! grep -q '^mariadb RUNNING' <<< "$status"; then ./scripts/start-mariadb.sh; fi
  n=$(awk '/^(upf|smf|amf) RUNNING/{i++} END{print i+0}' <<< "$status")
  if ((n==0)); then sudo ./scripts/start-cn5g.sh
  elif ((n!=3)); then echo "$status"; fail '部分网元在运行，请检查核心网日志，未重启。'; fi
  status=$(./scripts/status-cn5g.sh); echo "$status"
  [[ $(grep -c ' RUNNING' <<< "$status") == 4 ]] || fail '核心网未就绪'
  ip -4 -br addr show dev tun0
}
core
