#!/bin/sh
# BusyBox ash, kmh cachefix. The core stays on 241.
set -eu
base=/opt/apps/oai
run=$base/run-xiangshan
log=$run/logs/gnb.log
export K3_START_CORE=0 OAI_B210_SL_AHEAD=18 OAI_B210_STREAM_PRACH=1
case ${1:-start} in
  check|stop|status|log) exec sh "$base/run-cfg40.sh" "$1" ;;
  start) ;;
  *) echo 'usage: sh gnb.sh [start|check|status|log|stop]' >&2; exit 2 ;;
esac
alive() {
  [ -s "$run/gnb.pid" ] && kill -0 "$(cat "$run/gnb.pid")" 2>/dev/null
}
if ! alive; then
  echo 'Preparing eth0 and checking the link to 241...'
  sh /usr/bin/on || {
    echo 'Network setup failed. gNB was not started.' >&2
    exit 1
  }
  sh "$base/run-cfg40.sh" start
fi
echo 'Waiting for B210 BCCH (up to 5 min)...'
n=0
while alive && [ "$n" -lt 150 ]; do
  if grep -q 'B210 BCCH calendar armed' "$log"; then
    echo 'BCCH READY - run ~/oai/scripts/ue.sh on 241'; exit 0
  fi
  sleep 2
  n=$((n + 1))
done
echo "BCCH not ready. Check $log" >&2
tail -n 12 "$log" >&2 || true
exit 1
