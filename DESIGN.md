# DESIGN — Phase 2

## Processes

Every program is started on its own; they find each other only through the center's address.

| Process | Count | Role |
|---|---|---|
| `bin/center` | 1 | zones, planner, beat clock, audit, frames, failures, operators |
| `bin/captain` | 1 per zone, + standbys | flies one zone; its drones are an array inside it (Phase 2) |
| `bin/viewer` | any | reads frames from `shm:`/`file:` (binary) or the center's `fifo:` (`WATCH`, text) |
| `bin/swarmctl` | per command | one `OPERATE` command, one answer line |

## Threads

**center**
- **main** loads the score and image, opens everything, starts the other threads, then runs the
  **beat loop** (`run_show`, `beat.c`). At the end it shuts everything down and prints `RESULT`.
- **signal thread**: `SIGINT`/`SIGTERM` are blocked in every thread (the mask is set before any
  thread exists), and this thread takes them with `sigwait`. It sets `show.stop`.
- **accept thread**: calls `chan_accept` with a 200 ms timeout. Each connection gets its own
  detached **connection thread**. That thread reads the first line and becomes a captain session,
  a `WATCH` session, or an `OPERATE` session (`show.threads` counts them).
- **2 planner workers** serve `PLAN_REQ` from a bounded queue of 4. When the queue is full, the
  center answers `BUSY` (`planner.c`).
- The **watchdog** is in every captain session: the session wakes every 200 ms and calls the
  captain dead after `CAPTAIN_DEAD_MS` of silence.

**captain**: **main** reads lines, asks for plans and flies the drones. The **heartbeat thread**
sends `HEARTBEAT` every 200 ms, whatever main is doing.
**viewer (GUI)**: a **reader thread** keeps the newest frame in a mailbox. **main** handles the
SDL window and draws at about 60 fps.

## Zones

The stage is cut into vertical strips, one per captain. A drone never leaves its zone, so the
borders are put where the image's pixels are shared out evenly (the heart: 45 per zone for 46
drones), not at equal widths. A drone left without a pixel in the mosaic turns its light
off (color 0) and parks at the bottom of its zone.

A captain moves its drones one after another, in up to 3 passes per beat (a drone blocked by one
that moves later gets another try), always within `MAX_SPEED` of where it started the beat. A
drone that cannot get closer slides sideways along the wall in its way, toward the nearer gap.

## IPC objects

| Object | Created by | Removed by |
|---|---|---|
| control FIFO `PATH` | center (`chan_listen`) | center (`chan_close`) |
| a FIFO pair per connection: `PATH.<pid>_<n>.c2s` / `.s2c` | client (`chan_open`) | its owner on close |
| shared memory `/NAME`: 2 frame slots + version numbers | center (`--bus`) | center on close (`shm_unlink`) |
| recording `file:PATH` | center (`--record`) | stays (it is the output) |

## Shared data and locks

| Lock | Protects | Held by |
|---|---|---|
| `show.lock` + cond `show.changed` | the LIVE part of `Show`: zones' captains, drones, the captain list, `beat`, `paused`, `tempo`, `stop`, `closing`, this beat's `expected`/`acked`/`pending`/`got`, the counters, `threads` | every center thread, briefly |
| `Captain.send_lock` (one per captain) | sends to that captain, and its `chan` pointer while it is closed | anyone sending to it |
| `q_lock` + cond `q_nonempty` | the planner's ring buffer | sessions (put), workers (take) |
| `watch_lock` + cond `watch_new` | the viewers' mailbox (newest frame + sequence number) | beat thread (put), WATCH threads (take) |
| captain: `send_lock`, `stop_lock` | the channel to the center; the stop flag | main, heartbeat |
| viewer: `mail_lock` | the newest frame | reader, main |

The SETUP part of `Show` (options, score, image, zone rectangles, channels) is written before any
thread starts and is only read after that, so it needs no lock.

**Lock order: no thread ever holds two locks at once.** Every lock is a leaf. Each operation
copies what it needs under one lock, releases it, and only then takes the next lock or sends.
The main rule: **never send while holding `show.lock`**. A frozen peer can block a send for up to
250 ms, and holding `show.lock` during that time would stop the whole center. A wait cycle needs a
thread holding one lock while waiting for another, so deadlock cannot happen. Captains are never
freed during the show, so a `Captain *` taken under the lock stays valid after the lock is released.

## What each message does

| Message | Effect |
|---|---|
| `HELLO` | Add the captain to the list. Before the show: the first free zone (`ASSIGN`, `PLACE`, `THEME`). Otherwise: standby. |
| `PLAN_REQ` | Queue the request (a worker answers `PLAN` + keyframes), or answer `BUSY` at once. |
| `POS` / `ACK` | Kept in `pending` only for the expected captain and the current beat. They are applied all together on `ACK`, and the beat thread is woken. |
| `HEARTBEAT` / any line | Update `last_heard`. |
| connection closed / 1 s silence | The captain is dead: its drones become `LOST`, and the oldest standby gets the zone. They show `LOST` until the new captain's first `POS` is applied. |
| `WATCH` | Send text frames from the mailbox until the `finished` frame. |
| `OPERATE` | `PAUSE`/`RESUME`/`TEMPO`/`STOP` set a field and broadcast. `KILL` sends `CRASH`. `STATUS` reads the state. |
