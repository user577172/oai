#!/usr/bin/env bash
# 241 / cachefix. Run as xsai-6g.
set -euo pipefail
S=$(dirname "$(readlink -f "$0")")
ROOT=$(dirname "$S")
C=$ROOT/ext/x86_cn5g_and_mariaDB
fail() { echo "停止：$*" >&2; exit 1; }
[[ $EUID != 0 ]] || fail '请用普通用户执行此脚本，脚本会在需要时调用 sudo。'
get_bearer() {
  local b props report
  report=$(mmcli -m "$M" -K) || return 1
  grep -Eq 'generic.state +: connected$' <<< "$report" || return 1
  grep -Eq '3gpp.operator-code +: 26299$' <<< "$report" || return 1
  for b in $(mmcli -m "$M" -K | awk '/modem.generic.bearers.value/ {print $NF}'); do
    props=$(mmcli -b "$b" -K) || continue
    if awk '$1=="bearer.status.connected" && $NF=="yes"{c=1} $1=="bearer.status.interface" && $NF=="wwan0"{i=1} $1=="bearer.properties.apn" && $NF=="oai.ipv4"{a=1} END{exit !(c&&i&&a)}' <<< "$props"; then
      LAB_BEARER=$b; BEARER=$props; return 0
    fi
  done
  return 1
}
value() { awk -v key="bearer.ipv4-config.$1" '$1==key {print $NF;exit}' <<< "$BEARER"; }
# A previous disconnect can leave a registered UE with stale radio context.
# Only re-register this lab modem if no bearer is in use.
refresh_lab_registration() {
  local report b props seen=0
  report=$(mmcli -m "$M" -K) || fail '读取模组状态失败'
  grep -Eq '^modem.generic.state +: registered$' <<< "$report" || return 0
  grep -Eq '^modem.3gpp.operator-code +: 26299$' <<< "$report" || return 0
  for b in $(awk '/modem.generic.bearers.value/ {print $NF}' <<< "$report"); do
    props=$(mmcli -b "$b" -K) || fail '无法确认承载状态，未重置模组'
    grep -Eq '^bearer.status.connected +: no$' <<< "$props" || fail '存在在用或状态未知的承载，未重置模组'
    if grep -Eq '^bearer.properties.apn +: oai[.]ipv4$' <<< "$props"; then seen=1; fi
  done
  (( seen )) || return 0
  echo '首次拨号失败，实验模组无活动承载，重新入网…'
  cycle_idle_modem
}

cycle_idle_modem() {
  sudo mmcli -m "$M" --timeout=60 --disable
  sudo mmcli -m "$M" --set-power-state-low
  sleep 30
  sudo mmcli -m "$M" --set-power-state-on
  sudo mmcli -m "$M" --enable
}

