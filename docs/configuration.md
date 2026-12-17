# Configuration reference

Every directive this module adds, with its scope, arguments and default.  All
of them live in the `main` context (they are `NGX_MAIN_CONF|NGX_DIRECT_CONF`
unless noted), so they sit beside `events {}` and `http {}`, not inside them.

```nginx
media_srt_listen 127.0.0.1:9000;
media_srt_output live/news 127.0.0.1:9100 "#!::r=live/news,m=publish,s=out";

media_hls /var/lib/nginx/media/hls;
media_record /var/lib/nginx/media/record;
media_ingest_secret /var/lib/nginx/media/ingest.secret;

http {
    server {
        listen 8080;
        location /hls/ { alias /var/lib/nginx/media/hls/; }
        location = /media/api { deny all; }
        location ^~ /media/api/ { deny all; }
        location /ingest/ {
            access_log off; # request URI contains the HLS source key
            media_hls_ingest /var/lib/nginx/media/ingest;
        }
    }
    server {
        listen 127.0.0.1:8081;
        location /media/api/ {
            allow 127.0.0.1;
            deny all;
            media_api;
        }
    }
}
```

## Program model

### `media_stream_limit`, `media_source_limit`, `media_destination_limit`

Finite allocation budgets in the `main` context:

| Directive | Default | Admitted range |
|---|---:|---:|
| `media_stream_limit <count>;` | 256 | 0–256 |
| `media_source_limit <count>;` | 4096 | 0–4294967295 |
| `media_destination_limit <count>;` | 4096 | 0–4294967295 |

Zero refuses new objects; it does not mean unlimited. Counts are per worker
and cover all of that worker's streams, including removed objects still held
by a reader, publisher, write lease, connection or send. A deleted object
returns its slot only after its last holder releases it. Existing-object
replay does not allocate a second object or consume another slot.

API creation returns HTTP 503 when the local budget has no room. A desired
document preflights its distinct new objects before changing configuration;
deletions do not provide speculative credits for objects that may still be
retained. Transport-specific queue/session limits can refuse admission sooner.

These object counts are not a process memory, thread or FD limit. Use
`worker_connections`, `media_egress_workers` and the service/container budgets
in [`deployment.md`](deployment.md) for those separate resources.

### `media_owner_directory_limit <count>;`

Sets the number of owner records shared by all workers. The default is 4096;
the range is 1–4096. When all records are in use, a stream that needs a new
record cannot admit publishers until a record is released or becomes stale.
Changing the limit requires a full restart, not a reload.

### `media_hls <directory>;`

Writes segmented HLS output under `<directory>`, one directory per program.
Application and name components containing 1–255 bytes from `[A-Za-z0-9_-]`
remain literal. Other admitted identities use `~<UTF-8-byte-length>` followed
by lower-case hexadecimal path components encoding at most 120 original bytes
each. The two identities are encoded independently: `live/news.one` becomes
`live/~8/6e6577732e6f6e65`, while `live/news_one` remains `live/news_one`.
Serve the root with a normal `alias`/`root` location. Each resulting directory
holds `index.m3u8` and its segments, without aliasing another program or escaping
the root. API identities admit at most 256 UTF-8 bytes. The segmenter starts
on a keyframe; no directive
configures segment duration yet.  A segment's file is written under a temporary
name and renamed into place, the way the playlist is, so a viewer fetching a
listed segment or the segmenter notifying a destination never sees a partial
file.

### `media_transform_ffmpeg <path>;`

Configures the external profile executor.  The worker launches `<path>` with
`execv()` and a fixed, structured FFmpeg argument vector; it never passes the
value through a shell.  The worker owns the child process group, uses
nonblocking pipes, bounds the input journal at eight bursts and 8 MiB, and
restarts an exited child with 250 ms to 5 s exponential backoff.  The path
must be executable by the worker user.  The directive is optional and unset by
default.

### `media_transform_profile <width> <height> <video_bitrate> <audio_bitrate>;`

