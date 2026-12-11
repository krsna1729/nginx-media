NGINX_VERSION ?= 1.30.5

.PHONY: unit unit-native coverage msan tsan bench-reporting bench-veth-up bench-veth-down bench-preflight \
    nginx graph-conflict graph-bounds incarnation smoke routing-bounds routed-sources routed-admission route-lifecycle routed-reload deployment-surface model-churn bench-worker-scaling \
    bench-worker-topology bench-ingest-egress bench-ingest-egress-fanout \
    bench-capacity-quality bench-burst-sizing bench-core-critical-paths test-image test-in-container \
    test-integration \
    srt-ingest srt-ingest-nginx srt-admission ts-fixture source-switch api-switch api-graph \
    failover hls hls-push hls-push-faults hls-push-profiles hls-push-conformance ffmpeg-interop hls-pull hls-ingest hls-profile \
    file-source transform \
    stream-delete churn rtmp rtmp-preauth rtmp-hevc rtmps rtmp-workers rtmp-play-owner srt-output srt-output-mux \
    srt-lane-isolation srt-lane-isolation-fanout srt-connect-isolation egress-dns srt-crypto srt-gcm srt-shared-port ingest-keys \
    srt-worker-ports multi-worker soak fault netns srt-qualify bench-hls \
    bench-hls-fanout bench-push-fanout bench-fanout-delay \
    srt-pinned nginx-robotweax install onboarding clean

unit:
	$(MAKE) -C tests/unit test

unit-native:
	$(MAKE) -C tests/unit native

coverage:
	$(MAKE) -C tests/unit coverage

msan:
	python3 scripts/msan-isolated.py

# Reporting and provenance: Python3/Node and isolated native fixtures, no nginx.
bench-reporting:
	python3 tests/bench/test_reporting.py
	python3 tests/bench/test_capacity_client.py
	python3 tests/bench/test_commit_selection.py
	python3 tests/bench/test_receiver_control.py
	python3 tests/bench/test_transport_provenance.py
	python3 tests/bench/test_publication.py

# The receiver topology for capacity runs, in either mode.  The script needs
# root (sudo -n covers the ip and sysfs writes); the sweep sets up its own.
bench-topology-up:
	tests/bench/capacity_topology.sh namespace up

bench-topology-down:
	tests/bench/capacity_topology.sh namespace down

bench-preflight:
	python3 tests/bench/capacity_preflight.py host --role sender \
	    --json /tmp/nginx-media-preflight-sender.json

tsan:
	$(MAKE) -C tests/unit tsan

nginx:
	NGINX_VERSION=$(NGINX_VERSION) scripts/build-nginx.sh

# The capacity tiers link a library built from source at the pin in
# scripts/srt-pins.sh rather than whatever the machine ships, so a number that
# moved between runs moved because the code moved.  Local and CI run these
# same two targets, which is why a local capacity run and a CI one link the
# same library.
srt-pinned:
	scripts/build-pinned-nginx.sh haivision

nginx-robotweax:
	scripts/build-pinned-nginx.sh robotweax

smoke:
	NGINX_VERSION=$(NGINX_VERSION) tests/integration/smoke.sh

srt-ingest:
	tests/integration/srt_ingest.sh

srt-ingest-nginx:
	tests/integration/srt_ingest_nginx.sh

ts-fixture:
	tests/integration/ts_fixture.sh

source-switch:
	tests/integration/source_switch.sh

api-switch:
	tests/integration/api_switch_nginx.sh

api-graph:
	tests/integration/api_graph_nginx.sh

graph-bounds:
	python3 tests/integration/graph_bounds_nginx.py

failover:
	tests/integration/failover_nginx.sh

hls:
	tests/integration/hls_nginx.sh

hls-push:
	tests/integration/hls_push_nginx.sh

hls-push-faults:
	tests/integration/hls_push_faults_nginx.sh

hls-push-profiles:
	tests/integration/hls_push_profiles_nginx.sh

