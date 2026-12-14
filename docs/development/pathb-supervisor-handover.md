# Path B: the supervisor's view and the port hand-over

The sender is a resident process. It owns the access-unit socket for the life of a
boot and takes the cluster's UDP source port only when told to. Two files carry the
conversation with the supervisor; both are in `/dev/shm`.

## Why the sender publishes state at all

The cluster must be handed back on the event "the phone's stream ended", not on an
idle timer. That event is the EOF the sender sees when the shim closes the
access-unit socket, and nobody outside the process can observe it with the same
precision:

- `/proc/<pid>/fd` plus `/proc/net/unix` race the reader — an accepted unix socket
  that has been read to EOF still sits in the fd table until it is closed;
- the stderr line is emitted after the pacer drain and can be caught half-written.

So the state is published to a file instead.

## The state line

One line, rewritten in place:

    conn=<0|1> ready=<0|1> bound=<port|0> au=<n> out=<n> ms=<n> seq=<n>

    conn   1 while the shim is attached to the access-unit socket
    ready  1 once the start gate opened (params + IDR in hand) -- decodable
    bound  the UDP source port held, 0 while nothing is owned
    au     access units received from the shim (monotone, this process)
    out    access units emitted to the group (monotone, this process)
    ms     monotonic milliseconds at the moment of writing
    seq    write counter, so a reader can tell a rewrite from a stale file

Counters rather than a flag, for a reason measured on the car: on wireless CarPlay
the phone's TCP connection to the head unit **stays established** after the phone
leaves, so "the socket is open" is not "a session exists". What a session is, is
pictures arriving — that is `au`.

The line still starts with `conn=`, so the older switch-back guard that matches
`conn=1` keeps working unchanged.

Cost: one open, write and close per publication, at most every 200 ms, never per
frame. Transitions publish immediately. Not one byte reaches the wire.

### Publication must be atomic

The file used to be truncated in place and then written. A reader that looked inside
that window saw an **empty file**, and an empty file reads as "no connection,
nothing bound" — a state the supervisor acts on. Measured result: a 3.5 s blink of
the car's map mid-session. The line is written to a sibling and `rename`d into
place, which is atomic within a filesystem: a reader sees either the previous line
or the new one, never a blank. The supervisor additionally verifies any "port gone"
claim against the kernel, so the cause is fixed and the decision is hardened.

### Publish on every tick, bound or not

`au` was once published only from the path taken while the port was **not** owned.
While the sender owned the port the file froze, so the supervisor saw no access unit
for its whole grace period, handed the cluster back, and the unbind published the
accumulated jump, so it took the cluster again. Measured flap on the glass: takeover
1.1-1.8 s, active 2.0 s, release 2.0-2.6 s, repeat — with `au` jumping about 170 per
cycle. The publisher is called every poll iteration; it has its own 200 ms gate, so
this is at most five writes a second.

## The control channel

    <path>        one line, default /dev/shm/pathb_sender.ctl
    "bind <port>" take the cluster's UDP source port
    "unbind"      release it

Read at most every 100 ms, and acted on only when the text **changes**, so a stale
file cannot re-bind twice. The port travels with the command, so a supervisor that
discovers a new `multi-screen-server` port never has to restart the sender.

### Why binding is late

Path B used to bind the source port once at process start, which forced the
lifecycle into "park `multi-screen-server`, spawn a sender, it binds, kill it on
disconnect and hand back". A resident supervisor cannot work that way — it would
respawn the sender for every session, and on wireless CarPlay there is no session
edge to key on in the first place. The sender therefore lives for the life of the
boot, stays attached to the access-unit socket, and takes the port only when told,
which is also the exact moment the port becomes free.

A bind starts from a clean queue and a fresh IDR, and an unbind does not leave a
half-emitted frame behind. Both re-arm the start gate and re-emit PSI first, so a
receiver re-acquires without a restart.

`--monitor` is the mode the supervisor uses: own the access-unit socket now, take
the port later. Without it the sender binds at startup, which is the older
behaviour kept for `play`, the bench and `pathb_ctl`.

### Binding failures are loud

The receiver only accepts video from the port `multi-screen-server` uses, so the
bind **is** the takeover. There is deliberately no `SO_REUSEADDR` here: if
`multi-screen-server` still holds the port, the sender must fail loudly rather than
silently share it and produce a contested group. The failure prints `SPORT_BUSY`
and the process exits 3.

`--sport auto` is refused with a pointer to `pathb/msport.py`, which reads
`/proc/<pid>/fd` and `/proc/net/udp6` in read-only fashion and prints the port. The
sender will not guess.

## What the supervisor does with it

`src/control/pathb_daemon.sh` treats a `conn` 1->0 transition as the disconnect
event and 0->1 as "reconnected, cancel the grace". It does not act on `bound=0`
alone: it checks the kernel before believing the port is gone. Its own state line
and decision table are documented in that script.