Sets the validated profile used when a stream requests `"media":"profile"`.
All four values are positive integers; width and height are capped at 8192,
video bitrate at 100,000,000 bits/s and audio bitrate at 10,000,000 bits/s.
The current adapter emits H.264/AAC MPEG-TS through the configured external
FFmpeg process.  A profile request is rejected by the API unless
`media_transform_ffmpeg` is configured.

### `media_record <file>;`

Records the post-selection, timeline-normalized program — what went to air — as
MPEG-TS parts, one recording per program.  `<file>` names the file; each
program's identity goes in as directories before its name, the way
`media_hls` lays out programs: `media_record /rec/program.ts` writes `live/news`
to `/rec/live/news/program.ts` and `live/sport` to
`/rec/live/sport/program.ts`, and a name that is not a plain
`[A-Za-z0-9_-]` component is spelled as `media_hls` spells it.  A bare file
name is relative to `.`; a value ending in `/` names no file and is refused
when the configuration is read (so are `media_record_raw` and
`media_record_iso` values ending in `/`).  The writer creates the directories.  The first part
is exactly that path; each later part inserts its number before the extension
(`program.ts` → `program-0002.ts`, `program` → `program-0002`).  A part is never
opened over an existing file.  A writer starts after the highest part already
in the directory — from an earlier run, or still held by the worker a reload is
replacing — so a reload or restart continues in a new part, loses nothing, and
part numbers follow time order even after the oldest parts were removed.  A
part that appears meanwhile moves the writer to the next number.  I/O runs on a
writer thread, never on the event loop, and reload closes the current part
cleanly.

### `media_record_raw <file>;`

Records the RAW tap: transport bytes exactly as they arrived, before demux and
before selection.  Useful when the question is "did the publisher send that".
The tap is upstream of any program, so it is one recording for every program
— per worker: every worker taps the transport it accepts, so each records to
`<dir>/worker-<index>/<file name>` (`media_record_raw /rec/raw.ts` writes
worker 0 to `/rec/worker-0/raw.ts`), with `media_record`'s part numbering.
The index is the nginx worker number, so a reload's new worker uses the same
directory and continues in a new part.

### `media_record_iso <source id> <file>;`

Records one named source, before the selector, with the same part numbering.
A source id names a source within its stream only, so the file is scoped per
program as `media_record` scopes it: `media_record_iso encoder-a /rec/iso.ts`
records `live/news`'s `encoder-a` to `/rec/live/news/iso.ts` and `live/sport`'s
to `/rec/live/sport/iso.ts`.  Give it a file name other than `media_record`'s
when both share a directory.  The same path for both is refused, compared as
text after folding `.` components and repeated or trailing `/` (`rec/x.ts`,
`./rec/x.ts` and `rec//./x.ts` are one path); `..` components, symbolic links,
and a relative path against an absolute one are not resolved.  This is the per-source tap; it is independent of which source is
currently on air.

## Selection and failover

### `media_failover_failure_timeout <time>;`

Default `1500ms`.  How long a source may stop producing before it is treated as
failed and the selector moves to the next eligible source.  A bare number is
milliseconds; `ms` and `s` suffixes are accepted.

### `media_failover_recovery_timeout <time>;`

Default `10000ms`.  How long a failed source must be producing again before it
is considered recovered.  Same units as above.

### `media_failover_switch_keyframe on|off;`

Default `on`.  When on, a switch takes effect at the incoming source's next
keyframe rather than immediately, so the program stays decodable across the
switch.

### `media_failover_switchback auto|manual|never;`

Default `auto`.  Whether a recovered higher-priority source takes the program
back (`auto`), waits for an operator (`manual`, see the control API), or never
returns (`never`).

## Egress scheduling

### `media_egress_workers srt|hls_push adaptive|<count>;`

Both sender pools default to adaptive concurrency.  This directive pins one
pool to a fixed active-thread count for repeatable workloads: SRT accepts 1–16
senders; `hls_push` accepts 1–4 uploaders.  `adaptive` restores the default
resource-aware scheduler.  The directive may be set once per engine in the
main context; RTMP egress remains on its owning event loop.

