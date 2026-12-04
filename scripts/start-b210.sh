#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
core="$root/ext/cn5gcorenetwork"
build="${K3_OAI_BUILD:-$root/cmake_targets/ran_build/rv64-kmh-v-release}"
config="${K3_GNB_CONFIG:-$core/config/gnb-a-no-v.conf}"
unit=oai-k3-b210.service
logs="$HOME/log/oai/rf"

helper_cpu=6
irq_cpu=7
cpu_properties=(--property=CPUAffinity=0-6)
pool=3,4,5
ru_cpu=2
rx_cpu=0
tx_cpu=1
usrp_tx=1
transport_args=""
measurement_args=(-q)
slot_env=()

if [[ ${1:-start} == start-four-core || ${1:-start} == start-two-core ]]; then
  config="${K3_GNB_CONFIG:-$core/config/gnb-k3-four-core.conf}"
  helper_cpu=7
  cpu_properties=(--property=AllowedCPUs=4-7 --property=CPUAffinity=4-7)
  pool=4,5
  ru_cpu=6
  rx_cpu=4
  tx_cpu=5
  usrp_tx=0
  transport_args=",send_frame_size=7696,recv_frame_size=7696"
  if [[ ${1:-start} == start-two-core ]]; then
    config="${K3_GNB_CONFIG:-$core/config/gnb-k3-two-core.conf}"
    cpu_properties=(--slice=oairf.slice --property=AllowedCPUs=6-7 --property=CPUAffinity=6-7)
    pool=6,7
    ru_cpu=6
    rx_cpu=6
    tx_cpu=7
    irq_cpu=5
    helper_cpu=6,7
    transport_args=",send_frame_size=7696,recv_frame_size=15376,oai_sparse_tx=1"
    measurement_args=()
  fi
fi

if [[ ${1:-start} == start-one-core ]]; then
  config="${K3_GNB_CONFIG:-$core/config/gnb-k3-one-core.conf}"
  cpu_properties=(--slice=oairf.slice --property=AllowedCPUs=7 --property=CPUAffinity=7)
  pool=7
  ru_cpu=7
  rx_cpu=7
  tx_cpu=7
  helper_cpu=7
  irq_cpu=6
  usrp_tx=0
  slot_env=(--setenv=OAI_B210_INLINE_L1=1 --setenv=OAI_N2_IMMEDIATE_SACK=1)
  transport_args=",send_frame_size=7696,recv_frame_size=15376,oai_sparse_tx=1,oai_rx_sc8=1"
  measurement_args=()
fi

irq_state="$logs/usb-irq-affinity"
restore_usb_irq() {
  [[ -s "$irq_state" ]] || return 0
  local irq affinity
  read -r irq affinity < "$irq_state"
  printf '%s\n' "$affinity" | sudo tee "/proc/irq/$irq/smp_affinity_list" >/dev/null
  rm -f -- "$irq_state"
}
tune_usb_irq() {
  local device controller bus irq
  for device in /sys/bus/usb/devices/*; do
    [[ -r "$device/serial" && "$(<"$device/serial")" == "$USRP_SERIAL" ]] || continue
    controller="$(dirname "$(dirname "$(readlink -f "$device")")")"
    for bus in "$controller"/usb*; do
      irq="$(awk -v name="xhci-hcd:${bus##*/}" '$NF == name {sub(/:$/, "", $1); print $1; exit}' /proc/interrupts)"
      [[ -n "$irq" ]] || continue
      printf '%s %s\n' "$irq" "$(<"/proc/irq/$irq/smp_affinity_list")" > "$irq_state"
      printf '%s\n' "$irq_cpu" | sudo tee "/proc/irq/$irq/smp_affinity_list" >/dev/null
      return 0
    done
  done
  echo "B210 USB interrupt not found for serial $USRP_SERIAL" >&2
  return 1
}

