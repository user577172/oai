#!/usr/bin/env bash
# 241 服务器核心网启动脚本
#   组成：MariaDB + UPF + SMF + AMF + tun0 + NAT
#   MariaDB 自动选后端：优先用 oai/ext/mysql（与主机同架构时），否则退回
#   oai/ext/x86_cn5g_and_mariaDB 里的 x86 rootfs 版（241 是 x86，必须走这个）
#   日志：$PREFIX/logs/{upf,smf,amf}.log + MariaDB 自己的日志
#   停止：stop-cn5g.sh    检查：check-cn5g.sh
set -euo pipefail

[[ $EUID -eq 0 ]] || { echo "ERROR: 请用 sudo 运行本脚本" >&2; exit 1; }

PREFIX="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OAI_ROOT="$(cd "$PREFIX/../.." && pwd)"
CONFIG_DIR="$PREFIX/config"
STATE_DIR="$PREFIX"
MYSQL_BUNDLE="$OAI_ROOT/ext/mysql"
X86_ROOT="$OAI_ROOT/ext/x86_cn5g_and_mariaDB"
# shellcheck disable=SC1091
source "$CONFIG_DIR/runtime.env"
LOG_DIR="${LOG_DIR:-$STATE_DIR/logs}"
LIB="$PREFIX/lib/private:$PREFIX/lib/boost:$PREFIX/lib/local:$PREFIX/lib/system"

die() { printf 'STOP %s\n' "$*" >&2; exit 1; }
ok() { printf '  [ok] %s\n' "$*"; }
warn() { printf '  [warn] %s\n' "$*"; }

elf_machine() { readelf -h "$1" 2>/dev/null | sed -n 's/^ *Machine: *//p'; }

# 主机架构对应的 ELF Machine 字符串
host_arch_want() {
  case "$(uname -m)" in
    x86_64) echo 'X86-64' ;;
    aarch64|arm64) echo 'AArch64' ;;
    riscv64) echo 'RISC-V' ;;
    *) echo '' ;;
  esac
}
ARCH_WANT="$(host_arch_want)"

# 选择与主机架构一致的 UPF/SMF/AMF（241=x86 用 ext/x86_cn5g_and_mariaDB/bin；K3/客机用本包 bin）
select_core() {
  local m
  CORE_BIN=""
  CORE_LIB=""
  if [[ "$ARCH_WANT" == RISC-V && -x "$PREFIX/bin-riscv/upf" ]] &&
     [[ "$(elf_machine "$PREFIX/bin-riscv/upf")" == *"$ARCH_WANT"* ]]; then
    CORE_BIN="$PREFIX/bin-riscv"
    local lib="$PREFIX/lib-riscv"
    CORE_LIB="$lib/private:$lib/boost:$lib/local:$lib/system"
  fi
  if [[ -z $CORE_BIN && -x "$PREFIX/bin/upf" ]]; then
    m="$(elf_machine "$PREFIX/bin/upf")"
    if [[ -z $ARCH_WANT || "$m" == *"$ARCH_WANT"* ]]; then
      CORE_BIN="$PREFIX/bin"
      CORE_LIB="$LIB"
    else
      warn "$PREFIX/bin/upf 是 $m 架构，与主机 $(uname -m) 不匹配"
    fi
  fi
  if [[ -z $CORE_BIN && -x "$X86_ROOT/bin/upf" ]]; then
    m="$(elf_machine "$X86_ROOT/bin/upf")"
    if [[ -z $ARCH_WANT || "$m" == *"$ARCH_WANT"* ]]; then
      CORE_BIN="$X86_ROOT/bin"
      CORE_LIB="$X86_ROOT/lib"
      warn "改用 $X86_ROOT/bin 里的 x86 版 UPF/SMF/AMF"
    fi
  fi
  [[ -n $CORE_BIN ]] || die "找不到与主机 $(uname -m) 架构匹配的 UPF/SMF/AMF（$PREFIX/bin、$PREFIX/bin-riscv 和 $X86_ROOT/bin）"
  ok "5GC 后端 $CORE_BIN（$(elf_machine "$CORE_BIN/upf")）"
}