Fixed counts bypass adaptive scaling; set them only when the workload and
available CPU budget are understood.

## SRT

### `media_rtmp_listen <host:port>;` and `media_rtmp_app <name>;`

Accepts RTMP publishers (and RTMPS with `media_rtmp_ssl on`).  Over RTMP the
application is the field hardware encoders fix — nearly always `live`, which
is the default here — and the **stream name is the key**, exactly as the SRT
stream id is.  `media_rtmp_app` changes the accepted application when a
deployment needs a different one:

```nginx
media_rtmp_listen 0.0.0.0:1935;
media_rtmp_app live;            # the default
```

```sh
ffmpeg ... -f flv "rtmp://127.0.0.1:1935/live/CW3AB274M5NCZQX4896JH86PR7"
```

The app is compared, the name is looked up: one string comparison and one hash
lookup, no parsing.  A publisher whose app is not the configured one is
refused with both names in the log; a name that matches no key is refused with
the fingerprint it presented.

### `media_srt_listen <host:port>;`

Accepts SRT publishers.  The directive may be given once per worker, and
**worker i binds the i-th entry**, so a publisher that connects to entry i is
accepted by worker i and its receive path is the worker that carries it:

```nginx
worker_processes 4;

media_srt_listen 127.0.0.1:9000;   # worker 0
media_srt_listen 127.0.0.1:9001;   # worker 1
media_srt_listen 127.0.0.1:9002;   # worker 2
media_srt_listen 127.0.0.1:9003;   # worker 3
```

Order is the worker order: entry i is what worker i binds, so the list is
written in worker order.  libsrt exposes no `SO_REUSEPORT` of its own, so one
endpoint per worker is what replaces it — with a single entry the worker that
bound it receives every publisher, which makes worker 0 the whole ingest path
and routing the rule rather than the exception.  A publisher is still routed
over the internal transport to the worker that owns its program (goal doc 22)
whenever that is a different worker; that path is unchanged.
`media_srt_listen_shared`, below, is the other way: one endpoint for every
worker, at the cost of the constraint described there.

* **One entry** is the single-listener shape: worker 0 binds it, and every
  other worker owns programs without accepting publishers.
* **Fewer entries than workers** keeps that: the remaining workers do not
  listen, and still own the programs their hash selects.
* **More entries than workers** is a configuration error naming both counts.
  A worker binds one endpoint, so the extras would never accept anything, and
  a configuration that says otherwise is one an operator would read wrongly:
  `worker_processes 1` with two endpoints is an error, not two endpoints on
  one worker.

The same endpoint twice is refused as well: two workers cannot bind one
address, and without the check that surfaces later as a startup failure about
an address in use.

Every endpoint accepts with the listener's one passphrase (see
`media_srt_crypto`), and `media_srt_listen_bond` applies to all of them: the
same second leg address published on each endpoint's own port, so a bonded
listener per worker obeys the same address rules as a single one.

### A publisher attaches with a key

The stream id **is** the key: an opaque string, provisioned per source and
issued by the API, with nothing for this layer to parse.  One port serves
every program, so the key is what says which source a publisher is:

```sh
# create the program, then a source; the response carries the key once
curl -X POST -H 'Content-Type: application/json' \
  -d '{"application":"live","name":"news"}' \
  http://127.0.0.1:8081/media/api/v1/streams
curl -X POST -H 'Content-Type: application/json' \
  -d '{"id":"enc1","type":"srt","priority":100}' \
  http://127.0.0.1:8081/media/api/v1/streams/live/news/sources
# {"id":"enc1","key":"CW3AB274M5NCZQX4896JH86PR7","key_print":"dcc2de7b5788",...}

ffmpeg ... -f mpegts "srt://127.0.0.1:9000?streamid=CW3AB274M5NCZQX4896JH86PR7"
```

The key is derived, not stored:

```
key = base32(HMAC-SHA256(secret, source_id ‖ nonce))[0:26]
```