hls-pull:
	tests/integration/hls_pull_nginx.sh

hls-ingest:
	tests/integration/hls_ingest_nginx.sh

hls-profile:
	tests/integration/hls_profile_nginx.sh

hls-push-conformance:
	tests/integration/hls_push_conformance.sh

# ffmpeg on both sides: every way media enters, every way it leaves, with
# H.264/HEVC and AAC combinations, checked on what ffmpeg decodes.
ffmpeg-interop:
	tests/integration/ffmpeg_interop.sh

churn:
	tests/integration/churn_nginx.sh

file-source:
	tests/integration/file_source_nginx.sh

transform:
	tests/integration/transform_nginx.sh

# Deleting a stream has to release the memory it held, including when a reader
# thread or an in-flight upload is still looking at it: the pools come back
# only after the last reader is closed, and never by making the delete wait on
# an origin.
stream-delete:
	tests/integration/stream_delete_nginx.sh

# A stream deleted and created again under the same name: the publisher whose
# session was routed to the deleted stream must not reach the new one.
incarnation:
	tests/integration/incarnation_nginx.sh

# Two workers mutating one stream at the same time converge on one state:
# revisions are one sequence for every worker, so a replica resolves the race
# by the higher number rather than by whichever operation reached it last.
graph-conflict:
	tests/integration/graph_conflict_nginx.sh

rtmp:
	tests/integration/rtmp_nginx.sh

rtmp-preauth:
	python3 tests/integration/rtmp_preauth_nginx.py

rtmp-hevc:
	tests/integration/rtmp_hevc_nginx.sh

rtmps:
	tests/integration/rtmps_nginx.sh

rtmp-workers:
	tests/integration/rtmp_workers_nginx.sh

rtmp-play-owner:
	python3 tests/integration/rtmp_play_owner_nginx.py

egress-dns:
	python3 tests/integration/egress_dns_nginx.py

# SRT output destinations share one library endpoint per lane: the library's
# thread count follows the lanes, and removing every destination and adding
# them back reconnects on fresh endpoints.
srt-output-mux:
	tests/integration/srt_output_mux_nginx.sh

# A lane's destinations share one UDP socket and one SndQ thread: an impaired
# destination must not degrade its healthy lane-mates.
srt-lane-isolation:
	tests/integration/srt_lane_isolation_nginx.sh

srt-lane-isolation-fanout:
	tests/integration/srt_lane_isolation_fanout_nginx.sh

# Destinations that never answer the handshake share a lane (and the one
# fixed sender) with a healthy one: the connect must not hold the lane.
srt-connect-isolation:
	tests/integration/srt_connect_isolation_nginx.sh

srt-output:
	tests/integration/srt_output_nginx.sh

multi-worker:
	tests/integration/multi_worker_nginx.sh

soak:
	tests/integration/soak_nginx.sh

fault:
	tests/integration/fault_nginx.sh

netns:
	tests/integration/netns_nginx.sh

routing-bounds:
	tests/integration/routing_bounds_nginx.sh

routed-sources:
	python3 tests/integration/routed_sources_nginx.py

route-lifecycle:
	tests/integration/route_lifecycle.sh

routed-reload:
	python3 tests/integration/routed_reload_nginx.py

routed-admission:
	python3 tests/integration/routed_admission_nginx.py

deployment-surface:
	python3 tests/integration/deployment_surface_nginx.py

model-churn:
	python3 tests/integration/model_churn_nginx.py

srt-admission:
	python3 tests/integration/srt_admission_nginx.py

