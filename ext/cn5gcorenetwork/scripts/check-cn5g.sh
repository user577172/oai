#!/usr/bin/env bash
# 241 服务器核心网健康检查：进程 / 数据库 / N4 / N2 / 转发
# 退出码 0 表示全部正常，非 0 表示有问题
set -u

PREFIX="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OAI_ROOT="$(cd "$PREFIX/../.." && pwd)"
CONFIG_DIR="$PREFIX/config"
STATE_DIR="$PREFIX"
MYSQL="$OAI_ROOT/ext/mysql"
# shellcheck disable=SC1091
source "$CONFIG_DIR/runtime.env" 2>/dev/null || true
LOG_DIR="${LOG_DIR:-$STATE_DIR/logs}"

failed=0
ok() { printf '  [ok]   %s\n' "$*"; }
bad() { printf '  [FAIL] %s\n' "$*"; failed=1; }
warn() { printf '  [warn] %s\n' "$*"; }

echo "== 数据库 =="
MYSQL_KIND=bundle
MYSQL_PID_FILE="$MYSQL/run/mysqld.pid"
MYSQL_SOCKET="$MYSQL/run/mysqld.sock"
if [[ -f "$STATE_DIR/run/mysql-backend.env" ]]; then
  # shellcheck disable=SC1091
  source "$STATE_DIR/run/mysql-backend.env"
elif [[ -s "$OAI_ROOT/ext/x86_cn5g_and_mariaDB/run/mariadb.pid" ]]; then
  MYSQL_KIND=x86rootfs
  MYSQL_PID_FILE="$OAI_ROOT/ext/x86_cn5g_and_mariaDB/run/mariadb.pid"
  MYSQL_SOCKET="$OAI_ROOT/ext/x86_cn5g_and_mariaDB/run/mariadb.sock"
fi
if [[ "$MYSQL_KIND" == "system" ]]; then
  mp="$(pgrep -x mysqld 2>/dev/null | head -1)"
  if [[ -n "$mp" ]]; then
    ok "系统 MySQL 进程在（system，PID $mp）"
  else
    bad "系统 MySQL 没有运行（system）"
  fi
elif [[ -s "$MYSQL_PID_FILE" ]] && kill -0 "$(cat "$MYSQL_PID_FILE")" 2>/dev/null; then
  ok "MariaDB 进程在（$MYSQL_KIND，PID $(cat "$MYSQL_PID_FILE")）"
else
  bad "MariaDB 没有运行（$MYSQL_KIND，$MYSQL_PID_FILE）"
fi
if ss -ltn 2>/dev/null | grep -qE '127\.0\.0\.1:3306[[:space:]]'; then
  ok "3306 监听中"
else
  bad "127.0.0.1:3306 没有监听"
fi

echo "== 5GC 进程 =="
for name in upf smf amf; do
  pidfile="$STATE_DIR/run/$name.pid"
  if [[ -s "$pidfile" ]] && kill -0 "$(cat "$pidfile")" 2>/dev/null; then
    ok "$name 运行中（PID $(cat "$pidfile")）"
  else
    bad "$name 未运行（日志 $LOG_DIR/$name.log）"
  fi
done

echo "== 接口与协议 =="
if grep -q 'N4 ASSOCIATION SETUP RESPONSE' "$LOG_DIR/smf.log" 2>/dev/null; then
  ok "N4/PFCP 已与 UPF 关联"
else
  bad "N4 未关联（看 $LOG_DIR/smf.log 与 upf.log）"
fi
if ss -lnp --sctp 2>/dev/null | grep -q ':38412'; then
  ok "N2/SCTP 38412 监听中"
else
  bad "N2/SCTP 38412 未监听（AMF 没起来或 $HOST_IP 不在 $WAN_IF 上）"
fi
if ss -lun 2>/dev/null | grep -q ':2152'; then
  ok "N3/GTP-U 2152 监听中"
else
  bad "N3/GTP-U 2152 未监听（UPF 没绑定成功）"
fi

echo "== 转发 =="
if [[ "$(cat /proc/sys/net/ipv4/ip_forward 2>/dev/null)" == "1" ]]; then
  ok "ip_forward=1"
else
  bad "ip_forward=0"
fi
if ip -4 addr show dev tun0 2>/dev/null | grep -q "inet ${UE_GATEWAY}/"; then
  ok "tun0 = $UE_GATEWAY（UPF 已建会话面）"
else
  warn "tun0 上还没有 $UE_GATEWAY（没有 UE 建立 PDU 会话时属正常）"
fi
if iptables -t nat -C POSTROUTING -s "${UE_SUBNET}" -o "${WAN_IF}" -j MASQUERADE 2>/dev/null; then
  ok "NAT MASQUERADE 规则在（$UE_SUBNET -> $WAN_IF）"
else
  bad "缺少 NAT MASQUERADE 规则"
fi

echo
if [[ $failed -eq 0 ]]; then
  echo "CN5G_OK: 核心网工作正常"
else
  echo "CN5G_FAIL: 有检查项未通过，见上面的 [FAIL]"
  echo "  重启用：sudo ./stop-cn5g.sh && sudo ./start-cn5g.sh"
fi
exit $failed