ue() {
  [[ $("$C/scripts/status-cn5g.sh" | grep -c ' RUNNING') == 4 ]] || fail '先执行 ~/oai/scripts/core.sh'
  if ! ss -H -A sctp -n | grep -E 'ESTAB.*10[.]128[.]157[.]241.*:38412 +10[.]128[.]157[.]200:' >/dev/null; then
    fail 'N2 未连接。请先在香山执行 sh /opt/apps/oai/gnb.sh start，等广播就绪。'
  fi
  sudo -v
  M=$(mmcli -L | awk '/RM520N-GL/ {n=split($1,p,"/");print p[n]}')
  [[ $M =~ ^[0-9]+$ ]] || fail '未找到唯一的 RM520N-GL'
  if ! get_bearer; then
    state=$(mmcli -m "$M" -K)
    if grep -Eq 'generic.state +: connected' <<< "$state"; then fail '其他 APN 正在使用该模组，未断开'; fi
    if grep -Eq 'generic.power-state +: low' <<< "$state"; then
      sudo mmcli -m "$M" --set-power-state-on
      state=$(mmcli -m "$M" -K)
    fi
    if grep -Eq 'generic.state +: disabled' <<< "$state"; then sudo mmcli -m "$M" --enable; fi
    # A disconnected bearer can coexist with a fresh registration. Try it before cycling the modem.
    if grep -Eq 'modem.generic.state +: registered$' <<< "$state"; then
      echo 'UE 已注册，优先复用当前注册建立数据会话。'
    fi
    echo '等待 UE 注册并建立 oai.ipv4 会话…'
    for attempt in 1 2; do
      sudo mmcli -m "$M" --timeout=220 --simple-connect='apn=oai.ipv4,ip-type=ipv4' || true
      if get_bearer; then break; fi
      if ((attempt == 2)); then fail '连接失败，检查终端二，稍后重试 ~/oai/scripts/ue.sh'; fi
      echo '等待旧连接释放，重新检查模组状态…'
      sleep 12
      if get_bearer; then break; fi
      current=$(mmcli -m "$M" -K | awk '$1=="modem.generic.state" {print $NF}')
      case "$current" in
        searching|enabled) cycle_idle_modem;;
        registered) refresh_lab_registration;;
        *) fail "模组状态为 $current，未自动中断该连接";;
      esac
    done
  fi
  UE=$(value address); PREFIX=$(value prefix); GW=$(value gateway)
  [[ $UE =~ ^12[.]1[.]1[.][0-9]{1,3}$ && $GW =~ ^12[.]1[.]1[.][0-9]{1,3}$ && $PREFIX =~ ^([1-2][0-9]|3[0-2])$ ]] || fail '承载 IPv4 不符合当前实验网'
  python3 -c 'import ipaddress as i,sys; a=i.ip_interface(sys.argv[1]); g=i.ip_address(sys.argv[2]); sys.exit(not (g in a.network and a.ip!=g and a.ip!=i.ip_address("12.1.1.1")))' "$UE/$PREFIX" "$GW" || fail '模组地址或网关异常'
  printf 'UE %s/%s  网关 %s  APN oai.ipv4\n' "$UE" "$PREFIX" "$GW"
  ip -4 addr show dev tun0 | grep -q 'inet 12.1.1.1/24 ' || fail 'tun0 未就绪'
  mapfile -t DST < <(getent ahostsv4 baidu.com | awk '!a[$1]++ {print $1}')
  (( ${#DST[@]} > 0 )) || fail '241 无法解析 baidu.com'
  sudo python3 "$S/host-net.py" "$UE/$PREFIX" "$GW" "${DST[@]}"
  ip -4 -br addr show dev wwan0
  printf '\n已配置，直接在当前普通终端输入：\nping -I %s -c 4 baidu.com\nping -c 4 baidu.com\n' "$UE"
}
# Only touch the lab modem. Even when N2 is gone, host-net.py can undo our own state.
stop_lab_modem() {
  local modems M report operator mode power b props active apn iface seen=0 other=0 foreign=0
  local -a owned=()
  if ! modems=$(timeout 8s mmcli -L); then
    echo '无法查询 ModemManager，仅清理本机实验配置。' >&2
    return 0
  fi
  M=$(awk '/RM520N-GL/ {n=split($1,p,"/");print p[n]}' <<< "$modems")
  if [[ ! $M =~ ^[0-9]+$ ]]; then
    echo '未找到唯一的 RM520N-GL，跳过模组操作。' >&2
    return 0
  fi
  report=$(mmcli -m "$M" -K) || return 1
  operator=$(awk '$1=="modem.3gpp.operator-code"{print $NF}' <<< "$report")
  mode=$(awk '$1=="modem.generic.state"{print $NF}' <<< "$report")
  power=$(awk '$1=="modem.generic.power-state"{print $NF}' <<< "$report")
  if [[ $mode == disabled && $power == low ]]; then
    echo 'UE 已停用，射频已处于低功耗。'
    return 0
  fi
  if [[ $operator != 26299 && $operator != -- && -n $operator ]]; then
    echo '当前模组不在实验网，保留模组状态。'
    return 0
  fi
  for b in $(awk '/modem.generic.bearers.value/{print $NF}' <<< "$report"); do
    props=$(mmcli -b "$b" -K) || return 1
    active=$(awk '$1=="bearer.status.connected"{print $NF}' <<< "$props")
    apn=$(awk '$1=="bearer.properties.apn"{print $NF}' <<< "$props")
    iface=$(awk '$1=="bearer.status.interface"{print $NF}' <<< "$props")
    if [[ $apn == oai.ipv4 ]]; then seen=1; else foreign=1; fi
    if [[ $active == yes && $apn == oai.ipv4 && $iface == wwan0 ]]; then
      owned+=("$b")
    elif [[ $active != no ]]; then
      other=1
    fi
  done
  # Registration may time out before host-net has created any state.
  # With no PLMN, only accept an idle, detached modem with lab bearers alone.
  if [[ $operator != 26299 ]] && ! { (( seen )) && [[ -e /run/oai-ue-native.json ]]; }; then
    if (( seen && !foreign && !other && ${#owned[@]} == 0 )) &&
       [[ $mode == enabled || $mode == searching || $mode == disabled ]] &&
       grep -Eq 'modem[.]3gpp[.]packet-service-state +: detached$' <<< "$report"; then
      echo '实验模组未附着，仅有已断开的 oai.ipv4 承载，清理拨号后的射频状态。'
    else
      echo '没有可确认的实验网注册，保留模组状态。'
      return 0
    fi
  fi
  for b in "${owned[@]}"; do
    sudo mmcli -b "$b" --timeout=30 --disconnect || return 1
  done
  if (( other )); then
    echo '还有其他承载或状态不明，保留模组电源。' >&2
    return 0
  fi
  # Let the UE deregister while the gNB and AMF are still up. Restore RF on the next start.
  report=$(mmcli -m "$M" -K) || return 1
  if grep -Eq 'modem.generic.state +: (connecting|connected|disconnecting)$' <<< "$report"; then
    echo '承载尚未释放，未停用模组。' >&2
    return 1
  fi
  if ! grep -Eq 'modem.generic.state +: disabled$' <<< "$report"; then
    sudo mmcli -m "$M" --timeout=60 --disable || return 1
  fi
  sudo mmcli -m "$M" --timeout=30 --set-power-state-low || return 1
  report=$(mmcli -m "$M" -K) || return 1
  grep -Eq 'modem.generic.state +: disabled$' <<< "$report" || return 1
  grep -Eq 'modem.generic.power-state +: low$' <<< "$report" || return 1
  echo '实验 UE 已停用，射频已切到低功耗。下次运行 ./ue.sh 自动恢复。'
}

stop_ue() {
  local rc=0
  sudo -v
  stop_lab_modem || rc=1
  sudo python3 "$S/host-net.py" down || fail 'UE 主机清理未完成，检查上方错误后重试 --stop。'
  echo 'UE 主机配置已清理，保留 wwan0 网卡、核心网 tun0 和主机默认路由。'
  (( rc == 0 )) || fail '主机配置已清理，但模组停止未确认，请重试 --stop。'
}

# Exclude overlapping modem operations. Core stop holds its own exclusive lock while calling --stop.
mkdir -p "$C/run"
if [[ ${1:-up} == up ]]; then
  exec 7>"$C/run/core.lock"
  flock -sn 7 || fail '核心网正在启停，请稍后重试。'
fi
exec 8>"$C/run/ue.lock"
flock -n 8 || fail '已有 UE 操作正在执行。'

case ${1:-up} in
  up) ue;;
  --stop|stop) stop_ue;;
  down) sudo python3 "$S/host-net.py" down; echo '已撤销本脚本的主机路由、地址和临时 NAT。未断开模组。';;
  *) echo '用法: ~/oai/scripts/ue.sh [up|--stop|stop|down]';exit 2;;
esac