so an operator can be given it whenever the encoder is actually being
configured — `GET .../sources/{id}/key`, days after the source was created and
by someone else — while the graph holds only the nonce and the hash.  A dump
of the graph, of the shared directory or of a core file carries nothing that
can publish; the one thing to protect is the deployment secret.

```nginx
media_ingest_secret /var/lib/nginx-media/ingest.secret;
```

The core generates a 32-byte secret with mode 0600 on first start if it is not
there; a supplied file must contain at least 32 bytes of unpredictable data,
and the first 32 bytes are used.  Every worker inherits the secret before
forking. Without the directive, generated keys cannot be issued or read and
key rotation cannot derive a replacement. An operator-supplied key does not
use the deployment secret.

Replacing a shorter secret changes API-issued keys, so reconfigure or rotate
those publishers.

`POST .../sources/{id}/rotate` issues a new nonce, so the old key dies at
once and the new one is derivable forever after.  Every later read of a source
shows `key_print` — the first six bytes of the hash — and the log names the
fingerprint a refused publisher presented, never the key.  Two sources on one
program are two keys, two priorities and two independent health states; the
selector decides which is on air.

The API-issued key is the entire SRT stream id.  The module hashes the exact
bytes presented; it does not parse a `#!::` envelope or extract its `s=`
field.  Present the key verbatim as `streamid=<key>`; wrapping it in a
structured stream id produces different bytes and is refused.

### `media_srt_listen_shared <host:port>;`

The other way to give ingest a port: **one endpoint that every worker binds**,
instead of one endpoint per worker.

```nginx
worker_processes 4;

media_srt_listen_shared 127.0.0.1:9000;
```

Each worker creates its own UDP socket, sets `SO_REUSEPORT` on it, binds it to
that address and hands it to libsrt with `srt_bind_acquire()`.  The kernel then
spreads incoming publishers across those sockets by 4-tuple — source address
and port, destination address and port — and each publisher's session stays on
the worker it landed on for its whole life: a session is never split across
workers.  The publisher is routed to its program's owner from there, exactly as
in the per-worker mode, so the owner of a program is still `hash % workers` and
still reported by the graph as `owner`; what changes is that the encoder does
not have to be pointed at a particular entry.

It is a directive of its own rather than an option on `media_srt_listen`,
because the mode belongs to the whole listener set: `media_srt_listen` means
"worker i binds entry i", and a flag on one entry could not say what that entry
means beside a shared port.  So the two are refused together, and so is
`media_srt_listen_bond`: the legs of a bonded caller have different source
addresses by construction, which is the point of bonding, and a shared port
hashes each leg on exactly that, so the legs scatter across workers.  libsrt
builds the receiving side of a bond in process state (`CUDT::uglobal()`'s
group registry), so workers that each hold one leg cannot join them into one
bond and would serve the caller's bond as several independent publishers.  That
is a correctness failure rather than a degradation, so it is a configuration
error, and a deployment that bonds keeps one endpoint per worker.  The shared
listener therefore does not enable group acceptance at all: a bonded caller
pointed at it is refused at the handshake, visibly, instead of being split.

**Read "One shared SRT port" in docs/operations.md before choosing this.**  The
mode has one hard constraint: the set of processes bound to the port must not
change while publishers are connected.  A reload changes it — the new
generation's workers bind before the old generation's exit — and the kernel
re-hashes the flows still running onto workers that have no session state for
them, so **a reload ends every live publisher's session** (measured; the
per-worker mode ends them too, when the replaced worker exits).  A worker
respawning after a crash is enough to do it as well, which the per-worker mode
is not subject to.  The instance says so in its error log once per
configuration read, before any worker starts.

What the shared bind can fail with, and what it does about it.  The socket is
this module's own, so every failure is reported where the operator will read
it and none of them is silent.  If the platform has no `SO_REUSEPORT`, the
kernel refuses it, the UDP socket cannot be created, the address cannot be
bound, or libsrt will not take the descriptor, the worker logs

```
media: srt listener 127.0.0.1:9000 is not available yet (the shared listener
could not bind 127.0.0.1:9000: Address already in use (the port is held by
something without SO_REUSEPORT)); retrying until the port is free
```

