#!/usr/bin/env bash
# RM520N-GL attached to server 35. Only the lab SIM and PLMN are eligible.
set -euo pipefail
export LC_ALL=C
S=$(dirname "$(readlink -f "$0")")
C=$S/../ext/x86_cn5g_and_mariaDB
NET=$S/host-net35.py
LAB=26299
APN=oai.ipv4
fail() { echo "停止：$*" >&2; exit 1; }
field() { awk -v k="$1" '$1==k {print $NF; exit}' <<< "$2"; }

# Do not log / retain the IMSI or any other unique modem identifier.
modem() {
  local devices
  devices=$(timeout 10 mmcli -L) || return 1
  M=$(awk '/\[Quectel\] RM520N-GL/ {print $1}' <<< "$devices")
  [[ $M =~ ^/org/freedesktop/ModemManager1/Modem/[0-9]+$ ]] || return 1
  report
}

report() {
  INFO=$(timeout 10 mmcli -m "$M" -K) || return 1
  grep -Eq '^modem.generic.ports.value\[[0-9]+\] +: wwan0 \(net\)' <<< "$INFO" || return 1
  STATE=$(field modem.generic.state "$INFO")
  POWER=$(field modem.generic.power-state "$INFO")
  PLMN=$(field modem.3gpp.operator-code "$INFO")
  REG=$(field modem.3gpp.registration-state "$INFO")
  [[ -n $STATE ]]
}

lab_sim() {
  local path data id
  path=$(field modem.generic.sim "$INFO")
  [[ $path =~ ^/org/freedesktop/ModemManager1/SIM/[0-9]+$ ]] || return 1
  data=$(timeout 10 mmcli -i "$path" -K) || return 1
  id=$(field sim.properties.imsi "$data")
  [[ $(field sim.properties.active "$data") == yes && $id =~ ^26299[0-9]{6}6069$ ]]
}

# Fail closed on a foreign, transitioning or unidentifiable active bearer.
bearers() {
  local b data
  ACTIVE= INFO4=
  while IFS= read -r b; do
    [[ -n $b ]] || continue
    data=$(timeout 10 mmcli -b "$b" -K) || return 1
    case $(field bearer.status.connected "$data") in
      no) continue;;
      yes) ;;
      *) return 1;;
    esac
    [[ -z $ACTIVE && $(field bearer.status.interface "$data") == wwan0 &&
       $(field bearer.properties.apn "$data") == "$APN" ]] || return 1
    ACTIVE=$b
    INFO4=$data
  done < <(awk '/^modem.generic.bearers.value/ {print $NF}' <<< "$INFO")
  [[ $STATE != connected || -n $ACTIVE ]]
}

registered() {
  [[ $PLMN == "$LAB" && $REG == home && ( $STATE == registered || $STATE == connected ) ]]
}

core_ok() {
  local status
  status=$("$C/scripts/status-cn5g.sh") || return 1
  [[ $(grep -c ' RUNNING ' <<< "$status") == 4 ]] &&
    ip -4 address show dev tun0 2>/dev/null | grep -q 'inet 12[.]1[.]1[.]1/24 '
}

n2() {
  ss -H -A sctp -n | grep -E 'ESTAB.*192[.]168[.]235[.]1(%[^: ]+)?:38412 +192[.]168[.]235[.]2:' >/dev/null
}

status() {
  local rc=0 ue target
  if core_ok; then echo '5GC 和 tun0 已就绪'; else echo '5GC 或 tun0 未就绪'; rc=1; fi
  if n2; then echo 'gNB N2 已连接'; else echo 'gNB N2 未连接'; rc=1; fi
  modem || { echo '未找到唯一的 RM520N-GL 与 wwan0'; return 1; }
  printf 'RM520N-GL  state=%s  power=%s  registration=%s\n' "$STATE" "$POWER" "$REG"
  if lab_sim; then echo '实验 SIM 匹配'; else echo '实验 SIM 未确认'; rc=1; fi
  if registered; then echo '已注册实验网 26299'; else echo '尚未注册实验网 26299'; fi
  if bearers && [[ -n $ACTIVE ]] && registered; then
    ue=$(field bearer.ipv4-config.address "$INFO4")
    printf 'APN %s  IPv4 %s\n' "$APN" "$ue"
    ip -o -4 addr show dev wwan0 | grep -F "inet $ue/" >/dev/null || rc=1
    target=$(getent ahostsv4 baidu.com | awk 'NR==1{print $1}') || rc=1
    if [[ -n $target ]]; then
      ip -4 route get "$target" from "$ue" | grep -F 'dev wwan0' || rc=1
    fi
    [[ -e /run/oai-ue35.json ]] || rc=1
  else
    echo '实验承载未连接'
    rc=1
  fi
  ip -br -4 addr show dev wwan0
  ip -4 route show table main default
  return "$rc"
}

