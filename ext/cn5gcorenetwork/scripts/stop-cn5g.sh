#!/usr/bin/env bash
# 241 服务器核心网停止脚本（UPF/SMF/AMF + tun0 + MariaDB）
#   MariaDB 后端由 run/mysql-backend.env 决定（start-cn5g.sh 写入）
set -uo pipefail

[[ $EUID -eq 0 ]] || { echo "ERROR: 请用 sudo 运行本脚本" >&2; exit 1; }

PREFIX="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OAI_ROOT="$(cd "$PREFIX/../.." && pwd)"
CONFIG_DIR="$PREFIX/config"
STATE_DIR="$PREFIX"
MYSQL="$OAI_ROOT/ext/mysql"
X86_ROOT="$OAI_ROOT/ext/x86_cn5g_and_mariaDB"
# shellcheck disable=SC1091
source "$CONFIG_DIR/runtime.env" 2>/dev/null || true

echo "== 停止 UPF / SMF / AMF =="
for name in amf smf upf; do
  pidfile="$STATE_DIR/run/$name.pid"
  if [[ -s "$pidfile" ]]; then
    pid="$(cat "$pidfile")"
    kill -INT "$pid" 2>/dev/null || true
    for _ in $(seq 1 10); do
      kill -0 "$pid" 2>/dev/null || break
      sleep 1
    done
    kill -KILL "$pid" 2>/dev/null || true
    rm -f "$pidfile"
    echo "  $name 已停止（PID $pid）"
  else
    echo "  $name 未在运行"
  fi
done

# 兜底：pid 文件丢失时按进程名清理（CORE_BIN 由 start 时的状态文件给出）
CORE_BIN="$PREFIX/bin"
if [[ -f "$STATE_DIR/run/mysql-backend.env" ]]; then
  # shellcheck disable=SC1091
  source "$STATE_DIR/run/mysql-backend.env"
  [[ -n "${CORE_BIN:-}" ]] || CORE_BIN="$PREFIX/bin"
fi
pkill -f "$CORE_BIN/(upf|smf|amf)" 2>/dev/null || true
[[ "$CORE_BIN" == "$PREFIX/bin" ]] || pkill -f "$PREFIX/bin/(upf|smf|amf)" 2>/dev/null || true

ip link delete tun0 2>/dev/null && echo "  tun0 已删除" || true
if [[ "${LOCAL_RF_NETWORK:-0}" == 1 ]]; then
  ip link delete cn5g-amf 2>/dev/null || true
fi
ip link delete cn5g-upf 2>/dev/null && echo "  cn5g-upf 已删除" || true
ip link delete cn5g-gnb 2>/dev/null && echo "  cn5g-gnb 已删除" || true

echo "== 停止 MariaDB =="
MYSQL_KIND=bundle
MYSQL_PID_FILE="$MYSQL/run/mysqld.pid"
MYSQL_SOCKET="$MYSQL/run/mysqld.sock"
if [[ -f "$STATE_DIR/run/mysql-backend.env" ]]; then
  # shellcheck disable=SC1091
  source "$STATE_DIR/run/mysql-backend.env"
elif [[ -s "$X86_ROOT/run/mariadb.pid" ]]; then
  MYSQL_KIND=x86rootfs
  MYSQL_PID_FILE="$X86_ROOT/run/mariadb.pid"
  MYSQL_SOCKET="$X86_ROOT/run/mariadb.sock"
fi
if [[ "$MYSQL_KIND" == "system" ]]; then
  if systemctl is-active --quiet mysql; then
    systemctl stop mysql && echo "  系统 MySQL 已停止（systemctl stop mysql）"
  else
    echo "  系统 MySQL 未在运行（system）"
  fi
elif [[ -s "$MYSQL_PID_FILE" ]] && kill -0 "$(cat "$MYSQL_PID_FILE")" 2>/dev/null; then
  pid="$(cat "$MYSQL_PID_FILE")"
  kill -TERM "$pid" 2>/dev/null || true
  for _ in $(seq 1 30); do
    if ! kill -0 "$pid" 2>/dev/null; then
      rm -f "$MYSQL_PID_FILE" "$MYSQL_SOCKET"
      echo "  MariaDB 已停止（$MYSQL_KIND，PID $pid）"
      break
    fi
    sleep 1
  done
  if kill -0 "$pid" 2>/dev/null; then
    kill -KILL "$pid" 2>/dev/null || true
    rm -f "$MYSQL_PID_FILE" "$MYSQL_SOCKET"
    echo "  MariaDB 已强制停止（$MYSQL_KIND，PID $pid）"
  fi
else
  echo "  MariaDB 未在运行（$MYSQL_KIND）"
fi

echo "CN5G_STOPPED: 核心网已停止"