with the reason it was actually given — `this platform has no SO_REUSEPORT,
which the shared listener is built on`, `SO_REUSEPORT was refused on the
shared listener socket`, `could not create the UDP socket a shared listener
needs`, or the library's own words — and keeps retrying at 100 ms until the
worker exits, saying so again every five seconds.  The instance itself stays
up: ingest runs in a thread of its own, so the master, the control API and
every destination start normally, and what is missing is ingest on that one
endpoint.  The case that resolves itself is a port held by something that does
not share it — a foreign process, or the generation a reload is replacing when
this directive was just added — and then every worker takes the port as soon
as the holder exits, logging `srt listener bound <address> after N
attempt(s): the port was released`.  On a platform without `SO_REUSEPORT`,
that first line is the cue to use `media_srt_listen` and give every worker its
own endpoint instead.


### `media_srt_output <application/stream> <host:port> [streamid];`

Pushes that program to an SRT destination as a caller.  Each worker keeps 16
stable logical egress shards and runs one active sender per shard in use, up
to the CPUs the worker is granted; the output table holds up to 1000
destinations per worker.  Each destination has a bounded queue of 256 units /
8 MiB, while each logical shard's feed queue is bounded at 64 units / 8 MiB.
Queue overrun drops bursts and resynchronizes at the next keyframe; a slow
destination does not stall the program.  The optional stream id is announced
to the destination.

Use `relay.example.net:9100` for a hostname or `[2001:db8::1]:9100` for
an IPv6 literal. This applies to destinations, not listener addresses.

### `media_srt_crypto <passphrase> [ctr|gcm] [0|16|24|32] [on|off];`

Enables SRT encryption.  The passphrase must be 10..79 characters (the library's
requirement, enforced at configuration time rather than at handshake time).
The mode defaults to `ctr`, the key length defaults to `32` bytes (AES-256),
and enforcement defaults to `on`, which rejects peers whose secret does not
match. Set `0` explicitly to use the library's key length. This directive sets
the listener's passphrase and the default for every destination.

AES-GCM requires a library built with the AEAD API preview.  Haivision/srt as
packaged by most distributions is not, so `gcm` is refused at startup with that
reason in the log instead of silently falling back to AES-CTR.  A `gcm`
listener accepts only callers that request AES-GCM (`SRTO_CRYPTOMODE=2`); a
caller left on auto negotiates AES-CTR and is rejected.  ffmpeg cannot request
it; `srt-live-transmit` from an AEAD build can, with `cryptomode=2` in the URI
(`srt://host:port?passphrase=...&pbkeylen=32&cryptomode=2&streamid=<key>`).
Each session on an encrypted listener logs its cipher at `notice`, as
`srt session=<n> cryptomode=2` (2 is AES-GCM, 1 AES-CTR, 0 not encrypted,
which enforcement `off` allows, -1 a library that cannot say).

### `media_srt_crypto_stream <application/stream> <passphrase> [...];`

Same arguments, scoped to one program's destinations.  Resolution is
destination → stream → global; startup logs which scope each destination
resolved to (`media: srt destination 127.0.0.1:9100 crypto=stream`) and never
the passphrase itself.

There is deliberately no per-source form on the ingest side.  The passphrase is
a connection parameter and a stream id only becomes readable after the
handshake completes, so a listener carries exactly one passphrase; per-publisher
secrets would require one listener per publisher.

### `media_srt_backend srt|udp;`

Selects the transport implementation at runtime, when the build carries both.
`srt` is the SRT library — Haivision/srt or robotweax/srt, whichever the build
linked; the module cannot tell them apart because they share one C API, which
is the point.  `udp` is the conformance test double (plain UDP, none of SRT's
reliability or encryption features) and is not built into a production
configuration; selecting it there is a configuration error naming the build
that would provide it.

## RTMP

### `media_rtmp_listen <host:port>;`

Accepts RTMP publishers (handshake, AMF0 command channel, FLV tags) and serves
RTMP play requests on the program's owner worker. On another worker, playback
returns `NetStream.Play.StreamNotFound` without routing the session.

