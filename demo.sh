#!/usr/bin/env bash
# demo.sh — run one of the demos with a single command.
#
#   ./demo.sh 1    short show: center + 2 captains + a GUI viewer on shm
#   ./demo.sh 2    the full show: 4 captains x 46 drones, two GUI viewers (shm and fifo/WATCH)
#   ./demo.sh 3    standby: 3 captains for 2 zones; after 8 s captain 0 is killed (swarmctl kill 0)
#   ./demo.sh 4    operator: status, pause, resume, tempo 240, then Ctrl-C (SIGINT) to the center
#   ./demo.sh 5    our own show (data/scores/smile.score): sunrise, sea, then a smiling face
#  Phase 3 (tcp: + udp:, every drone a performer process):
#   ./demo.sh 6    short failure demo: a performer is killed (a spare takes over), a captain is
#                  killed (the standby takes over, orphans are rehomed), then Ctrl-C to the center
#   ./demo.sh 7    the full show: 4 captains x 46 performers, 20% UDP loss, captain 0 killed
#   ./demo.sh 6 web, ./demo.sh 7 web: the same, watched in a web browser (http://127.0.0.1:8080)
#
# On Linux each program gets its own address with SWARM_BIND (127.0.0.x, 127.0.1.x): as if each
# ran on a machine of its own. macOS has only 127.0.0.1, so there they all share it.
# This script only starts the programs one by one, as a person would in separate terminals; the
# programs themselves never start each other. Every line of output is tagged with who printed it.
# Ctrl-C stops everything.
set -u
cd "$(dirname "$0")"

ADDR=fifo:/tmp/s.fifo
DEMO=${1:-}
WEB=${2:-}
case "$DEMO" in 1|2|3|4|5|6|7) ;; *) sed -n '2,18p' "$0"; exit 2 ;; esac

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
pkill -f "bin/(center|captain|performer|viewer)" 2>/dev/null
rm -f /tmp/s.fifo /tmp/s.fifo.* /tmp/s.rec

# ------------------------------------------------------------------------------------ Phase 3
if [ "$DEMO" = 6 ] || [ "$DEMO" = 7 ]; then
    # at IP: the SWARM_BIND for one program (Linux), or nothing (macOS)
    at() { if [ "$(uname)" = Linux ]; then echo "SWARM_BIND=$1"; fi; }
    if [ "$(uname)" = Linux ]; then ADDR=tcp:127.0.0.2:9000; else ADDR=tcp:127.0.0.1:9000; fi
    ctl() {
        echo "[demo] \$ swarmctl $*"
        env $(at 127.0.0.51) bin/swarmctl --center "$ADDR" "$@" 2>&1 | sed 's/^/[swarmctl] /'
    }
    beat_now() {                            # the center's beat, or -1 if it does not say
        local b
        b=$(env $(at 127.0.0.51) bin/swarmctl --center "$ADDR" status 2>/dev/null |
            sed -n 's/^OK beat=\([-0-9]*\).*/\1/p')    # not last_beat=
        echo "${b:--1}"
    }
    wait_beat() { while [ "$(beat_now)" -lt "$1" ]; do sleep 0.2; done; }

    if [ "$DEMO" = 6 ]; then
        SCORE=data/scores/short.score; CAPS=2; FOLLOWERS=4; DROP=""
    else
        SCORE=data/scores/show.score; CAPS=4; FOLLOWERS=46; DROP="SWARM_DROP=20"
    fi
    NPERF=$((CAPS * FOLLOWERS))
    echo "[demo] demo $DEMO: $SCORE, $CAPS captains + 1 standby, $NPERF performers + 1 spare ${DROP:+, $DROP}"
    start center env $(at 127.0.0.2) bin/center --listen tcp::9000 --score "$SCORE" \
          --captains "$CAPS" --followers "$FOLLOWERS" --record file:/tmp/s.rec --wait 30
    CENTER=$LAST
    sleep 0.5
    if [ "$WEB" = web ]; then
        start viewer env $(at 127.0.0.50) bin/viewer --from "$ADDR" --web tcp:127.0.0.1:8080
        sleep 0.3
        echo "[demo] open http://127.0.0.1:8080 in your browser"
        command -v open >/dev/null && open http://127.0.0.1:8080
    else
        start viewer env $(at 127.0.0.50) bin/viewer --from "$ADDR" --gui
    fi
    for i in $(seq 1 "$CAPS"); do
        start "captain$i" env $(at 127.0.0.$((10 + i))) $DROP bin/captain --center "$ADDR" --radio udp::0
    done
    sleep 0.3
    start standby env $(at 127.0.0.$((11 + CAPS))) $DROP bin/captain --center "$ADDR" --radio udp::0
    PERF=()                                 # the performers: quiet, there are many of them
    for i in $(seq 1 "$NPERF"); do
        env $(at 127.0.1.$i) $DROP bin/performer --center "$ADDR" 2>/dev/null &
        PIDS+=($!); PERF+=($!)
    done
    sleep 1                                 # every slot is taken: the next one is a spare
    start spare env $(at 127.0.1.$((NPERF + 1))) $DROP bin/performer --center "$ADDR"

    if [ "$DEMO" = 6 ]; then
        wait_beat 8
        echo "[demo] kill -9 a performer: its captain reports LOST after 3 s, the spare flies it"
        kill -9 "${PERF[0]}"
        wait_beat 24
        ctl kill 0
        echo "[demo] the standby takes zone 0; its orphaned performers are rehomed to it"
        wait_beat 40
        echo "[demo] Ctrl-C to the center (SIGINT): captains land their performers"
        kill -INT "$CENTER"
    else
        wait_beat 12
        ctl kill 0
    fi
    wait "$CENTER"
    sleep 2
    echo
    echo "[demo] the show is over. Recording: $(bin/viewer --from file:/tmp/s.rec --check 2>&1 | tail -1)"
    echo "[demo] programs still running: $(pgrep -f 'bin/(captain|performer)' | wc -l | tr -d ' ')"
    read -r -p "[demo] press Enter to close the window "
    cleanup
    exit 0
fi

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
