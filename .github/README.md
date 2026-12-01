# Drone Swarm Choreographer — across the network

**A drone light show run by ~190 cooperating C processes over TCP and UDP. Every drone is a
process of its own that talks to its captain over a lossy UDP "radio". The drones never collide
and never fly too fast, even with 20% packet loss and captains and drones being killed mid-show.**

![the live show in the web viewer: 184 drones forming a rainbow heart, with the control panel](../docs/web-viewer.jpg)

*The full show in the browser: 4 captains + a standby, 184 performer processes + a spare. The
side panel steers the center (pause, tempo, crash a captain, stop) and starts new shows.*

A **center** keeps the beat and audits every move. A **captain** flies one zone: on every beat it
computes one safe step per drone and promises it (`GOTO`) to that drone's **performer** process.
The performer confirms the move by asking for the next beat (`NEXT`), and only then is the move
real. Viewers watch live, operators steer, and nothing ever starts anything else: each program is
started on its own and finds the others only through the center's address.

```text
captains, performers, viewers, swarmctl  ──── TCP ────►  center
captains  ◄──────────── UDP radio ───────────►  performers
center    ──── live frames (shm:, file:, WATCH over TCP) ────►  viewers
```

This is phase 3 of the project. Phase 2 (the same show on one machine, over named pipes and
shared memory) is in [drone-swarm-choreographer](https://github.com/bursal0/drone-swarm-choreographer),
and still works here unchanged.

## Highlights

- **One channel API, five transports.** The seven functions of `include/chan.h` never changed;
  the address prefix picks the transport:
  | Scheme | Used for | How |
  |---|---|---|
  | `tcp:` | center ↔ everyone, across machines | non-blocking `connect` with a timeout, `SO_REUSEADDR`, `TCP_NODELAY`, `SWARM_BIND` |
  | `udp:` | captain ↔ performers (the radio) | ≤512-byte datagrams; a server answers the sender of the last datagram (the reply rule); `SWARM_DROP` for loss |
  | `fifo:` | the same as `tcp:`, on one machine | a control FIFO + a FIFO pair per connection |
  | `shm:` | the live stage | a seqlock: the writer never waits, a reader never gets a torn frame |
  | `file:` | the recording | length-prefixed frames, audited afterwards |

  TCP and FIFOs are both byte streams behind a file descriptor, so one line-framing code serves
  both. The Phase 2 center, captain, viewer and `swarmctl` ran over TCP **without a single
  change**: only a new address.
- **Reliable over an unreliable radio.** A performer always asks and retries every 50 ms. A move
  is only a promise until it is confirmed, and until then the drone holds **both** its old and its
  new cell. So lost, late or duplicated datagrams can never make two drones meet, and every
  reported position is one that really happened.
- **Failures are routine.**
  - A performer that goes silent for 3 s is reported `LOST`, and a spare takes its slot.
  - A captain that dies is replaced by a standby, and its orphaned performers are rehomed to it.
  - With no standby, the zone freezes and its performers land.
  - `SIGINT`/`SIGTERM` land every drone and leave no process, socket, FIFO or shared memory behind.
- **No deadlock by construction.** No thread ever holds two locks, and nobody sends while holding
  shared state. Each connection has its own thread, so a slow or silent peer only ever stalls
  itself.
- **A web viewer** (`viewer --web`), built on the same channel API (HTTP is lines over TCP):
  - live frames via Server-Sent Events, drawn on a canvas;
  - hover a drone for its ID, click to follow it;
  - a control panel that steers the center like `swarmctl` does;
  - a read-only JSON API (`/api/frame`, `/api/drone/ID`).
  Commands need `POST` + an `X-Swarm` header, so no other web page can stop the show (CORS).

## Build & run

Linux or macOS, a C11 compiler, pthreads. SDL2 is optional (the desktop viewer).

```sh
make
python3 tools/showrunner.py      # starts a show and opens http://127.0.0.1:8080
```

In the page, **New show** starts the heart, the smile or a short show, with or without 20% radio
loss. `tools/showrunner.py` is a demo helper outside the swarm (the swarm's own programs never
start each other).

Or with one command per demo:

| Demo | What it shows |
|---|---|
| `./demo.sh 6` (or `6 web`) | short failure demo: a performer killed (a spare takes over), a captain killed (the standby takes over, orphans are rehomed), then Ctrl-C |
| `./demo.sh 7` (or `7 web`) | the full show: 184 performers, 20% UDP loss, a captain killed, the mosaic finishes |
| `./demo.sh 1` … `5` | the Phase 2 demos over FIFOs and shared memory |

By hand, each in its own terminal (on Linux, `SWARM_BIND=127.0.x.y` gives each program an
address of its own, as if each ran on its own machine):

```sh
bin/center    --listen tcp::9000 --score data/scores/show.score --captains 4 --followers 46
bin/captain   --center tcp:127.0.0.1:9000 --radio udp::0          # 4 of these (+1 standby)
bin/performer --center tcp:127.0.0.1:9000                         # 184 of these (+ spares)
bin/viewer    --from tcp:127.0.0.1:9000 --web tcp:127.0.0.1:8080  # or --gui
bin/swarmctl  --center tcp:127.0.0.1:9000 kill 0
```

## Tests

```sh
make test                     # the channel API, all five schemes: 87/87
bash tests/check.sh phase3    # networked shows: 95/95
bash tests/check.sh phase2    # the one-machine shows: 70/70
```

The Phase 3 scenarios cover a basic show with every program on its own address, 20% UDP loss, a
performer killed with a spare waiting, a captain killed with a standby, and a captain killed
without one. Every recording is audited for collisions and speed violations.

## Layout

```text
chan/        the channel API: chan.c (fifo:, tcp: and udp: framing), net.c (sockets),
             shm_bus.c (shm:), file_chan.c (file:)
center/      beat clock and audit, captain sessions and watchdog, planner and work queue,
             performers (JOIN / ORPHANED / LOST), viewers (WATCH), operators (OPERATE)
captain/     one zone; heartbeat thread; radio thread (NEXT → GOTO / WAIT / LAND)
performer/   one drone: join, fly, become an orphan, land
viewer/      --check / --text / SDL2 window (gui.c) / web page (web.c, web.html)
swarmctl/    one operator command, one answer
tools/       showrunner.py: starts shows for the web page's "New show" button
```

More detail: [DESIGN.md](../DESIGN.md) covers the processes, threads, locks and every message.
[REPORT.md](../REPORT.md) covers how TCP reuses the channel abstraction, how retries and
confirmations work over UDP, what happens after each failure, and the bugs we found.

## Context

Built for BIL 322 System Programming at Istanbul Medeniyet University, on a course-provided
skeleton. The skeleton supplied the protocol, the headers, the tests and the course's own
[README](../README.md). AI assistance is disclosed in [REPORT.md](../REPORT.md).