spread_uhd_ru_workers() {
  # UHD helpers inherit the RU affinity. Move them to the USB worker CPU.
  local pid task tid name
  local -a ru_tids=()
  pid=$(sudo systemctl show "$unit" -p MainPID --value)
  [[ "$pid" =~ ^[1-9][0-9]*$ && -d "/proc/$pid/task" ]] || return 0
  while IFS= read -r tid; do ru_tids+=("$tid"); done < <(
    for task in "/proc/$pid/task"/*; do
      [[ -r "$task/comm" ]] || continue
      [[ "$(<"$task/comm")" == ru_thread ]] && printf '%s\n' "${task##*/}"
    done | sort -n
  )
  for tid in "${ru_tids[@]:1}"; do
    sudo taskset -pc "$helper_cpu" "$tid" >/dev/null || continue
    printf 'RU helper %s -> CPU %s\n' "$tid" "$helper_cpu"
  done
  for task in "/proc/$pid/task"/*; do
    [[ -r "$task/comm" ]] || continue
    tid="${task##*/}"
    name=$(<"$task/comm")
    case "$name" in
      uhd_log|libusb_event|trx_usrp_write_*)
        sudo taskset -pc "$helper_cpu" "$tid" >/dev/null || continue
        printf '%s %s -> CPU %s\n' "$name" "$tid" "$helper_cpu"
        ;;
    esac
  done
}
case "${1:-start}" in
  start|start-four-core|start-two-core|start-one-core)
    source "$core/config/rf.env"
    if [[ ${1:-start} == start-one-core ]]; then
      K3_GNB_SL_AHEAD=${K3_ONE_CORE_SL_AHEAD:-16}
    fi
    if systemctl is-active --quiet "$unit"; then
      echo "$unit is already running"
      exit 0
    fi
    : "${USRP_SERIAL:?Set USRP_SERIAL in rf.env}"
    [[ -x "$build/nr-softmodem" && -f "$build/liboai_usrpdevif.so" && -r "$config" ]] ||
      { echo "Missing gNB binary, USRP module or configuration" >&2; exit 1; }
    sudo "$core/scripts/check-cn5g.sh"
    mkdir -p "$logs"
    restore_usb_irq
    trap restore_usb_irq ERR
    tune_usb_irq
    log="$(mktemp "$logs/gnb-$(date +%Y%m%d-%H%M%S)-XXXXXX.log")"
    stats_dir="${log%.log}-stats"
    mkdir -p "$stats_dir"
    sudo systemd-run --collect --unit="$unit" --property=Type=exec \
      --property="StandardOutput=append:$log" --property=StandardError=inherit \
      --property=LimitMEMLOCK=infinity --property=Nice=-20 "${cpu_properties[@]}" --working-directory="$stats_dir" \
      "${slot_env[@]}" --setenv="LD_LIBRARY_PATH=$build" "$build/nr-softmodem" -O "$config" \
      --gNBs.[0].amf_ip_address.[0].ipv4 "$AMF_IP" \
      --gNBs.[0].NETWORK_INTERFACES.GNB_IPV4_ADDRESS_FOR_NG_AMF "${GNB_N2_IP%/*}" \
      --gNBs.[0].NETWORK_INTERFACES.GNB_IPV4_ADDRESS_FOR_NGU "${GNB_N3_IP%/*}" \
      --gNBs.[0].min_rxtxtime "${K3_GNB_MIN_RXTXTIME:-8}" \
      --RUs.[0].sl_ahead "${K3_GNB_SL_AHEAD:-8}" \
      --thread-pool "$pool" --RUs.[0].ru_thread_core "${K3_RU_CORE:-$ru_cpu}" \
      --L1s.[0].L1_rx_thread_core "${K3_L1_RX_CORE:-$rx_cpu}" \
      --L1s.[0].L1_tx_thread_core "${K3_L1_TX_CORE:-$tx_cpu}" \
      --usrp-tx-thread-config "${K3_USRP_TX_THREAD:-$usrp_tx}" \
      --RUs.[0].sdr_addrs "type=b200,serial=$USRP_SERIAL$transport_args" "${measurement_args[@]}" \
      --log_config.global_log_options level,nocolor,time
    ln -sfn "${log##*/}" "$logs/gnb-latest.log"
    for _ in {1..10}; do
      systemctl is-active --quiet "$unit"
      grep -qaF 'rf device ready' "$log" && break
      sleep 1
    done
    systemctl is-active --quiet "$unit"
    spread_uhd_ru_workers
    trap - ERR
    printf 'gNB log: %s\n' "$log"
    ;;
  status) systemctl --no-pager --lines=0 status "$unit" ;;
  logs)
    shift
    tail "$@" -- "$logs/gnb-latest.log"
    ;;
  stop)
    if systemctl is-active --quiet "$unit"; then
      sudo systemctl stop "$unit"
    fi
    restore_usb_irq
    ;;
  *) echo "Usage: $0 [start|start-four-core|start-two-core|start-one-core|status|logs|stop]" >&2; exit 2 ;;
esac
