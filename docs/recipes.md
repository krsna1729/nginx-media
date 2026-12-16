# Deployment recipes

Copy-paste configurations for common production shapes. Each recipe assumes
the published container image and a writable volume at `/var/lib/nginx/media`
mounted from a named volume:

```sh
docker volume create media
IMAGE=ghcr.io/krsna1729/nginx-media:latest
```

The control API is bound to loopback inside the container. Provision objects
through `docker exec ... curl` or an SSH tunnel; never expose port 8081
publicly. Replace `live/news` and source IDs as needed. Keys returned by the
API are bearer credentials for publishing: keep them out of logs and out of
shell history where possible.

## 1. SRT failover origin with HLS playback and CDN push

Two SRT encoders publish the same program. The higher-priority source is on
air; if it stops producing, the selector fails over to the standby encoder,
then returns when the primary recovers. Viewers read HLS from the origin and
a CDN push destination uploads every sealed playlist and segment.

`origin.conf`:

```nginx
user www-data;
include /etc/nginx/conf.d/workers.conf;

error_log /var/log/nginx/error.log info;
pid /usr/local/nginx/logs/nginx.pid;

events {
    worker_connections 4096;
}

media_egress_workers srt 1;
media_egress_workers hls_push 1;

media_hls /var/lib/nginx/media/hls;

# Publisher endpoint (UDP). Add one media_srt_listen per worker in worker
# order only when you need per-worker ingest placement; one entry is the
# simple deployment.
media_srt_listen 0.0.0.0:9000;

media_failover_failure_timeout 1500;
media_failover_recovery_timeout 10000;
media_failover_switch_keyframe on;
media_failover_switchback auto;

http {
    access_log off;

    server {
        listen 127.0.0.1:8081 reuseport;
        location /media/api/ {
            allow 127.0.0.1;
            deny all;
            media_api;
        }
        location / { deny all; }
    }

    server {
        listen 8080 reuseport;
        location = /media/api { deny all; }
        location ^~ /media/api/ { deny all; }
        location /hls/ { alias /var/lib/nginx/media/hls/; }
    }
}
```

Start it:

```sh
docker run -d --name media -p 8080:8080 -p 9000:9000/udp \
  -v "$PWD/origin.conf:/etc/nginx/nginx.conf:ro" \
  -v media:/var/lib/nginx/media \
  "$IMAGE"
```

Create the program, two SRT sources, and the CDN push destination:

```sh
API=http://127.0.0.1:8081/media/api/v1
post() { docker exec media curl -fsS -X POST -H 'Content-Type: application/json' -d "$2" "$API$1"; }

post /streams '{"application":"live","name":"news"}'

PRIMARY_KEY=$(post /streams/live/news/sources \
  '{"id":"encoder-a","type":"srt","priority":100}' |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["key"])')
STANDBY_KEY=$(post /streams/live/news/sources \
  '{"id":"encoder-b","type":"srt","priority":50}' |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["key"])')

# The destination path must match the program's media_hls output directory.
post /streams/live/news/destinations \
  '{"id":"cdn","type":"hls_push",
    "host":"https://cdn.example.net/live/news/",
    "path":"/var/lib/nginx/media/hls/live/news",
    "method":"PUT","segment_duration_ms":2000,
    "playlist_window":5}'
```

Publish two test streams, then stop one to exercise failover:

```sh
publisher() {
  ffmpeg -re -f lavfi -i "testsrc2=size=1280x720:rate=25" \
    -f lavfi -i "sine=frequency=440:sample_rate=48000" -ac 2 \
    -c:v libx264 -preset ultrafast -g 50 -pix_fmt yuv420p \
    -c:a aac -b:a 128k -f mpegts \
    "srt://127.0.0.1:9000?streamid=$1"
}
publisher "$PRIMARY_KEY" &
publisher "$STANDBY_KEY" &
```

Check `GET $API/streams/live/news` for the selected source and inspect the
origin playlist at `http://127.0.0.1:8080/hls/live/news/index.m3u8`. To force
a switch without stopping the primary:

```sh
docker exec media curl -fsS -X POST "$API/streams/live/news/switch?source=encoder-b"
docker exec media curl -fsS -X POST "$API/streams/live/news/switchback"
```