Every worker opens the listener on the same address with `SO_REUSEPORT`, so the
kernel hashes each arriving connection onto one of them rather than funnelling
all of RTMP through one worker; a publisher that lands on a worker which does
not own its program is routed to the owner over the inter-worker transport
(goal doc 22).  A build whose `configure` found no `SO_REUSEPORT` cannot share
the port, so the listener stays on worker 0 and worker 0 routes every publisher.
The session table is per worker in either case, so the ceiling on how many
publishers one instance carries is that number times the worker count.

`SO_REUSEPORT` shares the port with *any* process that has asked for the same
thing, not only with this instance's other workers: two nginx instances
configured on the same address and port will both bind and split the incoming
publishers between them instead of the second one failing to start.  That is
the same tradeoff `listen ... reuseport` makes for nginx's own listeners, and
the answer is the same - give each instance its own address or port.


### `media_rtmp_ssl on|off;`

### `media_rtmp_ssl_certificate <file>;`

### `media_rtmp_ssl_certificate_key <file>;`

RTMPS: the same RTMP protocol inside TLS, on the listener's own socket.  Both
files are needed; the TLS context is created when the second of the pair is
configured.

```nginx
media_rtmp_ssl on;
media_rtmp_ssl_certificate /etc/nginx/media/cert.pem;
media_rtmp_ssl_certificate_key /etc/nginx/media/key.pem;
```

The handshake is nginx's own, not a hand-rolled one: `ngx_ssl_create_connection`
installs `ngx_ssl_handshake_handler`, which *continues* a handshake — so the
module starts it with `ngx_ssl_handshake()` and sets `c->ssl->handler`, the
callback nginx calls when it finishes.  Two things have to be put right at that
point, and getting either wrong produces a hang rather than an error: the read
and write handlers must be restored (the SSL call replaced them, so later
events would otherwise dispatch into the handshake handler and read nothing),
and the read path must be run directly, because the peer's RTMP handshake is
already in the SSL buffer and the socket will not signal again.

`make rtmps` covers it with a self-signed certificate generated by the test:
rtmps publish, the program reaching HLS, rtmps playback, and a plain RTMP
publisher refused by an RTMPS listener.

## HTTP control API

### `media_api;`

Location-level (`NGX_HTTP_LOC_CONF`, no arguments).  Enables the control API on
that location; see `api.md` for the endpoints. The control API has no
built-in authentication: serve it on loopback, behind an authenticated proxy,
or on a Unix socket. `security.md` section 3 is the deployment guidance.

### `media_hls_ingest <directory>;`

Location-level (`NGX_HTTP_LOC_CONF`). Turns that location into a keyed HLS
push endpoint. An encoder `PUT`s or `POST`s each MPEG-TS segment and then the
media playlist that names it, and may `DELETE` segments that have left its
playlist. The first path segment is the key returned when creating an
`hls_push` source; the remaining safe relative path is written under that
source's configured `path`. That source directory must be beneath
`<directory>`. Unknown keys, non-`hls_push` keys, and paths containing
traversal, URI encoding, or query strings are rejected. New objects are
answered `201`, replaced ones `204`, deletes `200` (`404` when absent), and
container types this build cannot carry (fMP4/CMAF, DASH) `415`. What an
encoder must send, with an ffmpeg example, is in `hls-push-interop.md`.

Because the key is a bearer credential in the URL, use HTTPS and prevent
access logs and upstream proxies from recording the request path. Default
nginx access logs include the URI; disable them for this location or use a
custom log format that excludes the request URI.

```nginx
location /ingest/ {
    access_log off;
    media_hls_ingest /var/lib/nginx/media/ingest;
}
```

The endpoint routes each upload to exactly one `hls_push` source. Create that
source through the control API with a `path` directory beneath the configured
ingest root, then use its returned key as the first URL segment. The source
reads segments in the order the media playlist there gives (by media sequence
number) and, with no playlist, in the order of the number at the end of their
names - as a number, so `index10.ts` follows `index9.ts`. This inbound
`hls_push` source is separate from the outbound `hls_push` destination
described below.

