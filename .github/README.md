# Drone Swarm Choreographer

**A drone light show run by cooperating processes in C. They talk only through named pipes,
lock-free shared memory and a recording file. The drones never collide and never fly too fast,
even when captains crash, freeze or leave.**

![184 drones forming a rainbow heart in the SDL2 viewer](../docs/heart.png)

*`show.score`: 4 captains × 46 drones in the SDL2 viewer. The center's audit at the end of the show:
`RESULT beats=56 drones=184 collisions=0 speed_violations=0`.*

A **center** keeps the beat. Every beat it tells each **captain** to fly. A captain moves its drones
one safe step toward their keyframes and reports back. The center checks every move, builds a
frame, and publishes it to shared memory, a recording and any number of live **viewers**. An
operator steers the show with **swarmctl**: pause, tempo, kill a captain, stop. No program starts
another one. Each is started on its own and finds the others only through the center's address.

| Sunrise (`dawn`) | Sea (`waves`) | Finale (`mosaic`) |
|---|---|---|
| ![drones rising in rows](../docs/sunrise.png) | ![drones rolling as sine waves](../docs/waves.png) | ![drones forming a smiling face](../docs/smile.png) |

## Highlights

- **One channel API, three transports.** The same seven functions (`chan_open`, `chan_listen`,
  `chan_accept`, `chan_send`, `chan_recv`, `chan_addr`, `chan_close`) cover all three. The
  address prefix picks the transport:
  | Scheme | Used for | How |
  |---|---|---|
  | `fifo:` | two-way connections (captains, viewers, operators) | one public control FIFO, plus a private FIFO pair per connection. The `CONNECT` request is shorter than `PIPE_BUF`, so it is written atomically. |
  | `shm:` | the live stage | a seqlock with two slots and version numbers. The writer never waits. A slow reader skips frames but never gets a torn one, and FNV-1a checksums prove it. |
  | `file:` | the recording | length-prefixed frames, replayed and audited afterwards |
- **No deadlock by construction.** No thread ever holds two locks, and nobody sends while holding
  the shared-state lock. A frozen peer can delay one thread, never the whole center.
- **Failure handling.**
  - A **watchdog** declares a captain dead after 1 s of silence. Its drones hover `LOST` and a
    standby captain takes the zone over.
  - Captains send heartbeats from their own thread, so they stay alive while busy.
  - `SIGINT`/`SIGTERM` reach a dedicated `sigwait` thread, and every program ignores `SIGPIPE`.
- **A planner behind a bounded queue.** Two worker threads serve plan requests from a ring of 4.
  When the ring is full, the captain is told `BUSY` and asks again later.
- **Safe flying.** Captains never trust a plan: every target is clamped into the zone.
  - A drone moves at most 2 cells per beat, onto a free cell.
  - A captain makes up to 3 passes per beat, so a whole formation moves together.
  - A drone blocked by a wall of other drones slides along it to the nearest gap.
- **Fair zones.** Zone borders split the picture's pixels evenly, because a drone may never leave
  its zone. Spare drones park at the bottom of their zone with their lights off.
- **Live SDL2 viewer.** A reader thread keeps the newest frame in a mailbox while the main
  thread draws at ~60 fps. Hover over a drone to see its ID, zone and slot.

## Build & run

Linux or macOS, with a C11 compiler and pthreads. SDL2 is optional and enables the graphical
viewer.

```sh
sudo apt install libsdl2-dev        # or: brew install sdl2
make
```

The quickest way to see a show is one command per demo:

```sh
./demo.sh 2      # the full show: 4 captains x 46 drones, two live windows
./demo.sh 5      # our own show: sunrise, sea, then a smiling face
```

| Demo | What it shows |
|---|---|
| `./demo.sh 1` | a short show: center, 2 captains, a live window |
| `./demo.sh 2` | the rainbow heart, watched through `shm:` and through the center's `fifo:` |
| `./demo.sh 3` | failure handling: a captain is killed mid-show and a standby takes over |
| `./demo.sh 4` | the operator: `status`, `pause`, `resume`, `tempo 240`, then Ctrl-C |
| `./demo.sh 5` | our own score and picture |

You can also start each program by hand, each in its own terminal:

```sh
bin/center  --listen fifo:/tmp/s.fifo --score data/scores/show.score --captains 4 --followers 46 \
            --bus shm:live --record file:/tmp/s.rec
bin/viewer  --from shm:live                   # or --from fifo:/tmp/s.fifo, or --check
bin/captain --center fifo:/tmp/s.fifo         # start 4 of these
bin/swarmctl --center fifo:/tmp/s.fifo tempo 240
```

## Tests

```sh
make test2                    # the channel API, scheme by scheme: 50/50
bash tests/check.sh phase2    # whole shows from the outside: 70/70
```

`tests/check.sh` runs six scenarios: a basic show, operator commands, `STOP`, `SIGINT`, a crashed
captain and a standby takeover. It audits each recording for collisions, speed violations, torn
frames and leftover IPC objects.

## Layout

```text
chan/       the channel API: chan.c (fifo:), shm_bus.c (shm:), file_chan.c (file:)
center/     beat clock and audit (beat.c), captain sessions and watchdog (captains.c),
            planner and work queue (planner.c), viewers (viewers.c), operators (operator.c)
captain/    flies one zone; heartbeat thread
viewer/     --check / --text / SDL2 window (gui.c)
swarmctl/   one operator command, one answer
common/     score and PGM image readers, frame checksum
data/       scores and pictures (smile.score and smile64x36.pgm are ours)
```

More detail: [DESIGN.md](../DESIGN.md) covers the threads, locks and their order, and what each
message does. [REPORT.md](../REPORT.md) covers the FIFO handshake, the shared-memory
synchronization and a race we found and fixed.

## Status

- **Phase 2 is complete**: pipes, shared memory and the recording, on one machine.
- **Phase 3 is next**: `tcp:` and `udp:` transports, so every program can run on its own machine,
  and a `performer` process per drone talking to its captain over a UDP "radio". The channel API
  stays the same; only the addresses change.

## Context

Built for BIL 322 System Programming at Istanbul Medeniyet University, on a course-provided
skeleton. The skeleton supplied the protocol, the headers, the tests and the course's own
[README](../README.md). AI assistance is disclosed in [REPORT.md](../REPORT.md).
