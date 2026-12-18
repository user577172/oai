#!/bin/sh
# BusyBox ash, KMH35. The core and the RM520N stay on the host.
set -eu
app=/opt/guest-apps/oai
run=/tmp/oai35
pidfile=$run/gnb.pid
log=$run/gnb.log
serial=31EC606
mkdir -p "$run"
cd "$run"
alive() {
  [ -s "$pidfile" ] && read -r pid < "$pidfile" && [ -d "/proc/$pid" ] &&
    tr '\000' ' ' <"/proc/$pid/cmdline" | grep -q "$run/bin/nr-softmodem"
}
check() {
  ip -4 addr show dev kmh35 | grep -q '192.168.235.2/30' || sh /opt/guest-apps/guest.sh
  ping -c 1 -W 8 -I 192.168.235.2 192.168.235.1
  [ -r /proc/net/sctp/eps ] || { echo "SCTP unavailable"; exit 1; }
  if ! grep -ql "^$serial$" /sys/bus/usb/devices/*/serial; then
    sh /opt/guest-apps/b210.sh
  fi
  for d in /sys/bus/usb/devices/*; do
    [ -r "$d/serial" ] && [ "$(cat "$d/serial")" = "$serial" ] || continue
    [ "$(cat "$d/speed")" = 5000 ] || { echo 'Expected B210 SuperSpeed';exit 1; }
    echo "B210 $serial USB3, N2/N3 192.168.235.2 -> 192.168.235.1"
    return
  done
  echo "Missing B210 $serial"; exit 1
}
case "${1:-start}" in
  check) check; exit ;;
  status) if alive;then echo "gNB running PID $pid";tail -n 6 "$log";else echo 'gNB stopped';exit 1;fi;exit;;
  log) exec tail -f "$log";;
  stop)
    if alive;then
      kill -INT "$pid"
      n=0
      while alive && [ "$n" -lt 15 ];do sleep 1;n=$((n+1));done
      if alive;then kill -TERM "$pid"; sleep 3;fi
      if alive;then kill -KILL "$pid";fi
    fi
    rm -f "$pidfile";exit;;
  start) if alive;then echo "gNB already running PID $pid";exit;fi;;
  *) echo 'gnb.sh start|status|check|stop|log'; exit 2;;
esac
check
if [ ! -f .ready ];then
  echo 'Unpacking RVV runtime into /tmp/oai35'
  tar -xf "$app/runtime.tar"
  for f in bin/nr-softmodem lib/ld-linux-riscv64-lp64d.so.1 lib/liboai_device.so lib/libldpc.so images/usrp_b210_fpga.bin;do
    [ -s "$f" ] || { echo "Missing $f"; exit 1; }
  done
  touch .ready
fi
mkdir -p /dev/shm
[ -r gnb.conf ] || cp "$app/gnb.conf" gnb.conf
[ -r window.sh ] || cp "$app/window.sh" window.sh
. "$run/window.sh"
[ ! -s "$log" ] || mv "$log" "gnb.$(date +%s).log"
export HOME="$run" TMPDIR=/tmp UHD_IMAGES_DIR="$run/images"
# Keep transient RU buffers in reusable heaps. Repeated munmap on this
# four-hart B2 can stall the machine in a remote TLB flush. Local to gNB.
export MALLOC_MMAP_MAX_=0 MALLOC_TRIM_THRESHOLD_=1073741824 MALLOC_ARENA_MAX_=4
ulimit -c 0
# Disable periodic stats writers and optional per-call CPU measurements on the 50 MHz FPGA.
nohup env LD_LIBRARY_PATH="$run/lib" "$run/lib/ld-linux-riscv64-lp64d.so.1" \
  --library-path "$run/lib" "$run/bin/nr-softmodem" -O "$run/gnb.conf" \
  '--MACRLCs.[0].min_grant_prb' 3 --thread-pool 2,3 \
  '--RUs.[0].sdr_addrs' "serial=$serial,num_recv_frames=16,$WINDOW_ARGS" \
  '--RUs.[0].ru_thread_core' 0 --usrp-tx-thread-config 0 \
  '--RUs.[0].sl_ahead' "$OAI_B210_SL_AHEAD" '--gNBs.[0].min_rxtxtime' 8 \
  --disable-stats --log_config.global_log_options level,nocolor,time >"$log" 2>&1 </dev/null &
echo $! > "$pidfile"
echo "RVV gNB PID $(cat "$pidfile"), log $log"
(
  n=0
  pinned=
  sleep 2
  while alive && [ "$n" -lt 240 ];do
    for t in /proc/"$pid"/task/*;do
      read -r comm < "$t/comm" || continue
      [ "$comm" = libusb_event ] || continue
      tid=${t##*/}
      case " $pinned " in *" $tid "*) continue;; esac
      if taskset -p 2 "$tid";then pinned="$pinned $tid";fi
    done
    # Avoid forking extra tasks throughout the connected session.
    if [ -n "$pinned" ] && [ "$n" -ge 75 ];then break;fi
    n=$((n+1));sleep 2
  done
) >usb-affinity.log 2>&1 </dev/null &