The body is written to a file by nginx's own machinery rather than read into
memory, and the handler then renames it into place, so a reader either sees a
whole segment or none of it, never a partial one.

What an uploaded segment may carry is the HLS input profile: **MPEG-TS with
H.264 or H.265 video and/or AAC audio**.  The demux reads the PMT, tracks those
three stream types and counts the ones it does not know.  A container that
carries only the others produces no tracks and no frames, so the source never
goes on air; the reader says so once, naming the source and the stream types it
accepts, rather than leaving an operator to guess.  A container that carries one
of them and something else is read: the tracks this build can write are carried
and the rest are ignored.  Because that is a rename,
`client_body_temp_path` has to be on the same filesystem as the ingest
directory — the same requirement any nginx upload-to-final-location setup has.

## Runtime sources and destinations

A program's sources and destinations are not declared in configuration.  They
are runtime objects created and addressed through the control API, which is
what lets a source be added while the program is live and removed without a
reload; `api.md` has the routes and the JSON.  Three of them are worth naming
here because they read or write files.

A **`file` source** reads an MPEG-TS file, opening it when the source is
created.  It is paced by the runtime tick: one bounded chunk per tick, never a
sleep, so a large file cannot stall a worker.

```json
{"id":"slate","type":"file","priority":10,"path":"/srv/slate.ts"}
```

A **`hls_pull` source** fetches a playlist and its segments over HTTP or HTTPS,
demuxes them and publishes frames through the same source gate as a publisher,
so selection and compatibility need to know nothing about where the bytes came
from.  Relative playlist entries resolve against the playlist's own directory.
Absolute segment entries are fetched only when they name the same scheme, host
and port as the configured playlist URL; a compromised playlist cannot redirect
the reader to another host, port or scheme.  An optional `ca_file` supplies a
trust anchor for an origin whose certificate is not in the system store, and
when the playlist has nothing new the reader waits for the origin rather than
spinning.

Each fetch has a ten-second total monotonic budget, including DNS, address
fallback, TCP/TLS setup and complete response decoding. Removal/worker shutdown
cancels the active operation rather than waiting for an idle socket timeout.
Invalid/conflicting framing, premature EOF and body-cap exhaustion fail the
fetch; a partial playlist or segment is never accepted as complete.


```json
{"id":"upstream","type":"hls_pull",
 "path":"https://origin.example/live/news/index.m3u8"}
```

A **`hls_push` destination** uploads segmenter notifications for sealed HLS
segments and playlists; it does not scan the output directory.  Its `path` must
match the program's output directory exactly, using the collision-free identity
encoding described under `media_hls`; a literal unsafe name is not that path.
The segmenter opens each file after atomic rename and queues that inode snapshot,
which remains readable if HLS retention unlinks or replaces its path.  The
notifier opens only regular files and does not follow a symlink at the sealed
path.

Each upload operation has a ten-second total DNS/connect/TLS/transfer/response
budget. The segment-duration retry window is separate: a completed first
operation is not rejected merely because it took longer than one segment.
Removal and worker shutdown cancel an in-flight operation promptly.


Each destination has one upload in flight and a 64-file queue; overflow drops
the oldest queued file and is counted.  A shared four-thread-ceiling pool starts
with one active sender and adapts concurrency under the worker's shared CPU
budget.  Uploads are bounded: five seconds to connect and ten without progress
on the wire.  The local HLS origin remains available independently of this
push path.  An endpoint that carries a credential is redacted before it reaches
a log or an API read.

```json
{"id":"cdn","type":"hls_push",
 "host":"https://origin.example/live/news/",
 "path":"/var/lib/nginx/media/hls/live/news",
 "profile":"youtube_live"}
```

### Profile and HLS push settings

`profile` is a named set of platform rules layered on the generic HLS
publisher, not a special path through the media core: `youtube_live` requires
an `https` endpoint, a segment duration between 1000 and 4000 ms and at most
five outstanding segments in the playlist, sends `POST`, and does not `DELETE`
expired segments.  It fills the defaults when a field is unset.  A
configuration the platform would reject is refused with
`{"error":"profile_violation",...}` rather than clamped, because silently
changing an operator's number is worse than telling them it is wrong.

