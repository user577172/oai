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
  echo '实验模组仍注册但旧承载已断开，重新入网…'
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
    if grep -Eq 'generic.power-state +: low' <<< "$state"; then sudo mmcli -m "$M" --set-power-state-on; fi
    if grep -Eq 'generic.state +: disabled' <<< "$state"; then sudo mmcli -m "$M" --enable; fi
    if grep -Eq '^modem.generic.state +: registered$' <<< "$state"; then refresh_lab_registration; fi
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
stop_ue() {
  local modems M LAB_BEARER BEARER release_failed=0
  sudo -v
  # The FPGA, N2 and even ModemManager may already be offline.
  if modems=$(timeout 8s mmcli -L); then
    M=$(awk '/RM520N-GL/ {n=split($1,p,"/");print p[n]}' <<< "$modems")
    if [[ ! $M =~ ^[0-9]+$ ]]; then
      echo '未找到唯一的 RM520N-GL，仅清理主机配置。' >&2
    elif get_bearer; then
      if sudo mmcli -b "$LAB_BEARER" --timeout=30 --disconnect; then
        echo '已断开 wwan0 上的 oai.ipv4 实验承载。'
      else
        echo '模组未确认承载释放，继续清理主机配置。' >&2
        release_failed=1
      fi
    else
      echo '未检测到可断开的实验承载，仅清理主机配置。'
    fi
  else
    echo '无法查询模组，仅清理主机配置。' >&2
  fi
  sudo python3 "$S/host-net.py" down || fail '主机清理未完成，请检查上方错误后重试 --stop。'
  echo 'UE 主机清理完成。保留 wwan0 网卡、核心网 tun0 和主机默认路由。'
  return "$release_failed"
}

case ${1:-up} in
  up) ue;;
  --stop|stop) stop_ue;;
  down) sudo python3 "$S/host-net.py" down; echo '已撤销本脚本的主机路由、地址和临时 NAT。未断开模组。';;
  *) echo '用法: ~/oai/scripts/ue.sh [up|--stop|stop|down]';exit 2;;
esac
