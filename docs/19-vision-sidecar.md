# The vision sidecar: encoding images in a process of its own

The vision encoder runs beside the engine, not inside it. One program, `b70-visiond`, owns the vision
weights and the socket; `b70-serve` keeps none of the first and reaches the second over one Unix
socket. This document is the process model, the protocol between the two, and what each failure looks
like from the other side.

## Why a second process

Three things follow from the separation, none of them available in-process:

- **The text process never holds vision weights.** The loader skips `model.visual.*` exactly as it
  does with no vision at all; the sidecar reads them from the snapshot itself. A model's memory plan
  therefore does not grow by the tower's size, and the tower's size can change without touching the
  planner.
- **The sidecar can sit on a different card.** Level Zero enumerates devices per process, so
  `b70-visiond --device N` picks a card in its own view of the machine, independently of the text
  process's device and of its `ZE_AFFINITY_MASK`. A launcher that starts both decides each process's
  cards (and must not hand the text process's `ZE_AFFINITY_MASK` to the sidecar: the mask filters
  what the driver enumerates, so a leaked mask renumbers the sidecar's view too). The handshake
  carries the sidecar's device name, index and memory so the text process can log both placements
  side by side, and so a vision-on memory bar can read the card the *sidecar* is on.
- **A crash is a refused request, not a dead server.** If the sidecar dies, text-only serving is
  untouched - it never consults the sidecar - and image requests fail with the sidecar's absence
  named, until it is back.

## Running it

```
b70-serve <model> --vision-sidecar on                       # the server starts and owns the daemon
b70-visiond --socket /run/iais/vision.sock [--device N] [--fake]
b70-serve <model> --vision-sidecar /run/iais/vision.sock    # or connect to a daemon someone else started
```

`--vision-sidecar on` runs the `b70-visiond` beside the `b70-serve` binary on a socket of the
server's own (`/tmp/b70-visiond-<pid>.sock`), before the model loads, so a daemon that cannot seat
names itself in seconds; the greeting line names the card the daemon holds and the encoder behind
it. The daemon is the server's child: it takes the server's stdout/stderr and dies with it (SIGTERM,
waited for, its socket file removed). A `--vision-sidecar PATH` daemon is nobody's child: `b70-serve`
greets it or refuses to start naming the socket, and leaves it running when the server stops -
restarting it is the launcher's job. `--vision-device N` passes the daemon its `--device`.

The child never inherits `ZE_AFFINITY_MASK`: the driver filters the card enumeration per process, so
an inherited mask would silently decide which card the daemon calls device 0, and `--device` could no
longer seat the sidecar on a card of its own. Every other environment the child keeps as is.
`vision_spawn_test` pins both halves: what the spawned child's environment must not contain, and
that a real spawned daemon reports a real card in the greeting.

`--device` counts the cards in the daemon's own process (default 0); an index past the visible count
is refused at startup, naming the count: `--device 5: GPU index 5 out of range (1 visible)`.
`--fake` keeps Level Zero out entirely - the handshake and encodes are answered without a card, which
is how the protocol is tested on machines that have none. The daemon prints one startup line naming
the socket, the encoder behind it and the card it holds.

Two daemons on one socket path is an operator error: the second to bind takes the clients that
connect from then on. A socket file left by a dead daemon is replaced at bind.

## The protocol

One blocking `AF_UNIX` `SOCK_STREAM` per client; the daemon serves clients one at a time, the way
`b70-serve` runs its own request loop - the tower encodes one image at a time anyway, so a queue
between two images would only move the wait. The text process matches that: `SidecarClient` holds a
lock over each round trip, so the server's concurrent HTTP threads share the one connection and
wait for the card here rather than in front of it. Every frame is a 16-byte header (magic `BV1`, kind,
flags, sequence, payload length - all little-endian) and a payload. Control payloads are JSON; body
payloads are raw bytes. A payload past 1 GiB is refused by the receiver before it allocates: bf16
feature rows for a 1080p image are about 10 MB, three orders below the cap.

| kind | direction | payload |
|---|---|---|
| `kHelloReq` | client -> | `{protocol}` |
| `kHelloRes` | <- daemon | `{protocol, device: {index, name, vram_bytes}, encoder: {name, hidden, merge, max_tokens}}` |
| `kEncodeReq` | client -> | `{min_pixels, max_pixels}`; the image bytes follow in a `kBodyReq` frame of the same sequence |
| `kBodyReq` | client -> | the encoded image (JPEG, PNG - whatever the decoder accepts) |
| `kEncodeRes` | <- daemon | `{digest, grid_t, grid_h, grid_w, tokens, hidden, cache_hit}`, or `{error}` naming why this image was refused |
| `kBodyRes` | <- daemon | bf16 feature rows `[tokens][hidden]`, little-endian |
| `kPing` / `kPong` | both ways | empty; liveness, answered with the request's sequence |
| `kBye` | client -> | hang up; the daemon keeps listening |

The handshake's `protocol` is 1 and each end refuses the other's number if it differs - the daemon
answers such a greeting with `{error}` alone and serves nothing on that connection - so a version
mismatch fails at the greeting, before a pixel travels. `hidden` and `merge` are what the text process needs to lay a prompt around an image: a
`grid_t x grid_h x grid_w` patch grid yields `grid_t*grid_h*grid_w / merge^2` feature rows of
`hidden` bf16 columns. The `digest` is the sha256 of the bytes the daemon received: its own
feature-cache key, and the value the text process keys its prefix cache on, so a chat history that
resends an image replays instead of re-encodes it.

A refusal (`{error}`) is per-image and keeps the connection; a protocol fault - bad magic, a
truncated frame, a kind out of range - drops only that connection, and the daemon says so on its
log and keeps serving.

## What is here today

The daemon answers with a deterministic stand-in encoder: a fixed grid (1x4x4, four rows after the
2x2 merge, 64 bf16 columns), values drawn from a digest-seeded bit stream, an LRU cache of eight
results. Same bytes, same features, every time - which is what lets `vision_sidecar_test` pin the
whole round trip byte for byte on a machine with no card and no weights. The device-side vision
tower - the 27-block ViT and its patch merger over `model.visual.*` - takes the stand-in's place
behind the same `Encoder` interface and the same socket; nothing in the framing, the daemon or the
client changes when it does.

The server side has landed up to the socket, not past it: `--vision-sidecar` starts, greets and owns
the daemon exactly as above, but nothing in the request path has crossed it yet - an image request is
refused with the same words as a server that has no sidecar at all, until the tower's feature rows
reach the prompt walk. Text serving is identical with or without the flag (the startup line is all
that changes), which is what the serving regression measures.

## Failure semantics

| event | text process | sidecar |
|---|---|---|
| sidecar not up at startup | `--vision-sidecar on`: it is started and greeted here; a PATH is greeted or refused - starting that daemon first is the launcher's | - |
| sidecar dies mid-run | text requests are untouched; image requests fail, naming the loss, until `reconnect()` succeeds | a new daemon replaces its socket file and answers |
| image refused (undecodable, past the pixel bounds, later: past `max_tokens`) | the request fails with the daemon's own words | the connection and the cache stay intact |
| protocol fault on one connection | that client reconnects | logged, dropped; other clients unaffected |

Testing the two-card placement (text on one card, sidecar on another) needs two cards; the handshake,
the out-of-range refusal and the per-process device view are all covered on one card, and
`vision_sidecar_test --fake` covers the rest with no card at all.