Every `hls_push` destination, with a profile or without, takes
`segment_duration_ms`, `playlist_window`, `method` (`PUT` or `POST`) and
`delete_expired` (`true` or `false`); without a profile the limits are
1000–30000 ms and 1–32 segments, and a violation is `invalid_hls_push`.  The
settings drive the output: the stream's segmenter follows its strictest HLS
push destination, and each destination is sent a playlist rewritten to its own
window.  The segmentation defaults - a 2 s target, cut at the first keyframe
from 2 s and forced at 4 s, and a window of 5 - already meet YouTube's ingest
contract.  The full contract is in `hls-push-interop.md`.

## Build-time configuration

### `MEDIA_SRT_BACKEND=srt|udp|both` (default `srt`)

Chooses which implementations of the module's transport contract are compiled
in.  `both` is what `make srt-qualify` builds so the qualification suite can run
one scenario against each.  This is not an `#ifdef` in C: the ops tables are
weak symbols, so whichever implementation is linked resolves the default and an
absent one produces a configuration error naming the build that would provide
it.

### Selecting the SRT library

Haivision/srt and robotweax/srt expose the same C API, so switching is a link
choice with no code change:

The link choice does not change the module's caller-facing transport contract,
but it does change runtime ownership, group capability and scaling limits.  See
`architecture.md` for the call boundary and both runtime topologies, and
`operations.md` for measured threads, buffers, shared-port behavior and
process-scope limitations.

```sh
PKG_CONFIG_PATH=/opt/robotweax/lib/pkgconfig make nginx
SRT_DIR=/opt/robotweax make nginx          # if it ships no .pc file
SRT_DIR=/opt/robotweax MEDIA_SRT_PKG=robotweax-srt make nginx
```

robotweax/srt 0.2.5 installs its metadata as `robotweax-srt.pc` (and a
static C++ archive) rather than `srt.pc`, so on a host that also has libsrt
installed the first two forms silently link libsrt.  `MEDIA_SRT_PKG` names
the pkg-config package to use; for `robotweax-srt` the build links its
private dependencies and the C++ runtime as a static archive needs.  The
selection is part of the build's configure stamp, so switching it
reconfigures.  A binary built this way carries the library statically, so
`ldd` does not show it; the capacity harness identifies it by the library's
own symbols.

Destinations use the library's multiplexer differently per library.  With
libsrt, every destination of one SRT egress lane binds the lane's local
endpoint, so a worker has at most 16 output `SndQ`/`RcvQ` thread pairs
whatever its fanout; robotweax/srt runs a fixed scheduler pool either way.
Measured side by side on one host in `capacity-results.md`.

Startup logs which library answered, which is how a deployment knows what it
linked: `library=libsrt 1.5.6` for the packaged Haivision build, `libsrt
1.5.7` for robotweax 0.2.4 (the number is the SRT API target, not the
implementation's own release).

**Qualified**: robotweax 0.2.4 built with `ENABLE_AEAD_API_PREVIEW=ON` and its
libsrt pkg-config compatibility passes `make srt-ingest-nginx` and
`make srt-qualify` unchanged, including a publisher linked against Haivision
talking to a robotweax listener across the wire.  Nothing in this module knows
which of the two it is running on.

The libraries choose different key lengths when left to their own defaults.
Set `pbkeylen=32` on the peer to match nginx-media's default. For an older peer
that requires a different key length, configure the same length on both sides.

```nginx
media_srt_crypto "correct-horse-battery" ctr 32 on;
```
```sh
ffmpeg ... "srt://host:port?mode=caller&passphrase=correct-horse-battery&pbkeylen=32"
```

Use `gcm` in place of `ctr` for AES-256-GCM when both peers support it and the
peer requests GCM explicitly. The
key length alone does not select GCM. SRT passphrase encryption does not use
TLS or ML-KEM.