# The integration suite's own environment, and the one CI runs it in, so a
# failure on a runner can be reproduced here instead of guessed at.
#
#   make test-in-container                          everything
#   make test-in-container TEST_TARGETS="api-graph" one target
#
# The image is the Containerfile's test stage: the build stage plus ffmpeg.
#
# netns is deliberately not in the list.  It builds a topology of network
# namespaces, and doing that inside a container needs privileges and a
# fragile docker-in-docker-shaped setup for no gain - the namespace suite
# runs on the host, and on the CI runner, where namespaces are ordinary.
DOCKER ?= $(shell docker info >/dev/null 2>&1 && echo docker || echo "sudo -n docker")
TEST_IMAGE ?= nginx-media:test
# The Containerfile's base; an empty --build-arg would override its default
# with nothing and fail the build, so the default lives here too.
BASE ?= debian:trixie
# Extra flags for the image build, empty for a local run.  CI sets
# DOCKER_CACHE_ARGS to the BuildKit GHA cache backend (--cache-from/--cache-to
# type=gha), which only exists where ACTIONS_RUNTIME_TOKEN does; passing those
# flags locally would fail, so they stay out of the default.
DOCKER_CACHE_ARGS ?=
TEST_TARGETS ?= unit ingest-keys routing-bounds routed-sources routed-admission route-lifecycle routed-reload deployment-surface srt-admission rtmp-preauth srt-ingest srt-ingest-nginx ts-fixture source-switch \
    api-switch api-graph graph-bounds failover hls hls-push hls-pull hls-ingest \
    hls-profile hls-push-faults hls-push-profiles hls-push-conformance ffmpeg-interop file-source transform stream-delete incarnation \
    graph-conflict churn model-churn \
    rtmp \
    rtmp-hevc rtmps rtmp-workers rtmp-play-owner srt-output srt-output-mux srt-lane-isolation srt-lane-isolation-fanout srt-connect-isolation egress-dns srt-crypto \
    srt-worker-ports \
    srt-shared-port multi-worker soak fault

test-image:
	$(DOCKER) build -f Containerfile --target test --build-arg BASE=$(BASE) \
	    -t $(TEST_IMAGE) $(DOCKER_CACHE_ARGS) .

test-in-container: test-image
	$(DOCKER) run --rm -e REQUIRE_KTLS $(TEST_IMAGE) make $(TEST_TARGETS)

# Run the integration targets shared with the container suite; host-only
# cases like netns remain explicit.
test-integration:
	$(MAKE) $(filter-out unit,$(TEST_TARGETS))

srt-crypto:
	tests/integration/srt_crypto.sh

# srt-crypto with AES-GCM actually negotiated: the pinned Haivision/srt built
# with the AEAD API preview into its own prefix, nginx linked against it, and
# srt-live-transmit from the same build as the GCM caller.  Needs make nginx.
srt-gcm:
	. scripts/srt-pins.sh && SRT_AEAD=yes scripts/build-pinned-nginx.sh \
	    haivision-gcm "$$SRT_REPO" "$$SRT_REF" srt-gcm
	SRT_REQUIRE_GCM=1 \
	NGINX_BIN=$(CURDIR)/.build/nginx-haivision-gcm/install/sbin/nginx \
	SRT_LIVE_TRANSMIT=$(CURDIR)/.build/srt-haivision-gcm/bin/srt-live-transmit \
	    tests/integration/srt_crypto.sh

# One SRT ingest endpoint per worker: media_srt_listen may be given once per
# worker, worker i binds the i-th entry, and a publisher placed on a worker's
# endpoint is accepted by that worker instead of funnelling every publisher
# through worker 0.
srt-worker-ports:
	tests/integration/srt_worker_ports_nginx.sh

# One SRT ingest endpoint shared by every worker: media_srt_listen_shared
# makes each worker bind the same address on a socket it creates with
# SO_REUSEPORT, so the kernel spreads publishers across the workers instead of
# funnelling them through the worker that bound the port.  What that costs - a
# reload ends every live publisher's session - is measured here rather than
# predicted, and written up in docs/operations.md.
srt-shared-port:
	tests/integration/srt_shared_port_nginx.sh

bench-hls:
	tests/bench/hls_serve.sh

bench-hls-fanout:
	tests/bench/hls_fanout.sh

bench-push-fanout:
	tests/bench/hls_push_fanout.sh

bench-fanout-delay:
	tests/bench/fanout_delay.sh

