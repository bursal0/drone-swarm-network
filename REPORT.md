# REPORT — Phases 2 and 3

![the show's mosaic: 184 drones forming the rainbow heart](docs/heart.png)

*`show.score`, 4 captains × 46 drones, in the SDL2 viewer: `RESULT beats=56 drones=184
collisions=0 speed_violations=0`.*

# Phase 2: pipes, shared memory and a recording

## 1. The FIFO connection setup

A FIFO carries bytes in one direction and does not separate its readers. So a single FIFO cannot
give each client a private, two-way connection. We use one **public control FIFO** and a
**private pair per connection**:

1. `chan_listen("fifo:PATH")` creates the control FIFO `PATH` and opens it `O_RDWR`: the center is then a writer of its
   own FIFO, so it never reads end-of-file between two clients.
2. `chan_open` (client) picks a unique id, `<pid>_<counter>`. It creates `PATH.<id>.c2s` and
   `PATH.<id>.s2c`, opens its read end, and writes `CONNECT <id>\n` to the control FIFO. That
   line is shorter than `PIPE_BUF`, so the write is atomic: requests from many clients at once
   never get mixed.
3. `chan_accept` reads one `CONNECT` line, checks the id (only letters, digits and `_`, so it cannot escape
   into another path), and opens the pair. When a client's own open of `c2s` succeeds, it knows
   the server is there. All opens are `O_NONBLOCK`, and `ENXIO` ("no reader yet") is retried until
   a deadline, so neither side can hang forever on a peer that never shows up.
4. Messages are lines. `chan_recv` buffers the bytes and returns one line at a time with
   `poll()` timeouts. A line longer than `MAX_LINE` is dropped as `CHAN_TOOBIG`.
5. The creator of each FIFO unlinks it in `chan_close`, so nothing is left in `/tmp`.
6. A send waits at most 250 ms for a peer that reads nothing. A message longer than `PIPE_BUF`
   (a plan, a frame for a viewer) may go out in pieces: once part of it is written, the rest gets
   1 s more, because half a line would glue the next message onto it. If even that fails, the
   peer is frozen or gone, and the channel takes no more sends.

Writing to a FIFO whose reader is gone raises `SIGPIPE`. `chan.c` blocks it around the write,
which is enough on Linux. On macOS the signal can reach another thread, so every program also
ignores `SIGPIPE`. The write then fails with `EPIPE`, which becomes `CHAN_CLOSED`.

## 2. Shared-memory synchronization

The bus is one writer (the center) and up to any number of readers. The rule is that **the writer
never waits for a reader**. So there is no lock, and no semaphore a dead reader could keep forever.
Instead it works like a *seqlock*:

- The object holds `published` (the newest version number), a `closed` flag, and **two slots**.
  Each slot has a `version`, a length, and the frame stored as atomic 32-bit words.
- **Writer:** version `v = published + 1` goes into slot `v % 2`. It sets that slot's
  `version = 0` ("being written"), stores the words, sets `version = v`, then sets
  `published = v`. Readers of the newest frame use the *other* slot, so they are never disturbed.
- **Reader:** reads `published`, then the slot's `version`, then copies the words into a private
  snapshot, then reads `version` again. If the version is the same both times, the copy is whole.
  If not, the writer came back to this slot meanwhile, and the reader simply tries again with the
  newer frame. A slow reader skips frames but never gets a torn one. On top of that, every `Frame`
  carries its FNV-1a checksum, and the viewers count `torn` frames (always 0 in our runs).
- **End:** `closed` is read *before* `published`, so the final frame is always seen before
  `CHAN_CLOSED`. `shm_unlink` removes only the name: readers that already mapped it can still
  read the last frame.

## 3. A race we fixed: hanging up on a captain before it heard `SHUTDOWN`

**Symptom.** In early tests, a captain sometimes reported "center hung up" instead of exiting on
`SHUTDOWN`. The show was also not always over cleanly for every captain.

**Cause.** At the end, `main` set `show.stop` and broadcast. Every captain session was looping
"until `stop`", so it woke within 200 ms, closed its connection and ended. Meanwhile `main` was
sending `SHUTDOWN` to the same captains. The race went either way: if the session thread closed
first, `SHUTDOWN` went to a closed channel. The bug only appeared sometimes, depending on
scheduling.

**Fix.** We split "the show is over" from "hang up now" with a second flag, `show.closing`:

1. `stop` ends the beat loop and the accept thread. Captain sessions **keep reading**.
2. `main` sends `SHUTDOWN` to every captain, then waits up to 1.5 s for them to hang up by
   themselves (`show.threads` falls to 0; `pthread_cond_timedwait` on `show.changed`).
3. Only then does `main` set `closing`. Sessions still open (a frozen captain) end within 200 ms.
   `main` waits once more, then closes the channels and frees the captains.

`captain_gone` also does not count a captain that leaves after `stop` as dead. Since then, every
captain exits by itself with status 0 in all scenarios.

A second race came from the same place: `KILL` and the watchdog can declare a captain dead while
another thread holds a pointer to it. We never free a `Captain` before every connection thread
has ended. A closed captain only gets `chan = NULL`, set under its `send_lock`, and every send
checks for that. So a late send finds a closed channel, not freed memory.

## Results (Phase 2)

`make test2`: 50/50. `tests/check.sh phase2`: 70/70 (p2_basic, p2_operator, p2_stop, p2_sigint,
p2_crash, p2_standby): no collisions, no speed violations, no torn frames, nothing left behind.

# Phase 3: TCP, UDP and performers

![the full Phase 3 show: 184 performers, 20% UDP loss, a captain killed](docs/network-heart.png)

*`show.score` over the network: 4 radio captains + 1 standby, 184 performers + 1 spare, every
datagram lost with 20% probability, captain 0 killed at beat 12: `RESULT beats=56 drones=184
collisions=0 speed_violations=0 dead=1 takeovers=1 joined=184 rehomed=46`.*

## 4. How TCP reuses the Phase 2 channel abstraction

The programs talk only through the seven functions of `include/chan.h`, and the address prefix picks
the backend. A TCP connection, like a FIFO pair, is a **byte stream behind a file descriptor**: it
has no message boundaries, and a `read` may return half a line or three lines. So the line code of
Phase 2 is reused as it is. `chan_recv` buffers bytes and returns one line per `\n`. `chan_send`
writes until done, with a 250 ms limit and `SIGPIPE` turned into `CHAN_CLOSED`. The only new code
(`chan/net.c`) makes the sockets:

- **server:** `getaddrinfo` → `socket` → `SO_REUSEADDR` (a restarted center must not wait out
  `TIME_WAIT`) → `bind` → `listen(SOMAXCONN)` (184 performers knock at once). `chan_accept` is
  `poll` + `accept` with the timeout.
- **client:** a non-blocking `connect`, then `poll` for writability and `SO_ERROR`. So a dead host
  costs at most 3 s, and a closed port fails at once with `ECONNREFUSED`.
- every socket: non-blocking (we wait with `poll`, as for FIFOs), and `TCP_NODELAY` (Nagle's
  algorithm would hold a small `BEAT` or `ACK` back by up to ~40 ms).
- `SWARM_BIND`: `bind` to that address before `connect` / `listen`. On one Linux machine every
  `127.x.x.x` is local, so each program looks like a machine of its own.

So the center, captain, viewer and `swarmctl` needed **no change** to run across machines. With
only a `tcp:` address instead of `fifo:`, the unchanged Phase 2 show ran over TCP with
`collisions=0`.

## 5. UDP: retries and confirmations

`udp:` keeps whole datagrams of up to 512 bytes. A server (the captain's radio) has one socket for
everybody. `recvfrom` tells who sent each datagram, and `chan_send` answers that sender (**the
reply rule**). A client "connects" its UDP socket: nothing is sent, but its one address is fixed,
and when nobody listens there the kernel's *port unreachable* comes back as `ECONNREFUSED`, i.e.
`CHAN_CLOSED`. `SWARM_DROP=PCT` drops that share of sends; `chan_send` still returns 0, because on a
real network the sender never knows.

UDP may lose, duplicate or reorder datagrams. Reliability therefore comes from the protocol:

1. **The performer always asks; the captain only answers.** A performer sends `NEXT f b` and asks
   again every 50 ms until it gets an answer. A lost question or a lost answer only costs one retry.
2. **A move is a promise until it is confirmed.** On `BEAT b` the captain computes a safe step and
   keeps it as a pending `GOTO f b x y c`. The performer that gets it moves and asks `NEXT f b+1`
   at once, and that question is the confirmation. Only then does the captain update the drone's
   cell and report it to the center as `POS`. Until then the drone **holds both cells**: no other
   drone may enter its old cell or its new one. So whether a `GOTO` or a confirmation is lost,
   delayed or duplicated, no two drones can ever be in one cell, and every reported move is one
   that really happened. A step is computed only from a confirmed cell, so the speed rule holds.
3. **Duplicates and stale answers are ignored**: a `GOTO` for a beat before the one asked for, or
   for another slot, changes nothing. A second `NEXT f b+1` finds no promise left and gets `WAIT`.

With 20% loss in both directions about one round trip in three fails, and the next one, 50 ms
later, usually succeeds. A 250 ms beat leaves room for several tries.

## 6. After a performer or a captain fails

- **Performer killed:** it stops asking. A captain with a promised move for that slot and no `NEXT`
  for 3 s reports `LOST f`. The center frees the slot and shows the drone `LOST`, and a spare
  waiting in its `JOIN` thread is woken. The spare gets `ADOPT f` sent to the captain **first**
  and then its own `REHOME`, so the captain already expects it. It flies the drone from its last
  confirmed cell.
- **Captain killed, standby waiting:** the center sees the TCP connection close (or 1 s of silence)
  and gives the zone to the standby (`ASSIGN` + `PLACE` with the last cells). Each performer gets no
  answer for 1.5 s (or `ECONNREFUSED`), becomes an orphan, and says `ORPHANED f zone beat`. The
  center sends it to the standby (`ADOPT` + `REHOME`). A performer that died together with its
  captain never comes back, so after 3 s the center frees its slot for a spare.
- **Captain killed, no standby:** the zone stays frozen and its orphans get `LAND`.
- **`SIGINT`/`SIGTERM` to the center:** the last frame says finished, captains get `SHUTDOWN` and
  answer every `NEXT` with `LAND` for half a second, spares get `LAND -1`, and everybody exits.

## 7. Bugs we found and fixed in Phase 3

- **Ctrl-C ignored when the center was started from a script.** A background job inherits `SIGINT`
  as ignored, and an ignored signal is discarded, so the center's `sigwait` never saw it. The
  center now resets `SIGINT`/`SIGTERM` to their default before blocking them.
- **A slot lost forever.** A performer killed shortly before its captain never sent `ORPHANED`, so
  its slot stayed taken and the spare was never used. Slots of a taken-over zone are now kept only
  `PERFORMER_LOST_MS` for their orphans.
- **The ADOPT/REHOME race.** If the performer's first `NEXT` reached the captain before `ADOPT`,
  the captain would answer `LAND`. The center sends `ADOPT` first. A captain answers `WAIT` (not
  `LAND`) on a slot nobody owns yet, and a performer ignores `LAND` for 1 s after a `REHOME`.

## Results (Phase 3)

`make test`: 87/87 (all five schemes). `tests/check.sh phase3`: 95/95 (p3_basic, p3_lossy,
p3_spare, p3_rescue, p3_land). `tests/check.sh phase2`: still 70/70. Both demos run with
`./demo.sh 6` (short failure demo) and `./demo.sh 7` (full show, 20% loss, a captain killed). No
program, socket, FIFO or shared memory object is left afterwards.

## Extension: a web viewer and a read-only drone API

`viewer --from ADDR --web tcp:127.0.0.1:8080` serves the live show to a web browser. It is built
on the same channel API: HTTP is lines over TCP, so `chan_listen`, `chan_accept` and `chan_recv`
of lines read the request, and `chan_send` writes the answer. The page receives every frame as
one JSON event (Server-Sent Events, `/events`) and draws it on a canvas. Hovering over a drone
shows its ID, zone and slot and highlights its zone; clicking follows its path; `T` turns trails
on, `Z` marks the zones. The same server answers read-only queries: `/api/frame` (the newest frame
as JSON) and `/api/drone/ID` (one drone: zone, slot, cell, color, state). A reader thread keeps
the newest frame in a mailbox, and each browser has its own thread, so a slow browser never
slows the viewer, let alone the center.

The page can also **steer** the show: pause/resume, a tempo slider, "crash captain N" per zone,
and stop. For each command the web viewer acts like `swarmctl`: it opens its own `OPERATE`
connection to the center, sends one line and returns the answer. The center stays the only place
where the show is run, and keeps working without any browser. A command must be a `POST` with the
header `X-Swarm: 1`. A page on another site cannot add that header without first asking permission
(a CORS preflight), which this server never grants, so no other web page can stop the show. A side
panel shows the center's status (live captains, standbys), a table of each zone (flying, dark,
lost), the stream's frame rate and freshness, and an event log built from the differences between
frames and status answers (drones lost and back, captain deaths and takeovers, pause, tempo).

**New shows from the page.** No swarm program may start another one, so the viewer cannot launch
a show. `tools/showrunner.py` is a separate demo helper, like `demo.sh`: a small HTTP server on
127.0.0.1:8081 that starts the center, captains (plus a standby) and performers (plus a spare)
on request, and stops a running show cleanly with `SIGTERM` to the center. The page's "New show"
button (heart, smile or short, with or without 20% radio loss) asks this helper. The web viewer
outlives each show: when a show ends it reopens the same address and follows the next center,
and the page resets itself.

## Our own show

`data/scores/smile.score` with `data/images/smile64x36.pgm` (drawn by us): a red-to-yellow sunrise,
a rolling blue sea, then a smiling face (172 pixels; the 12 spare drones park at the bottom with
their lights off). `./demo.sh 5` runs it.

![our own show: a smiling face](docs/smile.png)

## AI assistance (disclosure)

AI tools were used, with the allowance in the handout. The project was written in a hybrid way,
together with AI assistants (ChatGPT, and Claude by Anthropic). The assistants drafted code and
explained it step by step. I directed the work, reviewed and tested every part, and then rewrote
parts of the code myself from scratch. So the code of both phases is the result of this joint
work, with one exception: **the graphical viewers were written by the AI alone**. These are the
SDL2 window (`viewer/gui.c`), the web viewer (`viewer/web.c`, `viewer/web.html`) and its launcher
(`tools/showrunner.py`). The documents were written jointly as well. I can explain how each part of
the system works.
