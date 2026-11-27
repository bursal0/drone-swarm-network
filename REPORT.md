# REPORT — Phase 2

![the show's mosaic: 184 drones forming the rainbow heart](docs/heart.png)

*`show.score`, 4 captains × 46 drones, in the SDL2 viewer: `RESULT beats=56 drones=184
collisions=0 speed_violations=0`.*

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

## 4. How Phase 3 reuses the channel API

Every program talks only through the seven functions of `include/chan.h`. The scheme in the
address picks the transport (`fifo:`, `shm:`, `file:`). `chan.c` dispatches to the right backend,
and the backends live in their own files (`shm_bus.c`, `file_chan.c`). Phase 3 adds a `tcp:`
backend (`listen`/`accept`/`connect`, the same line framing and timeouts) and a `udp:` backend for
the radio. The center, captains, viewers and `swarmctl` do not change: they get a `tcp:` address
on the command line instead of a `fifo:` one. Each drone becomes a `performer` process. The
captain's move checks stay the same; a move is reported only after the performer confirms it.

## Results

`make test2`: 50/50. `tests/check.sh phase2`: 70/70 (p2_basic, p2_operator, p2_stop, p2_sigint,
p2_crash, p2_standby): no collisions, no speed violations, no torn frames, nothing left behind.

## Our own show

`data/scores/smile.score` with `data/images/smile64x36.pgm` (drawn by us): a red-to-yellow sunrise,
a rolling blue sea, then a smiling face (172 pixels; the 12 spare drones park at the bottom with
their lights off). `./demo.sh 5` runs it.

![our own show: a smiling face](docs/smile.png)

## AI assistance (disclosure)

AI tools were used, with the allowance in the handout. The first version of the FIFO and
shared-memory channels (`chan/chan.c`, `chan/shm_bus.c`) was written with ChatGPT. The rest of
the project was written step by step with Claude (Anthropic): the `file:` channel, the center,
captain, viewer and `swarmctl`, and these documents. Every step was explained to me and tested
before going on. I read and tested the code myself and can explain how each part works.