Use `media_failover_switchback never` when a recovered primary must wait for
an operator, or `manual` when the switchback endpoint is the only way back.
For YouTube's ingest contract add `"profile":"youtube_live"` with an `https`
host; the playlist then uses a bounded window and 1–4 second segments.

## 2. RTMP failover origin with SRT relay and HLS push

An RTMP encoder pair feeds the program; the selected program is relayed over
SRT to a downstream node while also being published to HLS and a CDN push
destination. The RTMP publisher URL is `rtmp://host:1935/<app>/<stream key>`
with the application from `media_rtmp_app` (default `live`).

`relay-origin.conf`:

```nginx
user www-data;
include /etc/nginx/conf.d/workers.conf;

error_log /var/log/nginx/error.log info;
pid /usr/local/nginx/logs/nginx.pid;

events {
    worker_connections 4096;
}

media_egress_workers srt 1;
media_egress_workers hls_push 1;

media_hls /var/lib/nginx/media/hls;
media_rtmp_listen 0.0.0.0:1935;
media_rtmp_app live;
media_srt_listen 0.0.0.0:9000;

media_failover_failure_timeout 1500;
media_failover_recovery_timeout 10000;
media_failover_switchback auto;

http {
    access_log off;

    server {
        listen 127.0.0.1:8081 reuseport;
        location /media/api/ {
            allow 127.0.0.1;
            deny all;
            media_api;
        }
        location / { deny all; }
    }

    server {
        listen 8080 reuseport;
        location = /media/api { deny all; }
        location ^~ /media/api/ { deny all; }
        location /hls/ { alias /var/lib/nginx/media/hls/; }
    }
}
```

Start it with both TCP and UDP publisher ports:

```sh
docker run -d --name relay-origin \
  -p 8080:8080 -p 1935:1935 -p 9000:9000/udp \
  -v "$PWD/relay-origin.conf:/etc/nginx/nginx.conf:ro" \
  -v media:/var/lib/nginx/media \
  "$IMAGE"
```

Provision two RTMP sources, HLS push, and an SRT destination:

```sh
API=http://127.0.0.1:8081/media/api/v1
post() { docker exec relay-origin curl -fsS -X POST -H 'Content-Type: application/json' -d "$2" "$API$1"; }

post /streams '{"application":"live","name":"news"}'

RTMP_A=$(post /streams/live/news/sources \
  '{"id":"rtmp-a","type":"rtmp","priority":100}' |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["key"])')
RTMP_B=$(post /streams/live/news/sources \
  '{"id":"rtmp-b","type":"rtmp","priority":50}' |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["key"])')

# Create the destination after the downstream node has issued streamid=KEY.
post /streams/live/news/destinations \
  '{"id":"srt-relay","type":"srt","host":"relay2.internal",
    "port":9100,"streamid":"DOWNSTREAM_SRT_KEY"}'

post /streams/live/news/destinations \
  '{"id":"cdn","type":"hls_push",
    "host":"https://cdn.example.net/live/news/",
    "path":"/var/lib/nginx/media/hls/live/news"}'
```

Publish with FFmpeg or an encoder:

```sh
ffmpeg -re -f lavfi -i "testsrc2=size=1280x720:rate=25" \
  -f lavfi -i "sine=frequency=440:sample_rate=48000" -ac 2 \
  -c:v libx264 -preset ultrafast -g 50 -pix_fmt yuv420p \
  -c:a aac -b:a 128k -f flv "rtmp://127.0.0.1:1935/live/$RTMP_A"
```

The downstream SRT receiver must be ready before the destination starts;
creating the destination while the peer is absent is safe and retries with a
bounded reconnect policy. The destination read routes report configured fields
(`id`, `type`, `host`, `port`, `enabled`, `revision`), not live connection
state; check the origin log and the downstream receiver for connection
progress. An `hls_push` destination uploads with `PUT` by default and accepts
`method` `"PUT"` or `"POST"` in its create document; the API maps that field to
the upload HTTP method.

## 3. HLS push ingest with an HLS pull backup

Encoders that already produce HLS upload their segments to the ingest
endpoint; a remote HLS rendition is kept as a lower-priority backup. The
selected source is republished as the origin HLS output, allowing a CDN or
downstream relay to read one stable URL while the primary encoder switches.

`hls.conf`:

