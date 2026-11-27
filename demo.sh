#!/usr/bin/env bash
# demo.sh — run one of the five demos with a single command.
#
#   ./demo.sh 1    short show: center + 2 captains + a GUI viewer on shm
#   ./demo.sh 2    the full show: 4 captains x 46 drones, two GUI viewers (shm and fifo/WATCH)
#   ./demo.sh 3    standby: 3 captains for 2 zones; after 8 s captain 0 is killed (swarmctl kill 0)
#   ./demo.sh 4    operator: status, pause, resume, tempo 240, then Ctrl-C (SIGINT) to the center
#   ./demo.sh 5    our own show (data/scores/smile.score): sunrise, sea, then a smiling face
#
# This script only starts the programs one by one, as a person would in separate terminals; the
# programs themselves never start each other. Every line of output is tagged with who printed it.
# Ctrl-C stops everything.
set -u
cd "$(dirname "$0")"

ADDR=fifo:/tmp/s.fifo
DEMO=${1:-}
case "$DEMO" in 1|2|3|4|5) ;; *) sed -n '2,9p' "$0"; exit 2 ;; esac

PIDS=()
cleanup() {
    for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    rm -f /tmp/s.fifo /tmp/s.fifo.*
}
trap 'echo; echo "[demo] stopping"; cleanup; exit 130' INT TERM

# start NAME CMD... : run CMD in the background, its output prefixed with [NAME]
start() {
    local name=$1; shift
    "$@" > >(awk -v n="$name" '{ print "[" n "] " $0; fflush() }') 2>&1 &
    PIDS+=($!)
    LAST=$!
}
ctl() {   # an operator command, shown as typed
    echo "[demo] \$ swarmctl $*"
    bin/swarmctl --center "$ADDR" "$@" 2>&1 | sed 's/^/[swarmctl] /'
}

[ -x bin/center ] || { echo "[demo] run 'make -B all' first"; exit 2; }
pkill -f "bin/(center|captain|viewer)" 2>/dev/null
rm -f /tmp/s.fifo /tmp/s.fifo.* /tmp/s.rec

if [ "$DEMO" = 2 ]; then
    SCORE=data/scores/show.score; CAPS=4; FOLLOWERS=46
elif [ "$DEMO" = 5 ]; then
    SCORE=data/scores/smile.score; CAPS=4; FOLLOWERS=46
else
    SCORE=data/scores/short.score; CAPS=2; FOLLOWERS=8
fi

echo "[demo] demo $DEMO: $SCORE, $CAPS zones x $FOLLOWERS drones"
start center bin/center --listen "$ADDR" --score "$SCORE" --captains "$CAPS" \
      --followers "$FOLLOWERS" --bus shm:live --record file:/tmp/s.rec
CENTER=$LAST
sleep 0.5                                   # the center creates the FIFO and the shm bus first

start viewer-shm bin/viewer --from shm:live --gui
[ "$DEMO" = 2 ] && start viewer-fifo bin/viewer --from "$ADDR" --gui
sleep 0.5

NCAP=$CAPS
[ "$DEMO" = 3 ] && NCAP=$((CAPS + 1))       # one more than the zones: a standby
for i in $(seq 1 "$NCAP"); do
    start "captain$i" bin/captain --center "$ADDR"
    sleep 0.2
done

case "$DEMO" in
3)  sleep 8; ctl kill 0 ;;
4)  sleep 5;  ctl status; ctl pause
    sleep 3;  ctl status; ctl resume
    sleep 3;  ctl tempo 240
    sleep 4;  ctl status
    sleep 3;  echo "[demo] Ctrl-C to the center (SIGINT)"; kill -INT "$CENTER" ;;
esac

wait "$CENTER"
sleep 1
echo
echo "[demo] the show is over. Recording: $(bin/viewer --from file:/tmp/s.rec --check 2>&1 | tail -1)"
left=$(ls /tmp/s.fifo* 2>/dev/null)
echo "[demo] FIFOs left in /tmp: ${left:-none}"
read -r -p "[demo] press Enter to close the windows "
cleanup
