#!/bin/sh
set -eu
export K3_START_CORE=0

ROOT=/opt/apps/oai
CORE="$ROOT/ext/cn5gcorenetwork"
ENV_FILE="${K3_RF_ENV_FILE:-$CORE/config/rf.env}"
BUILD="${K3_OAI_BUILD:-$ROOT/cmake_targets/ran_build/rv64-cross-kmh-v-release}"
GNB="$BUILD/nr-softmodem"
TEMPLATE=/usr/lib/oai-fourcore/gnb-fourcore.conf
RUN_DIR="$ROOT/run-xiangshan"
LOG_DIR="$RUN_DIR/logs"
PID_FILE="$RUN_DIR/gnb.pid"
RUNTIME="$RUN_DIR/gnb-a-no-v.runtime.conf"
CN_SCRIPT="$CORE/scripts/run-xiangshan-cn5g.sh"

die() { echo "ERROR: $*" >&2; exit 1; }
warn() { echo "WARN: $*" >&2; }
have() { command -v "$1" >/dev/null 2>&1; }
running() { [ -s "$PID_FILE" ] && kill -0 "$(cat "$PID_FILE")" 2>/dev/null; }

load_env() {
  [ -r "$ENV_FILE" ] || die "missing $ENV_FILE"
  # shellcheck disable=SC1090
  . "$ENV_FILE"
  [ -n "${USRP_SERIAL:-}" ] || die "set USRP_SERIAL in $ENV_FILE"
  AMF_IP=${AMF_IP:-$(awk -F= '$1=="HOST_IP" {print $2}' "$CORE/config/runtime.env")}
  GNB_N2_IP=${GNB_N2_IP:-$AMF_IP}
  GNB_N3_IP=${GNB_N3_IP:-$(awk -F= '$1=="GNB_N3_IP" {print $2}' "$CORE/config/runtime.env")}
  MCC=${MCC:-262}; MNC=${MNC:-99}; TAC=${TAC:-1}
  MIN_RXTXTIME=${K3_GNB_MIN_RXTXTIME:-12}
  SL_AHEAD=${K3_GNB_SL_AHEAD:-6}
GNB_IF=${GNB_IF:-eth0}; GNB_PREFIX=${GNB_PREFIX:-24}
}

check() {
  load_env
  [ "$(uname -m)" = riscv64 ] || die "expected riscv64, got $(uname -m)"
  [ -x "$GNB" ] || die "missing RV64 no-V nr-softmodem: $GNB"
  [ -f "$BUILD/libparams_libconfig.so" ] || die "missing $BUILD/libparams_libconfig.so"
  [ -r "$TEMPLATE" ] || die "missing $TEMPLATE"
  have ip || die "BusyBox/iproute2 'ip' command is required"
  ip link set "$GNB_IF" up || die "cannot bring up $GNB_IF"; ip -4 addr show dev "$GNB_IF" | grep -Fq "$GNB_N2_IP" || ip addr replace "$GNB_N2_IP/$GNB_PREFIX" dev "$GNB_IF"; ip -4 addr show dev "$GNB_IF" | grep -Fq "$GNB_N2_IP" || die "N2 address is not configured locally: $GNB_N2_IP"
  if [ "${K3_SKIP_UHD_PREFLIGHT:-0}" = 1 ]; then
    warn "Skipping UHD discovery preflight; nr-softmodem will probe B210 directly"
  elif have uhd_find_devices; then
    uhd_find_devices 2>&1 | grep -Fq "$USRP_SERIAL" || die "B210 serial $USRP_SERIAL was not found"
  else
    warn "uhd_find_devices is unavailable; B210 discovery will be deferred to nr-softmodem"
  fi
  echo "gNB preflight passed: RV64 no-V, N2=$GNB_N2_IP N3=$GNB_N3_IP USRP=$USRP_SERIAL"
}

write_config() {
  mkdir -p "$RUN_DIR" "$LOG_DIR"
  # Give the FPGA gNB time to deliver the first SRB0 PDSCH after contention resolution.
  sed '/^[[:space:]]*servingCellConfigCommon[[:space:]]*=/i\    TIMERS : { t300 = 2000; sr_ProhibitTimer = 64; };' "$TEMPLATE" >"$RUNTIME"
  # Match the SRB1 poll to the connected B210 feedback round trip.
  echo 'rlc = { srb = { t_poll_retransmit = "ms800"; t_reassembly = "ms200"; max_retx_threshold = "t32"; }; };' >>"$RUNTIME"
  sed -i \
    -e "s/tracking_area_code[[:space:]]*=[[:space:]]*[^;]*/tracking_area_code = $TAC/" \
    -e "s/mcc[[:space:]]*=[[:space:]]*[0-9][0-9]*/mcc = $MCC/" \
    -e "s/mnc[[:space:]]*=[[:space:]]*[0-9][0-9]*/mnc = $MNC/" \
    -e "s#^[[:space:]]*amf_ip_address.*#amf_ip_address = ({ ipv4 = \"$AMF_IP\"; });#" \
    -e "s#GNB_IPV4_ADDRESS_FOR_NG_AMF[[:space:]]*=[[:space:]]*\"[^\"]*\"#GNB_IPV4_ADDRESS_FOR_NG_AMF = \"$GNB_N2_IP\"#" \
    -e "s#GNB_IPV4_ADDRESS_FOR_NGU[[:space:]]*=[[:space:]]*\"[^\"]*\"#GNB_IPV4_ADDRESS_FOR_NGU = \"$GNB_N3_IP\"#" \
    "$RUNTIME"
}