# 选择与主机架构一致的 MariaDB（241=x86_64 用 x86 rootfs；K3/客机=riscv64 用 ext/mysql）
select_mysql() {
  local want="" m
  case "$(uname -m)" in
    x86_64) want='X86-64' ;;
    aarch64|arm64) want='AArch64' ;;
    riscv64) want='RISC-V' ;;
  esac
  if [[ -x "$MYSQL_BUNDLE/bin/mysqld" ]]; then
    m="$(elf_machine "$MYSQL_BUNDLE/bin/mysqld")"
    if [[ -z $want || "$m" == *"$want"* ]]; then
      MYSQL_KIND=bundle
      MYSQL_BASE="$MYSQL_BUNDLE"
      MYSQL_BIN="$MYSQL_BUNDLE/bin/mysqld"
      MYSQL_DATADIR="${OAI_MYSQL_DATADIR:-$MYSQL_BUNDLE/data}"
      MYSQL_PID_FILE="$MYSQL_BUNDLE/run/mysqld.pid"
      MYSQL_SOCKET="$MYSQL_BUNDLE/run/mysqld.sock"
      MYSQL_LOG="$MYSQL_BUNDLE/logs/error.log"
      MYSQL_STDOUT="$MYSQL_BUNDLE/logs/stdout.log"
      if [[ "${LOCAL_RF_NETWORK:-0}" == 1 ]]; then
        MYSQL_DATADIR="$MYSQL_BUNDLE/run/data"
        MYSQL_LOG="$LOG_DIR/mysql-error.log"
        MYSQL_STDOUT="$LOG_DIR/mysql-stdout.log"
      fi
      MYSQL_LD="$MYSQL_BUNDLE/lib"
      MYSQL_INSTALL_DB=""
      MYSQL_EXTRA=(--plugin-dir="$MYSQL_BUNDLE/plugin" --lc-messages-dir="$MYSQL_BUNDLE/share" --mysqlx=OFF)
      return 0
    fi
    warn "$MYSQL_BUNDLE/bin/mysqld 是 $m 架构，与主机 $(uname -m) 不匹配，改用 x86 rootfs 版"
  fi
  if [[ -x "$X86_ROOT/mariadb/rootfs/usr/sbin/mariadbd" ]]; then
    MYSQL_KIND=x86rootfs
    MYSQL_BASE="$X86_ROOT/mariadb/rootfs/usr"
    MYSQL_BIN="$MYSQL_BASE/sbin/mariadbd"
    MYSQL_DATADIR="$X86_ROOT/mariadb/data"
    MYSQL_PID_FILE="$X86_ROOT/run/mariadb.pid"
    MYSQL_SOCKET="$X86_ROOT/run/mariadb.sock"
    MYSQL_LOG="$X86_ROOT/logs/mariadb.log"
    MYSQL_STDOUT="$X86_ROOT/logs/mariadb-stdout.log"
    MYSQL_LD="$X86_ROOT/lib:$MYSQL_BASE/lib/x86_64-linux-gnu"
    MYSQL_INSTALL_DB="$MYSQL_BASE/bin/mariadb-install-db"
    MYSQL_EXTRA=()
    return 0
  fi
  # --- 系统 MySQL 后端（没有同架构 bundle 时回落；主机需装 mysql-server）---
  if [[ -x /usr/sbin/mysqld ]] && systemctl list-unit-files 2>/dev/null | grep -q '^mysql.service'; then
    MYSQL_KIND=system
    MYSQL_BASE=/usr
    MYSQL_BIN=/usr/sbin/mysqld
    MYSQL_DATADIR=/var/lib/mysql
    MYSQL_PID_FILE=""
    MYSQL_SOCKET=/var/run/mysqld/mysqld.sock
    MYSQL_LOG=/var/log/mysql/error.log
    MYSQL_STDOUT=/dev/null
    MYSQL_LD=""
    MYSQL_INSTALL_DB=""
    MYSQL_EXTRA=()
    ok "检测到系统 MySQL 服务（systemd mysql.service），使用 system 后端"
    return 0
  fi
  die "找不到可用的 MariaDB：$MYSQL_BUNDLE/bin/mysqld（架构不符）与 $X86_ROOT/mariadb/rootfs/usr"
}