connect_lab() {
  local attempt
  modem || fail '未找到唯一的 RM520N-GL 与 wwan0'
  bearers || fail '模组有其他承载或状态未知'
  if [[ $POWER == low && $STATE == disabled ]]; then
    sudo mmcli -m "$M" --timeout=40 --set-power-state-on
    report || fail '无法重新读取模组状态'
  fi
  lab_sim || fail '实验 SIM 不匹配，未拨号'
  if [[ $STATE == disabled ]]; then
    sudo mmcli -m "$M" --timeout=90 --enable
    report || fail '模组未就绪'
    # Enabling the radio can immediately start 5G registration. Avoid a second
    # manual operator selection while that first registration is in progress.
    echo '等待实验 SIM 自动注册，最长 35 秒'
    local until_auto=$((SECONDS+35))
    while (( SECONDS < until_auto )); do
      report && lab_sim && bearers || fail '自动注册期间无法确认实验模组'
      if registered; then break; fi
      [[ -z $ACTIVE ]] || fail '自动注册期间出现其他承载'
      sleep 1
    done
  fi
  for attempt in 1 2; do
    report && lab_sim && bearers || fail '模组、实验 SIM 或承载状态异常'
    if [[ -n $ACTIVE ]]; then
      registered && [[ $STATE == connected ]] || fail '当前承载无法确认为实验网'
      return 0
    fi
    case "$STATE" in
      enabled|searching|registered) ;;
      *) fail "模组当前状态为 $STATE，未拨号";;
    esac
    if ! registered; then
      echo "正在注册实验网 26299，第 $attempt 次"
      sudo mmcli -m "$M" --timeout=170 --3gpp-register-in-operator="$LAB" || :
      report && lab_sim && bearers || fail '注册后无法确认实验 SIM 或承载'
    fi
    if registered && [[ -z $ACTIVE ]]; then
      echo "正在建立 $APN 会话"
      sudo mmcli -m "$M" --timeout=220 \
        --simple-connect="apn=$APN,ip-type=ipv4,operator-id=$LAB,allow-roaming=no" || :
    fi
    report && lab_sim && bearers || fail '无法确认实验承载'
    if registered && [[ -n $ACTIVE && $STATE == connected ]]; then return 0; fi
    if (( attempt == 1 )); then sleep 8; fi
  done
  fail '未建立实验网会话，请检查 gNB 和 AMF 日志。可用 ./ue35.sh --status 查看状态。'
}

start() {
  local ue mask gw
  local -a baidu
  core_ok || fail '请启动 ~/oai/scripts/core35.sh 并检查 tun0'
  n2 || fail '未发现 192.168.235.2 到 AMF 的 N2 连接，请等 gNB 就绪'
  [[ $(cat /sys/class/net/wwan0/qmi/raw_ip 2>/dev/null) == Y ]] || fail 'wwan0 未处于 QMI raw-IP 模式'
  mapfile -t baidu < <(getent ahostsv4 baidu.com | awk '!seen[$1]++{print $1}')
  (( ${#baidu[@]} )) || fail '35 无法解析 baidu.com'
  sudo -v
  sudo python3 "$NET" check "${baidu[@]}"
  connect_lab
  ue=$(field bearer.ipv4-config.address "$INFO4")
  mask=$(field bearer.ipv4-config.prefix "$INFO4")
  gw=$(field bearer.ipv4-config.gateway "$INFO4")
  [[ $ue =~ ^12[.]1[.]1[.][0-9]{1,3}$ && $mask =~ ^(2[4-9]|3[0-2])$ ]] || fail '未获得有效实验 IPv4'
  printf '实验承载 IPv4 %s/%s  网关 %s\n' "$ue" "$mask" "$gw"
  core_ok && n2 || fail '5GC 或 N2 已断开，未更新主机网络'
  sudo python3 "$NET" up "$ue/$mask" "${baidu[@]}"
  ip -br -4 addr show dev wwan0
  printf 'ping -I %s -c 4 baidu.com\nping -c 4 baidu.com\n' "$ue"
}

stop_radio() {
  if ! modem; then echo '无法定位实验模组，仅清理本机配置'; return 0; fi
  if [[ $POWER == low && $STATE == disabled ]]; then return 0; fi
  if ! lab_sim; then echo '实验 SIM 未确认，保留模组状态'; return 0; fi
  if ! bearers; then echo '发现其他连接或状态不明，保留模组状态'; return 1; fi
  if [[ $PLMN != "$LAB" && ( $PLMN != -- || ! -e /run/oai-ue35.json ) ]]; then
    echo '没有可确认的实验网连接，保留模组状态'
    return 0
  fi
  if [[ -n $ACTIVE ]]; then
    sudo mmcli -b "$ACTIVE" --timeout=45 --disconnect || return 1
  fi
  report && bearers && [[ -z $ACTIVE ]] || return 1
  case "$STATE" in
    disabled) ;;
    enabled|searching|registered) sudo mmcli -m "$M" --timeout=60 --disable || return 1;;
    *) return 1;;
  esac
  sudo mmcli -m "$M" --timeout=40 --set-power-state-low || return 1
  report && [[ $POWER == low && $STATE == disabled ]]
}

stop() {
  local rc=0
  sudo -v
  stop_radio || rc=1
  sudo python3 "$NET" down || fail '主机网络清理未完成，请重试 --stop'
  echo '已清理本次 UE 的主机配置，保留 tun0 和原主机默认路由。'
  (( rc == 0 )) || fail '模组停止未确认，请检查 --status 后重试'
}

case "${1:-up}" in
  --status) status || :; exit 0;;
  --check) status; exit $?;;
  --help|-h) echo '用法：./ue35.sh [up|--status|--check|--stop]'; exit 0;;
  up|--stop) ;;
  *) fail '用法：./ue35.sh [up|--status|--check|--stop]';;
esac
[[ $EUID != 0 ]] || fail '请以普通用户执行，脚本会按需调用 sudo'
mkdir -p "$C/run"
if [[ ${1:-up} == up ]]; then
  exec 7>"$C/run/core.lock"
  flock -sn 7 || fail '核心网正在启停'
fi
exec 8>"$C/run/ue.lock"
flock -n 8 || fail '已有 UE 操作正在执行'
if [[ ${1:-up} == up ]]; then start; else stop; fi