start() {
  [ "$(id -u)" = 0 ] || die "run as root insid Xiangshan Linux"
  check
  ping -c 1 -W 5 "$AMF_IP" >/dev/null 2>&1 || die "AMF unreachable; wait for Ethernet link before starting gNB"
  running && die "gNB already runs as PID $(cat "$PID_FILE")"
  if [ "${K3_START_CORE:-1}" = 1 ]; then "$CN_SCRIPT" start; fi
  write_config
  . "$ROOT/scripts/b210-window.sh"
  # Preserve the cachefix SC16 transport and broadcast timing on the non-RVV guest.
  export OAI_B210_TX_SC8="${OAI_B210_TX_SC8:-0}"
  export OAI_B210_BCCH_PRIO="${OAI_B210_BCCH_PRIO:-0}"
  export OAI_B210_BCCH_LEAD_US="${OAI_B210_BCCH_LEAD_US:-12500}"
  sed -i '/pusch_TargetSNRx10/s/$/ pusch_FailureThres = 40;/' "$RUNTIME"
  grep -q 'pusch_FailureThres = 40;' "$RUNTIME" || die 'missing MAC setting'
  set --
  if [ "${OAI_B210_RA_SMALL_GRANT:-0}" = 1 ]; then
    set -- '--MACRLCs.[0].min_grant_prb' 3
  fi
  reorder=""
  [ "${K3_GNB_REORDER_DISABLE:-0}" = 1 ] && reorder="--reorder-thread-disable 1"
  nohup env UHD_IMAGES_DIR="$ROOT/runtime-libs/usr/share/uhd/images" LD_LIBRARY_PATH="$BUILD:$ROOT/runtime-libs/usr/lib/riscv64-linux-gnu:$ROOT/runtime-libs/lib/riscv64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$ROOT/runtime-libs/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1" --library-path "$BUILD:$ROOT/runtime-libs/usr/lib/riscv64-linux-gnu:$ROOT/runtime-libs/lib/riscv64-linux-gnu" "$GNB" -O "$RUNTIME" "$@" --thread-pool 2,3 --RUs.[0].sdr_addrs "serial=$USRP_SERIAL,num_recv_frames=${B210_RECV_FRAMES:-512},$WINDOW_ARGS" --telnetsrv \
    --RUs.[0].ru_thread_core 0 --usrp-tx-thread-config 0 \
    --RUs.[0].sl_ahead "$SL_AHEAD" $reorder \
    --gNBs.[0].min_rxtxtime "$MIN_RXTXTIME" -q \
    --log_config.global_log_options level,nocolor,time \
    >"$LOG_DIR/gnb.log" 2>&1 </dev/null &
  echo $! >"$PID_FILE"
  # UHD creates libusb_event on the RU CPU. Keep USB completion off that CPU on this four-core board.
  if command -v taskset >/dev/null 2>&1 && [ -d /sys/devices/system/cpu/cpu1 ]; then
    (
      gnb_pid=$(cat "$PID_FILE")
      pinned=
      n=0
      while [ "$n" -lt 120 ] && [ -d "/proc/$gnb_pid/task" ]; do
        for thread in /proc/"$gnb_pid"/task/*; do
          read -r name < "$thread/comm" || continue
          if [ "$name" = libusb_event ]; then
            tid=${thread##*/}
            case " $pinned " in *" $tid "*) continue ;; esac
            if taskset -p 2 "$tid"; then pinned="$pinned $tid"; fi
          fi
        done
        sleep 2
        n=$((n+1))
      done
    ) >"$LOG_DIR/usb-affinity.log" 2>&1 &
  fi
  sleep 4
  running || { tail -n 60 "$LOG_DIR/gnb.log" 2>/dev/null || true; die "gNB failed during startup"; }
  echo "gNB started: PID $(cat "$PID_FILE"); log: $LOG_DIR/gnb.log"
}

stop() {
  [ "$(id -u)" = 0 ] || die "run as root inside Xiangshan Linux"
  if running; then
    pid=$(cat "$PID_FILE"); kill "$pid" 2>/dev/null || true
    n=0; while kill -0 "$pid" 2>/dev/null && [ "$n" -lt 10 ]; do sleep 1; n=$((n+1)); done
    kill -9 "$pid" 2>/dev/null || true
  fi
  rm -f "$PID_FILE"
  echo "gNB stopped; core remains running"
}

status() {
  if running; then echo "gNB: running PID $(cat "$PID_FILE")"; else echo "gNB: stopped"; fi
  "$CN_SCRIPT" status || true
}

case "${1:-}" in
  check) check; [ "${K3_START_CORE:-1}" = 0 ] || "$CN_SCRIPT" check ;;
  start) start ;;
  stop) stop ;;
  stop-all) stop; "$CN_SCRIPT" stop ;;
  restart) stop; "$CN_SCRIPT" stop || true; sleep 2; start ;;
  status) status ;;
  log) tail -f "$LOG_DIR/gnb.log" ;;
  *) echo "Usage: $0 {check|start|stop|stop-all|restart|status|log}" >&2; exit 2 ;;
esac