save_mysql_state() {
  mkdir -p "$STATE_DIR/run"
  cat >"$STATE_DIR/run/mysql-backend.env" <<EOF
MYSQL_KIND=$MYSQL_KIND
MYSQL_BASE=$MYSQL_BASE
MYSQL_PID_FILE=$MYSQL_PID_FILE
MYSQL_SOCKET=$MYSQL_SOCKET
MYSQL_LOG=$MYSQL_LOG
CORE_BIN=$CORE_BIN
CORE_LIB=$CORE_LIB
EOF
}

preflight() {
  echo "== 1/5 环境检查 =="
  ip link show "$WAN_IF" >/dev/null 2>&1 || die "WAN_IF=$WAN_IF 不存在，请改 $CONFIG_DIR/runtime.env"
  ip -4 addr show dev "$WAN_IF" 2>/dev/null | grep -q "inet $HOST_IP/" \
    || die "$WAN_IF 上没有 $HOST_IP，请改 $CONFIG_DIR/runtime.env"
  ok "出口网卡 $WAN_IF = $HOST_IP"
  for f in config/upf.yaml config/smf.yaml config/amf.yaml; do
    [[ -e "$PREFIX/$f" ]] || die "缺少 $PREFIX/$f"
  done
  ok "UPF/SMF/AMF 配置齐全"
  select_core
  select_mysql
  [[ -d "$MYSQL_DATADIR/mysql" ]] || die "MariaDB 数据目录未初始化：$MYSQL_DATADIR/mysql"
  ok "MariaDB 后端 $MYSQL_KIND（$MYSQL_BASE）"
  save_mysql_state
}

start_mysql() {
  echo "== 2/5 启动 MariaDB（$MYSQL_KIND）=="
  if [[ "$MYSQL_KIND" == "system" ]]; then
    if ! ss -ltn 2>/dev/null | grep -qE '127\.0\.0\.1:3306[[:space:]]'; then
      ok "启动系统 MySQL（systemctl start mysql）"
      systemctl start mysql || die "systemctl start mysql 失败"
      local i
      for i in $(seq 1 30); do
        ss -ltn 2>/dev/null | grep -qE '127\.0\.0\.1:3306[[:space:]]' && break
        sleep 1
      done
    fi
    ss -ltn 2>/dev/null | grep -qE '127\.0\.0\.1:3306[[:space:]]' \
      || die "系统 MySQL 未能监听 127.0.0.1:3306"
    ok "系统 MySQL 已就绪（systemd mysql.service，127.0.0.1:3306）"
    return 0
  fi
  local run_user="${OAI_MYSQL_USER:-${SUDO_USER:-$(id -un)}}"
  if [[ -s "$MYSQL_PID_FILE" ]] && kill -0 "$(cat "$MYSQL_PID_FILE")" 2>/dev/null; then
    ok "MariaDB 已在运行（PID $(cat "$MYSQL_PID_FILE")）"
    return 0
  fi
  if ss -ltn 2>/dev/null | grep -qE '127\.0\.0\.1:3306[[:space:]]'; then
    die "127.0.0.1:3306 已被占用，请先停掉别的 mysql/mariadb"
  fi
  install -d -o "$run_user" "$(dirname "$MYSQL_PID_FILE")" "$(dirname "$MYSQL_LOG")"
  rm -f "$MYSQL_SOCKET" "$MYSQL_PID_FILE"
  LD_LIBRARY_PATH="$MYSQL_LD${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
  nohup "$MYSQL_BIN" --no-defaults \
    --basedir="$MYSQL_BASE" --datadir="$MYSQL_DATADIR" --user="$run_user" \
    --socket="$MYSQL_SOCKET" --pid-file="$MYSQL_PID_FILE" --log-error="$MYSQL_LOG" \
    --bind-address=127.0.0.1 --port=3306 "${MYSQL_EXTRA[@]}" \
    >"$MYSQL_STDOUT" 2>&1 </dev/null &
  local i
  for i in $(seq 1 30); do
    if [[ -S "$MYSQL_SOCKET" ]] && ss -ltn 2>/dev/null | grep -qE '127\.0\.0\.1:3306[[:space:]]'; then
      ok "MariaDB 已启动（PID $(cat "$MYSQL_PID_FILE" 2>/dev/null || echo '?')，socket $MYSQL_SOCKET）"
      return 0
    fi
    sleep 1
  done
  echo "--- $MYSQL_LOG ---" >&2; tail -n 30 "$MYSQL_LOG" 2>&1 >&2 || true
  echo "--- $MYSQL_STDOUT ---" >&2; tail -n 20 "$MYSQL_STDOUT" 2>&1 >&2 || true
  die "MariaDB 30 秒内未就绪"
}