# Sweep the real-media MPEG-TS backing allocation and report the first
# lossless capacity rather than treating bitrate as a sufficient proxy.
bench-burst-sizing:
	tests/bench/burst_sizing.sh

bench-core-critical-paths:
	python3 tests/bench/core_critical_paths.py

# What more workers buy, and what they do not: the API is per-worker state,
# and one program's fanout is owned by one worker.
bench-worker-scaling:
	tests/bench/worker_scaling.sh

# Deterministic four-worker owner/topology matrix with per-program pressure and
# route outcome counters, not arbitrary names whose hash distribution is luck.
bench-worker-topology:
	PHASES=topology python3 tests/bench/capacity_harness.py

# Ingest and egress scale differently: one program has one owner worker, so
# its fanout is bound by that worker, while more programs spread across more
# workers.
bench-ingest-egress:
	tests/bench/ingest_egress_scaling.sh

# Where ingest and egress each saturate under extreme fanout: publishers ramp
# onto one endpoint per worker (per-thread CPU attribution, and one endpoint
# with more workers bound to show the ceiling is the port and not the worker),
# HLS readers against the shared segment store versus live destinations fed by
# the owner, and the same publisher placed on its owner and routed from
# another worker so the escape hatch has a price.
bench-ingest-egress-fanout:
	python3 tests/bench/capacity_harness.py

# Set CAPACITY_FIXED_SRT_WORKERS and CAPACITY_FIXED_HLS_PUSH_WORKERS to pin
# either pool (1-16 SRT senders, 1-4 HLS uploaders); default is adaptive.
# Seven calibrated 8M delivery-quality ladders: pure SRT, RTMP, HLS readers,
# pure HLS push, two 95/5 pairwise mixes, and a 50/45/5 RTMP/HLS-push/SRT mix.
# Set CAPACITY_QUALITY_MIXES to a subset; default `all` runs every mix.
bench-capacity-quality:
	PHASES=capacity-quality-ladder python3 tests/bench/capacity_harness.py

# Ingest keys: one source and several on one program, rotation, refusal by
# fingerprint, and the same scheme over RTMP.
ingest-keys:
	tests/integration/ingest_keys_nginx.sh

srt-qualify:
	MEDIA_SRT_BACKEND=both $(MAKE) nginx
	tests/integration/srt_backend_qualify.sh

# Deploy what was built: the binary, a configuration to start from and the
# service unit, under PREFIX (default /usr/local/nginx-media).  The binary's
# compiled-in prefix is the build tree, so the unit passes -p explicitly -
# which is also why moving a deployment is a file copy and a unit edit rather
# than a rebuild.  docs/deployment.md is the whole path.
PREFIX ?= /usr/local/nginx-media
install:
	@[ -x .build/nginx-install/sbin/nginx ] \
	    || { echo "nothing built yet; run: make nginx" >&2; exit 1; }
	install -d "$(PREFIX)/sbin" "$(PREFIX)/logs" "$(PREFIX)/hls" \
	    "$(PREFIX)/record" "$(PREFIX)/share"
	install -m 0755 .build/nginx-install/sbin/nginx "$(PREFIX)/sbin/nginx"
	install -m 0644 container/nginx.conf "$(PREFIX)/nginx.conf"
	install -m 0644 README.md "$(PREFIX)/share/README.md"
	install -m 0644 deploy/nginx-media.service \
	    "$(PREFIX)/share/nginx-media.service"
	@echo "installed to $(PREFIX)"
	@echo "next: edit $(PREFIX)/nginx.conf, then"
	@echo "  sudo cp $(PREFIX)/share/nginx-media.service /etc/systemd/system/"
	@echo "  sudo systemctl daemon-reload && sudo systemctl enable --now nginx-media"

# Does a clean machine build, install and run it?  The documented path, run
# in a container: the onboarding instructions are tested, not believed.
onboarding:
	scripts/verify-onboarding.sh

clean:
	$(MAKE) -C tests/unit clean
	rm -rf .build