```nginx
user www-data;
include /etc/nginx/conf.d/workers.conf;

error_log /var/log/nginx/error.log info;
pid /usr/local/nginx/logs/nginx.pid;

events {
    worker_connections 4096;
}

media_egress_workers srt 1;
media_egress_workers hls_push 1;

media_hls /var/lib/nginx/media/hls;
media_hls_ingest /var/lib/nginx/media/ingest;
media_ingest_secret /var/lib/nginx/media/ingest.secret;

media_failover_failure_timeout 1500;
media_failover_recovery_timeout 10000;
media_failover_switchback auto;

http {
    access_log off;
    client_body_temp_path /var/lib/nginx/media/body;
    client_max_body_size 16m;

    server {
        listen 127.0.0.1:8081 reuseport;
        location /media/api/ {
            allow 127.0.0.1;
            deny all;
            media_api;
        }
        location / { deny all; }
    }

    server {
        listen 8080 reuseport;
        location = /media/api { deny all; }
        location ^~ /media/api/ { deny all; }
        location /hls/ { alias /var/lib/nginx/media/hls/; }
        location /ingest/ {
            access_log off;  # request URI contains the HLS source key
            media_hls_ingest /var/lib/nginx/media/ingest;
        }
    }
}
```

Start the container with persistent storage for both output and incoming
segments. The ingest handler renames nginx's request-body temporary file into
the ingest directory, so `client_body_temp_path` must be on the same
filesystem as `media_hls_ingest`; `hls.conf` places it on the mounted volume.
Set `client_max_body_size` to at least a segment (16m above). The image's
default configuration sets neither directive:

```sh
docker run -d --name hls-origin -p 8080:8080 \
  -v "$PWD/hls.conf:/etc/nginx/nginx.conf:ro" \
  -v media:/var/lib/nginx/media \
  "$IMAGE"
```

Create the primary `hls_push` source, capture its key, create the backup
`hls_pull` source, and add a CDN push destination:

```sh
API=http://127.0.0.1:8081/media/api/v1
post() { docker exec hls-origin curl -fsS -X POST -H 'Content-Type: application/json' -d "$2" "$API$1"; }

post /streams '{"application":"live","name":"news"}'

HLS_KEY=$(post /streams/live/news/sources \
  '{"id":"push-a","type":"hls_push","priority":100,
    "path":"/var/lib/nginx/media/ingest/a"}' |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["key"])')

post /streams/live/news/sources \
  '{"id":"pull-backup","type":"hls_pull","priority":50,
    "path":"https://backup.example.net/live/news/index.m3u8"}'

post /streams/live/news/destinations \
  '{"id":"cdn","type":"hls_push",
    "host":"https://cdn.example.net/live/news/",
    "path":"/var/lib/nginx/media/hls/live/news"}'
```

Upload segments and playlists with the issued key as the first path segment:

```sh
for file in 00001.ts index.m3u8; do
  curl -fsS -X PUT --data-binary "@$file" \
    "http://127.0.0.1:8080/ingest/$HLS_KEY/$file"
done
```

The `hls_push` source only accepts paths below `/var/lib/nginx/media/ingest`;
the key can be rotated with
`POST $API/streams/live/news/sources/push-a/rotate`, invalidating the old
encoder credentials immediately. Keep the backup `hls_pull` URL's TLS trust
anchors in the system store, or provide `"ca_file":"/path/to/ca.pem"` in the
source document.

## Operational checklist

- Use one `media_srt_listen` entry per worker in worker order, or
  `media_srt_listen_shared` only when reload behavior and bonding limits are
  understood.
- Keep `media_hls`, `media_hls_ingest`, recording, and `media_ingest_secret`
  on persistent storage; losing the ingest secret invalidates derived keys.
- Keep the API listener on loopback or behind authenticated loopback-only
  proxying. The `/ingest/` location must log off its access log because the
  request path carries a bearer key.
- Check `/media/api/v1/streams/<app>/<name>` after provisioning; a source
  becomes eligible only after it is producing and tracks match the selected
  program. Use `/desired` to replay the whole graph after replacing a
  container.
- For YouTube Live use `profile: "youtube_live"` with an HTTPS endpoint,
  1–4 second segments, and a window of at most five segments; otherwise use
  the generic `hls_push` limits documented in
  [configuration.md](configuration.md#profile-and-hls-push-settings).