start_core() {
  echo "== 3/5 启动 UPF / SMF / AMF =="
  local name pidfile
  mkdir -p "$LOG_DIR" "$STATE_DIR/run"
  for name in upf smf amf; do
    pidfile="$STATE_DIR/run/$name.pid"
    if [[ -s "$pidfile" ]] && kill -0 "$(cat "$pidfile")" 2>/dev/null; then
      die "$name 已在运行（PID $(cat "$pidfile")），请先 ./stop-cn5g.sh"
    fi
  done

  # 清掉上一轮残留的 tun0，UPF 启动后会自己重建（12.1.1.1/24）
  ip link delete tun0 2>/dev/null || true
  ok "已清理旧的 tun0（UPF 启动后自动重建）"

  # 顺序要紧：UPF 先占住 PFCP/UDP 8805，SMF 再启动
  nohup env LD_LIBRARY_PATH="$CORE_LIB" "$CORE_BIN/upf" -c "$CONFIG_DIR/upf.yaml" \
    >"$LOG_DIR/upf.log" 2>&1 </dev/null &
  echo $! >"$STATE_DIR/run/upf.pid"
  sleep 2
  nohup env LD_LIBRARY_PATH="$CORE_LIB" "$CORE_BIN/smf" -c "$CONFIG_DIR/smf.yaml" -o \
    >"$LOG_DIR/smf.log" 2>&1 </dev/null &
  echo $! >"$STATE_DIR/run/smf.pid"
  sleep 2
  nohup env LD_LIBRARY_PATH="$CORE_LIB" "$CORE_BIN/amf" -c "$CONFIG_DIR/amf.yaml" -o \
    >"$LOG_DIR/amf.log" 2>&1 </dev/null &
  echo $! >"$STATE_DIR/run/amf.pid"
  sleep 3
  ok "upf=$(cat "$STATE_DIR/run/upf.pid") smf=$(cat "$STATE_DIR/run/smf.pid") amf=$(cat "$STATE_DIR/run/amf.pid")（$CORE_BIN）"
}

network() {
  echo "== 4/5 数据转发（tun0 / ip_forward / NAT）=="
  sysctl -q -w net.ipv4.ip_forward=1
  if ip link show tun0 >/dev/null 2>&1; then
    ip link set tun0 up 2>/dev/null || true
    ok "tun0 $(ip -4 addr show dev tun0 | awk '/inet /{print $2}') 已 up"
  else
    ok "tun0 暂未创建（UPF 在 UE 建立 PDU 会话后才创建，属正常）"
  fi
  if ! iptables -C FORWARD -i tun0 -o "$WAN_IF" -j ACCEPT 2>/dev/null; then
    iptables -A FORWARD -i tun0 -o "$WAN_IF" -j ACCEPT
  fi
  if ! iptables -C FORWARD -i "$WAN_IF" -o tun0 -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT 2>/dev/null; then
    iptables -A FORWARD -i "$WAN_IF" -o tun0 -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT
  fi
  if ! iptables -t nat -C POSTROUTING -s "$UE_SUBNET" -o "$WAN_IF" -j MASQUERADE 2>/dev/null; then
    iptables -t nat -A POSTROUTING -s "$UE_SUBNET" -o "$WAN_IF" -j MASQUERADE
  fi
  ok "ip_forward=1，UE 网段 $UE_SUBNET 经 $WAN_IF 做 MASQUERADE"
}

prepare_local_rf_network() {
  [[ "${LOCAL_RF_NETWORK:-0}" == 1 ]] || return 0
  local entry iface addr
  for entry in "cn5g-amf:$AMF_IP" "cn5g-upf:$UPF_N3_IP" "cn5g-gnb:$GNB_N3_IP"; do
    iface="${entry%%:*}"
    addr="${entry#*:}"
    if ! ip link show "$iface" >/dev/null 2>&1; then
      ip link add "$iface" type dummy
    fi
    ip address replace "$addr/32" dev "$iface"
    ip link set "$iface" up
  done
}

preflight
start_mysql
prepare_local_rf_network
start_core
network
echo "== 5/5 自检 =="
"$PREFIX/scripts/check-cn5g.sh"
