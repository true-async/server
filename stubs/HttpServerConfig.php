<?php

/**
 * @generate-class-entries
 */

namespace TrueAsync;

/**
 * HTTP Server configuration
 * @strict-properties
 * @not-serializable
 */
final class HttpServerConfig
{
    /**
     * Create server configuration
     *
     * @param string|null $host Default host for single listener (shortcut)
     * @param int $port Default port for single listener (shortcut)
     */
    public function __construct(?string $host = null, int $port = 8080) {}

    // === Listener configuration ===

    /**
     * Add TCP listener accepting both HTTP/1.1 and HTTP/2 (h2c via preface
     * detection on plaintext, h2 via ALPN on TLS). For protocol-restricted
     * ports use {@see addHttp1Listener()}, {@see addHttp2Listener()}, or
     * {@see addHttp3Listener()}.
     *
     * @param string $host Host to bind (e.g., "127.0.0.1", "0.0.0.0")
     * @param int $port Port to listen on
     * @param bool $tls Enable TLS for this listener
     * @return static
     */
    public function addListener(string $host, int $port, bool $tls = false): static {}

    /**
     * Add HTTP/1.1-only TCP listener.
     *
     * A connection that opens with the HTTP/2 preface is handed to llhttp,
     * which emits a compliant 400 Bad Request and closes.
     *
     * @param string $host Host to bind
     * @param int $port Port to listen on
     * @param bool $tls Enable TLS for this listener
     * @return static
     */
    public function addHttp1Listener(string $host, int $port, bool $tls = false): static {}

    /**
     * Add HTTP/2-only listener.
     *
     * With $tls=false this is h2c (cleartext HTTP/2): the listener requires
     * the RFC 7540 §3.5 preface and routes anything else into nghttp2's
     * BAD_CLIENT_MAGIC path, returning a compliant GOAWAY(PROTOCOL_ERROR).
     * With $tls=true the server only advertises h2 over ALPN.
     *
     * @param string $host Host to bind
     * @param int $port Port to listen on
     * @param bool $tls Enable TLS for this listener
     * @return static
     */
    public function addHttp2Listener(string $host, int $port, bool $tls = false): static {}

    /**
     * Add Unix socket listener (HTTP/1.1 + HTTP/2, h2c-style).
     *
     * @param string $path Path to Unix socket
     * @return static
     */
    public function addUnixListener(string $path): static {}

    /**
     * Add HTTP/3 (QUIC over UDP) listener
     *
     * QUIC mandates TLS 1.3, so the server's configured certificate / private
     * key are used automatically — no separate tls flag. Extension must be
     * built with --enable-http3; otherwise start() throws.
     *
     * @param string $host Host to bind (e.g. "0.0.0.0")
     * @param int $port UDP port
     * @return static
     */
    public function addHttp3Listener(string $host, int $port): static {}

    /**
     * Get all configured listeners
     *
     * @return array Array of listener configurations
     */
    public function getListeners(): array {}

    // === Connection limits ===

    /**
     * Set socket backlog (pending connections queue)
     *
     * @param int $backlog Backlog size (default: 128)
     * @return static
     */
    public function setBacklog(int $backlog): static {}

    /**
     * Built-in worker pool size (issue #11).
     *
     * 1 (default) = single-threaded. {@see HttpServer::start()} runs the
     * event loop on the calling thread, identical to pre-#11 behaviour.
     *
     * > 1 = `HttpServer::start()` spawns an `Async\ThreadPool` of this
     * size, replicates the config + handler set to each worker via
     * transfer_obj, and the parent's `start()` awaits all workers'
     * completion. Each worker re-binds the same listeners; the kernel
     * load-balances accept() across them via `SO_REUSEPORT` (Linux).
     *
     * Which worker answers a given connection is not promised. Where the
     * kernel has no load-balanced `SO_REUSEPORT` — macOS, the other BSDs,
     * Solaris — the workers share one listening socket and nothing arbitrates
     * between them, so a busy machine can leave a worker idle while another
     * drains the queue. Work that must be spread evenly belongs behind a queue
     * of its own, not behind the accept.
     *
     * @return static
     */
    public function setWorkers(int $workers): static {}

    /**
     * @return int Configured worker pool size (1 = single-threaded).
     */
    public function getWorkers(): int {}

    /**
     * Optional bootloader Closure handed to the built-in worker pool.
     *
     * The pool deep-copies the closure once and runs it on every worker
     * before that worker's task loop — the right place for per-worker
     * autoload, DB pool warm-up, opcache primes, or any other one-shot
     * init that would otherwise need to run inside the handler closure
     * on every request.
     *
     * Runs only in pool mode ({@see setWorkers()} > 1), where every worker is a
     * fresh thread with nothing loaded. With a single worker the server runs in
     * the calling process, which the caller has already set up, so the closure
     * is never invoked and that setup is yours to do. Pass `null` to clear.
     *
     * On a {@see HttpServer::reload()} the first new worker runs it while all the
     * old ones are still at work (TrueAsync ABI 0.29), and they leave only when it
     * is through. So it must not wait for something an old worker holds until it
     * leaves, and connections it opens are needed once more than there are workers.
     *
     * @return static
     */
    public function setBootloader(?\Closure $bootloader): static {}

    /**
     * Dev hot-reload trigger (issue #93), pool mode only ({@see setWorkers()} > 1).
     * The pool parent watches each path recursively (with the given debounce);
     * a collapsed change event invalidates the watched trees in opcache and
     * calls {@see HttpServer::reload()} — replacement workers re-run the
     * bootloader with the changed code, on the same listen sockets.
     *
     * @param array $watchPaths Directories to watch (recursively).
     * @param array $extensions Case-insensitive extension allow-list; empty = every file.
     * @param int $debounceMs Quiet window before a burst of changes fires one reload.
     * @param int $maxHoldMs Force a reload at most this long after the first change (0 = no cap).
     */
    public function enableHotReload(array $watchPaths, array $extensions = ['php'], int $debounceMs = 300, int $maxHoldMs = 2000): static {}

    /**
     * Prod hot-reload trigger (issue #93), pool mode only: the pool parent arms
     * a persistent SIGHUP handler that calls {@see HttpServer::reload()}.
     * Not supported on Windows.
     */
    public function enableReloadOnSignal(bool $enabled = true): static {}

    /**
     * Returns the bootloader previously set, or null.
     */
    public function getBootloader(): ?\Closure {}

    /**
     * Get socket backlog
     */
    public function getBacklog(): int {}

    /**
     * Set maximum concurrent connections
     *
     * @param int $maxConnections Max connections (0 = unlimited)
     * @return static
     */
    public function setMaxConnections(int $maxConnections): static {}

    /**
     * Get maximum connections
     */
    public function getMaxConnections(): int {}

    /**
     * Set maximum concurrent in-flight requests (overload shedding)
     *
     * Once this many handler coroutines are active, new requests get a
     * fast reject (H1 → 503 Service Unavailable with Retry-After: 1,
     * H2 → RST_STREAM REFUSED_STREAM which is retry-safe per
     * RFC 7540 §8.1.4). Keeps a single-worker event loop from
     * collapsing under c=100 m=10-style bursts on HTTP/2 — the hard
     * cap on *connections* does not stop new streams arriving on
     * already-accepted H2 connections.
     *
     * @param int $n Max in-flight requests; 0 = disabled (default).
     *               When 0 is left at start() the cap is derived from
     *               max_connections * 10.
     * @return static
     */
    public function setMaxInflightRequests(int $n): static {}

    /**
     * Get the admission-reject cap (0 = disabled).
     */
    public function getMaxInflightRequests(): int {}

    // === Timeouts ===

    /**
     * Set read timeout (for receiving request)
     *
     * @param int $timeout Timeout in seconds (0 = no timeout)
     * @return static
     */
    public function setReadTimeout(int $timeout): static {}

    /**
     * Get read timeout
     */
    public function getReadTimeout(): int {}

    /**
     * Set write timeout (for sending response)
     *
     * @param int $timeout Timeout in seconds (0 = no timeout)
     * @return static
     */
    public function setWriteTimeout(int $timeout): static {}

    /**
     * Get write timeout
     */
    public function getWriteTimeout(): int {}

    /**
     * Set keep-alive timeout (idle time between requests)
     *
     * @param int $timeout Timeout in seconds (0 = disable keep-alive)
     * @return static
     */
    public function setKeepAliveTimeout(int $timeout): static {}

    /**
     * Get keep-alive timeout
     */
    public function getKeepAliveTimeout(): int {}

    /**
     * Set shutdown timeout (graceful shutdown)
     *
     * @param int $timeout Timeout in seconds
     * @return static
     */
    public function setShutdownTimeout(int $timeout): static {}

    /**
     * Get shutdown timeout
     */
    public function getShutdownTimeout(): int {}

    // === Backpressure ===

    /**
     * Set CoDel target sojourn threshold for accept-side backpressure.
     *
     * Controls when the server pauses accepting new connections under load.
     * When per-request queue-wait (sojourn) stays above this threshold for
     * 100 ms, the listen socket is stopped until existing work drains.
     *
     * Guidance:
     *   - Fast handlers (<5 ms):  5 ms
     *   - Typical web handlers:   10 – 20 ms
     *   - Slow handlers (DB, IO): 50 – 100 ms
     *   - 0, the default, disables CoDel (the hard cap of setMaxConnections
     *     still applies if configured).
     *
     * See "Timeouts and admission control" in docs/USAGE.md for the mechanism.
     *
     * @param int $ms Target in milliseconds (0–10000). Default: 0 (off).
     * @return static
     */
    public function setBackpressureTargetMs(int $ms): static {}

    /**
     * Get the configured CoDel target sojourn in milliseconds.
     */
    public function getBackpressureTargetMs(): int {}

    // === Connection draining (Step 8) ===
    //
    // Graceful-drain controls for load migration under overload. See
    // docs/PLAN_CONN_DRAIN.md for the full model. Proactive knobs (age/
    // grace) are opt-in and default to 0; reactive knobs (spread/
    // cooldown) have working defaults that fire on CoDel / hard-cap.

    /**
     * Set the proactive connection-age drain threshold (milliseconds).
     *
     * After (age ± 10% jitter) of lifetime, a connection is signalled
     * to close gracefully: HTTP/1 next response carries Connection:
     * close; HTTP/2 session emits GOAWAY. Matches gRPC
     * MAX_CONNECTION_AGE semantics — prevents long-lived connections
     * from pinning load on one worker behind an L4 load balancer.
     *
     * Default 0 (disabled). Recommended production value 600000
     * (10 min) for services behind L4 LB. Must be 0 or >= 1000.
     *
     * @param int $ms
     * @return static
     */
    public function setMaxConnectionAgeMs(int $ms): static {}

    /** @return int */
    public function getMaxConnectionAgeMs(): int {}

    /**
     * Set the hard-close grace after drain is signalled (milliseconds).
     *
     * If the peer hasn't closed the TCP connection this long after we
     * sent Connection: close / GOAWAY, we force-close. 0 = infinite
     * (no force-close timer armed — rely on keepalive_timeout /
     * read_timeout to clean up eventually). Non-zero values must be
     * >= 1000 to avoid sub-second timer grief.
     *
     * @param int $ms
     * @return static
     */
    public function setMaxConnectionAgeGraceMs(int $ms): static {}

    /** @return int */
    public function getMaxConnectionAgeGraceMs(): int {}

    /**
     * Set the reactive-drain spread window (milliseconds).
     *
     * When a drain event fires (CoDel trip / hard-cap transition),
     * per-connection drain effect time is uniformly distributed over
     * [0, ms] so clients don't reconnect in a thundering herd.
     * HAProxy close-spread-time analogue. Default 5000; must be
     * >= 100.
     *
     * @param int $ms
     * @return static
     */
    public function setDrainSpreadMs(int $ms): static {}

    /** @return int */
    public function getDrainSpreadMs(): int {}

    /**
     * Set the minimum gap between two reactive drain triggers
     * (milliseconds).
     *
     * Prevents drain oscillation when CoDel flips paused on/off
     * rapidly. Triggers fired during cooldown increment a telemetry
     * counter so operators can tune the value. Default 10000; must
     * be >= 1000.
     *
     * @param int $ms
     * @return static
     */
    public function setDrainCooldownMs(int $ms): static {}

    /** @return int */
    public function getDrainCooldownMs(): int {}

    // === Streaming responses (HTTP/2 Step 5b) ===

    /**
     * Per-stream chunk-queue cap for HttpResponse::write() backpressure.
     *
     * When the handler's write() call grows the stream's chunk queue past
     * this many bytes, the coroutine suspends until it drains enough to
     * drop below. It bounds HTTP/2 streams, the HTTP/1 connection's
     * outbound queue and WebSocket sends.
     *
     * Default: 262144 (256 KiB). Valid: 4096 .. 4194304 (4 MiB).
     * Industry: gRPC-Go 64 KiB, Envoy 1 MiB, Node.js 16 KiB.
     *
     * @param int $bytes
     * @return static
     */
    public function setStreamWriteBufferBytes(int $bytes): static {}

    /** @return int */
    public function getStreamWriteBufferBytes(): int {}

    /**
     * Set the per-worker memory cap for HTTP/2 static-file body buffers
     * (read-ahead chunks + ring queues). 0 = auto (memory_limit/8). Any
     * explicit value is clamped so the static budget never exceeds
     * memory_limit minus a small reserve for PHP heap + nghttp2/TLS
     * overhead. See src/http2/http2_static_response.c.
     *
     * @param int $bytes  0 for auto, otherwise byte ceiling.
     * @return static
     */
    public function setH2StaticBudgetMax(int $bytes): static {}

    /** @return int  0 if not explicitly set (auto = memory_limit/8) */
    public function getH2StaticBudgetMax(): int {}

    /**
     * Set the maximum request body size accepted on HTTP/1, HTTP/2 and
     * HTTP/3 listeners (bytes), multipart uploads included. H1 answers 413
     * and closes the connection. H2 and H3 answer 413 when no response is
     * decided yet, then stop the upload with RST_STREAM(NO_ERROR) or
     * STOP_SENDING(H3_NO_ERROR), and the connection stays up for other
     * streams; a response already decided is delivered whole, and only one a
     * handler is still streaming is reset. A handler already running is
     * cancelled with HttpException 413, which every read of the body throws
     * too; a handler that catches it may answer itself. HTTP/3 buffers a body
     * in memory and holds it to 16 MiB at most.
     *
     * Default: 10485760 (10 MiB). Valid: 1024 .. 17179869184 (16 GiB).
     *
     * @param int $bytes
     * @return static
     */
    public function setMaxBodySize(int $bytes): static {}

    /** @return int */
    public function getMaxBodySize(): int {}

    // === WebSocket knobs ===

    /**
     * Maximum reassembled WebSocket message size in bytes. Frames whose
     * combined payload exceeds this trigger an RFC 6455 §7.4.1
     * "Message Too Big" close (1009) and connection teardown.
     *
     * Default: 1048576 (1 MiB). Valid: 128 .. 268435456 (256 MiB).
     */
    public function setWsMaxMessageSize(int $bytes): static {}

    /** @return int */
    public function getWsMaxMessageSize(): int {}

    /**
     * Maximum per-frame payload size. Defends against fragment-flood
     * attacks where a peer sends millions of tiny fragments.
     *
     * Default: 1048576 (1 MiB). Valid range as setWsMaxMessageSize.
     */
    public function setWsMaxFrameSize(int $bytes): static {}

    /** @return int */
    public function getWsMaxFrameSize(): int {}

    /**
     * How many distinct topic filters one connection may subscribe to.
     *
     * Default: 0 — no limit. Every self-hosted broker defaults the same way
     * (EMQX `max_subscriptions`, NATS `max_subs`): only the application knows
     * how many topics it needs, so it is not the server's place to guess.
     *
     * Set it when the handler feeds client input into subscribe() — e.g.
     * `$ws->subscribe($msg->data)` — and an unbounded client should not be able
     * to grow the worker's topic tree without end. Over the limit, subscribe()
     * throws WebSocketException and the connection stays up, which is what EMQX
     * answers with SUBACK 0x97 and NATS with -ERR 'Maximum Subscriptions
     * Exceeded'.
     *
     * The filter's depth is capped separately and always (128 levels).
     */
    public function setWsMaxSubscriptions(int $count): static {}

    /** @return int */
    public function getWsMaxSubscriptions(): int {}

    /**
     * Token bucket over WebSocket::publish(), per connection (issue #120).
     *
     * Default: 0 — off, the same default EMQX ships for its `messages_rate`.
     *
     * publish() is the one WebSocket call an unprivileged peer can use to cause
     * work on EVERY worker in the process: send() and trySend() only ever touch
     * the peer's own socket. Unmetered, a single client looping on a message the
     * handler relays fills every worker's inbox — and once an inbox is full the
     * drops hit OTHER topics' traffic too, so the damage is process-wide rather
     * than confined to the abuser.
     *
     * Over the rate, publish() throws WebSocketBackpressureException and the
     * connection stays up. The sender is told, which is the point: a message that
     * silently vanished into a full mailbox is invisible to everyone.
     *
     * $burst is the bucket depth in messages — how far a handler may run ahead of
     * the sustained rate. 0 means one second's worth.
     */
    public function setWsPublishRateLimit(int $perSecond, int $burst = 0): static {}

    /** @return int */
    public function getWsPublishRateLimit(): int {}

    /** @return int */
    public function getWsPublishBurst(): int {}

    /**
     * Reliable-send retry cadence in milliseconds — how long {@see Room::send()}
     * waits (a coroutine sleep) between retries of a target whose mailbox was
     * full. Smaller means a full target is recovered sooner, at more attempts.
     *
     * Default: 50. Applies to Room::send()/HttpServer::send() only; publish()
     * never retries.
     *
     * Read once, when the server's room machinery is created (enableRooms(), the
     * first room(), or start()), and used by every thread that joins it: the
     * drainer is one timer per worker, so there is nothing a later per-send value
     * could change.
     */
    public function setWsPublishRetryIntervalMs(int $ms): static {}

    /** @return int */
    public function getWsPublishRetryIntervalMs(): int {}

    /**
     * Default deadline in milliseconds for a reliable send: how long the outbound
     * drainer keeps retrying a still-full target before giving up — the message is
     * dropped (counted `retry_expired` in {@see HttpServer::getRuntimeStats()}),
     * and a blocking {@see Room::send()} throws. A per-call $timeoutMs overrides.
     *
     * Default: 5000.
     */
    public function setWsPublishRetryTimeoutMs(int $ms): static {}

    /** @return int */
    public function getWsPublishRetryTimeoutMs(): int {}

    /**
     * Per-worker cap on the reliable-send outbound queue. When it is full,
     * {@see Room::trySend()} returns false and {@see Room::send()} throws, parking
     * nothing — the honest bound (NATS-style) that keeps a wedged consumer from
     * growing the sender without limit.
     *
     * Default: 4096.
     */
    public function setWsPublishRetryQueueMax(int $count): static {}

    /** @return int */
    public function getWsPublishRetryQueueMax(): int {}

    /**
     * Server-initiated PING cadence in milliseconds. The server sends a
     * PING this often on otherwise-idle connections; the peer must reply
     * with PONG within WsPongTimeoutMs or the connection is torn down
     * with code 1001 (GoingAway).
     *
     * Default: 30000 (30 s). 0 disables automatic ping.
     */
    public function setWsPingIntervalMs(int $ms): static {}

    /** @return int */
    public function getWsPingIntervalMs(): int {}

    /**
     * Pong deadline in milliseconds — how long the server waits after a
     * PING before declaring the connection dead.
     *
     * Default: 60000 (60 s). 0 disables the timeout.
     */
    public function setWsPongTimeoutMs(int $ms): static {}

    /** @return int */
    public function getWsPongTimeoutMs(): int {}

    /**
     * Enable RFC 7692 permessage-deflate (per-message compression). Off
     * by default — opt-in because it costs CPU and widens the
     * decompression-bomb surface. Negotiated only when the client offers
     * it; the reassembled-message cap is enforced before and after
     * inflate. Requires the build to include zlib (HTTP compression).
     */
    public function setWsPermessageDeflate(bool $enabled): static {}

    /** @return bool */
    public function getWsPermessageDeflate(): bool {}

    // === HTTP/3 production knobs (NEXT_STEPS.md §5) ===

    /**
     * QUIC `max_idle_timeout` (RFC 9000 §10.1) in milliseconds. Idle
     * connections close after this period of no application/ack traffic.
     *
     * Default: 30000 (30 s). RFC has no upper ceiling; valid 0 .. UINT32_MAX
     * (~49 days). 0 advertises "no idle timeout" and falls back to the
     * stack's internal default. The legacy env var
     * `PHP_HTTP3_IDLE_TIMEOUT_MS` still works as an ops escape hatch.
     *
     * @param int $ms
     * @return static
     */
    public function setHttp3IdleTimeoutMs(int $ms): static {}

    /** @return int */
    public function getHttp3IdleTimeoutMs(): int {}

    /**
     * Per-stream QUIC flow-control window. Sets all three of
     * `initial_max_stream_data_bidi_local`, `_bidi_remote`, `_uni`
     * (h2o `http3-input-window-size` style — splitting them rarely
     * helps). The connection-level `initial_max_data` is derived as
     * `window × max_concurrent_streams` (nginx pattern).
     *
     * Default: 262144 (256 KiB). Valid: 1024 .. 1073741824 (1 GiB).
     *
     * @param int $bytes
     * @return static
     */
    public function setHttp3StreamWindowBytes(int $bytes): static {}

    /** @return int */
    public function getHttp3StreamWindowBytes(): int {}

    /**
     * QUIC `initial_max_streams_bidi`. Caps how many concurrent bidi
     * streams a peer can open. Maps to nginx `http3_max_concurrent_streams`.
     *
     * Default: 100. Valid: 1 .. 1000000.
     *
     * @param int $n
     * @return static
     */
    public function setHttp3MaxConcurrentStreams(int $n): static {}

    /** @return int */
    public function getHttp3MaxConcurrentStreams(): int {}

    /**
     * Per-source-IP cap on concurrent QUIC connections. Defends against
     * handshake slow-loris and amplification by limiting fan-out from
     * a single peer. Neither h2o nor nginx exposes this directly —
     * specific to this server. Legacy env `PHP_HTTP3_PEER_BUDGET` still
     * overrides at listener spawn.
     *
     * Default: 16. Valid: 1 .. 4096.
     *
     * @param int $n
     * @return static
     */
    public function setHttp3PeerConnectionBudget(int $n): static {}

    /** @return int */
    public function getHttp3PeerConnectionBudget(): int {}

    /**
     * Per-reactor inbound command-mailbox depth (reactor pool / HTTP/3).
     * 0 = engine default. Valid: 0, or 64 .. 1048576.
     *
     * @param int $slots
     * @return static
     */
    public function setReactorMailboxCapacity(int $slots): static {}

    /** @return int */
    public function getReactorMailboxCapacity(): int {}

    /**
     * UDP socket receive/send buffer size (bytes) for HTTP/3 listeners.
     * Absorbs inbound bursts so they don't overflow into RcvbufErrors.
     * 0 = leave the OS default. The kernel clamps to net.core.{r,w}mem_max
     * unless privileged (SO_*BUFFORCE).
     *
     * Default: 8 MiB. Valid: 0 .. 268435456 (256 MiB).
     *
     * @param int $bytes
     * @return static
     */
    public function setHttp3SocketBufferBytes(int $bytes): static {}

    /** @return int */
    public function getHttp3SocketBufferBytes(): int {}

    /**
     * CT-out TLS BIO ring — how much ciphertext OpenSSL stages per
     * SSL_write before the emit path parks the tail (issue #29). Larger =
     * fewer syscalls / higher throughput on bodies above one TLS record,
     * at ~$bytes more memory per TLS connection; smaller saves memory for
     * mostly-small-response deployments with no RPS cost.
     *
     * The value is rounded UP to a whole number of TLS records (~17 KiB
     * each), floored at one record and capped at 16. 0 resets to the
     * default (64 KiB). getTlsBufferBytes() returns the effective size.
     *
     * @param int $bytes
     * @return static
     */
    public function setTlsBufferBytes(int $bytes): static {}

    /** @return int Effective (record-rounded) CT-out ring size. */
    public function getTlsBufferBytes(): int {}

    /**
     * Toggle the RFC 7838 `Alt-Svc: h3=":<port>"; ma=86400` header
     * advertisement on H1/H2 responses when an H3 listener is up.
     * Default true. Disable during phased H3 rollout.
     *
     * Replaces the env-var-only PHP_HTTP3_DISABLE_ALT_SVC knob; the
     * env var is still honoured at start() time when present.
     *
     * @param bool $enable
     * @return static
     */
    public function setHttp3AltSvcEnabled(bool $enable): static {}

    /** @return bool */
    public function isHttp3AltSvcEnabled(): bool {}

    /**
     * Opt-in QUIC send pacing (#59 Phase 2). When on, the H3 send path
     * caps each burst at the congestion controller's send_quantum and
     * spaces packets via ngtcp2's pacing timer — smooths bulk sends on
     * lossy / rate-limited paths. Default OFF: on a lossless path it only
     * adds cost, so enable it only for constrained-path deployments.
     *
     * @param bool $enable
     * @return static
     */
    public function setHttp3Pacing(bool $enable): static {}

    /** @return bool */
    public function isHttp3Pacing(): bool {}

    /**
     * Per-request child scope (on by default). Off reuses the connection
     * scope directly — saves two allocations per request, but
     * Async\request_context() then returns null (use ?->).
     *
     * @param bool $enable
     * @return static
     */
    public function setRequestScope(bool $enable): static {}

    /** @return bool */
    public function isRequestScope(): bool {}

    /**
     * Opt into the cross-worker statistics aggregate (issue #5). Off by
     * default: with it off no stats slab is allocated and
     * {@see HttpServer::getStats()} throws. Distinct from trace-context
     * telemetry. Fixed at server start.
     *
     * @param bool $enabled
     * @return static
     */
    public function setStatsEnabled(bool $enabled): static {}

    /**
     * Proxies whose `X-Forwarded-For` names the client a rate limit counts
     * (#414). Each entry is an IPv4 or IPv6 address, optionally with a `/bits`
     * prefix, or the word `unix` for Unix-socket peers; up to 64 entries.
     * Replaces any earlier list.
     *
     * Only the rate limiter reads it: `HttpRequest::getRemoteAddress()` and
     * the access log keep the socket peer. From a trusted peer the header is
     * read from the right: trusted hops are skipped and the first other
     * address is the client; an element that is not an address, or a header
     * of trusted hops only, leaves the last trusted hop as the client.
     *
     * @param list<string> $proxies
     * @throws HttpServerInvalidArgumentException on an entry that is neither
     * @return static
     */
    public function setTrustedProxies(array $proxies): static {}

    /**
     * The trusted proxies, normalised: `a.b.c.d/bits`, `v6/bits`, `unix`.
     *
     * @return list<string>
     */
    public function getTrustedProxies(): array {}

    /** @return bool */
    public function isStatsEnabled(): bool {}

    /**
     * Whether a handler keeps running when its client leaves (#454). Off by
     * default: on HTTP/1, a client that resets or closes the connection while
     * a handler runs cancels the handler with HttpException 499, as a reset
     * stream does on HTTP/2, so its awaits throw and its finally blocks run.
     * A client that shuts its write half with more requests already sent is
     * still answered. On, the handler runs to its end, as under PHP's
     * ignore_user_abort(), and its writes throw 499. Fixed at server start.
     *
     * @param bool $ignore
     * @return static
     */
    public function setIgnoreUserAbort(bool $ignore): static {}

    /** @return bool */
    public function getIgnoreUserAbort(): bool {}

    // === HTTP body compression (issue #8) ===

    /**
     * Master switch for HTTP body compression. When true (default), responses
     * served on H1/H2/H3 are compressed when the client advertises a
     * supported encoding via Accept-Encoding and the response satisfies
     * the policy filters (size, MIME, no Range, etc.).
     *
     * Default: true. When the extension is built without
     * --enable-http-compression, only setCompressionEnabled(false) is
     * accepted — passing true throws.
     *
     * @param bool $enable
     * @return static
     */
    public function setCompressionEnabled(bool $enable): static {}

    /** @return bool */
    public function isCompressionEnabled(): bool {}

    /**
     * Compression level. zlib semantics: 1 = fastest/weakest,
     * 9 = slowest/strongest, 6 = balanced default.
     *
     * Default: 6. Valid: 1..9.
     *
     * @param int $level
     * @return static
     */
    public function setCompressionLevel(int $level): static {}

    /** @return int */
    public function getCompressionLevel(): int {}

    /**
     * Brotli quality (issue #9). Default: 4 (production-typical;
     * quality 11 is research-quality, roughly 50× slower than 4 with
     * marginal extra ratio). Range: 0..11. Throws on out-of-range or
     * if the config is locked.
     *
     * Inert when the extension was built without --enable-brotli — the
     * response pipeline never selects Brotli without HAVE_HTTP_BROTLI,
     * regardless of what this setter is called with.
     *
     * @param int $level
     * @return static
     */
    public function setBrotliLevel(int $level): static {}

    /** @return int */
    public function getBrotliLevel(): int {}

    /**
     * zstd compression level (issue #9). Default: 3 (the zstd team's
     * own production default — better ratio than gzip-6 at higher
     * throughput). Range: 1..22.
     *
     * @param int $level
     * @return static
     */
    public function setZstdLevel(int $level): static {}

    /** @return int */
    public function getZstdLevel(): int {}

    /**
     * Default JSON_* flags applied by HttpResponse::json() when the
     * per-call $flags argument is 0 (or omitted). Bitmask of PHP's
     * `JSON_*` constants — same values as `json_encode()`.
     *
     * Default: `JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES`
     * (smaller wire size for non-ASCII text + readable URLs in
     * payloads).
     *
     * `JSON_THROW_ON_ERROR` is silently stripped at call time — encode
     * failure yields a 500 JSON error body, not a propagated exception.
     *
     * @param int $flags
     * @return static
     */
    public function setJsonEncodeFlags(int $flags): static {}

    /** @return int */
    public function getJsonEncodeFlags(): int {}

    /**
     * Codecs compiled into this build, in server preference order.
     * Always contains "identity"; "gzip" present iff
     * --enable-http-compression succeeded; "br" / "zstd" present iff
     * the corresponding library was found at configure time.
     *
     * @return string[]
     */
    public static function getSupportedEncodings(): array {}

    /**
     * Body-size threshold below which responses are left uncompressed
     * (the encoding overhead beats any real-world win on tiny bodies).
     *
     * Default: 1024 (1 KiB). Valid: 0..16 MiB.
     *
     * @param int $bytes
     * @return static
     */
    public function setCompressionMinSize(int $bytes): static {}

    /** @return int */
    public function getCompressionMinSize(): int {}

    /**
     * MIME-type whitelist eligible for compression. REPLACES the current
     * list wholesale (nginx `gzip_types` semantics). Entries are
     * normalised at setter time: parameters (`; charset=…`) stripped,
     * whitespace trimmed, lowercased — so the per-request match is
     * exact and zero-allocation.
     *
     * Default: ["application/javascript", "application/json",
     * "application/xml", "image/svg+xml", "text/css", "text/html",
     * "text/javascript", "text/plain", "text/xml"].
     *
     * @param string[] $types
     * @return static
     */
    public function setCompressionMimeTypes(array $types): static {}

    /** @return string[] The materialised whitelist */
    public function getCompressionMimeTypes(): array {}

    /**
     * Anti-zip-bomb cap on decoded request bodies (Content-Encoding: gzip
     * inbound). Decoders abort and the request fails with 413 once the
     * decompressed byte count exceeds this. 0 disables the cap entirely
     * (must be set explicitly — there is no implicit "unlimited" path).
     *
     * Default: 10485760 (10 MiB).
     *
     * @param int $bytes
     * @return static
     */
    public function setRequestMaxDecompressedSize(int $bytes): static {}

    /** @return int */
    public function getRequestMaxDecompressedSize(): int {}

    // === Buffers ===

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * setStreamWriteBufferBytes() bounds the bytes queued on a connection or
     * stream (4 KiB to 4 MiB; HTTP/1, HTTP/2 and WebSocket).
     *
     * @throws HttpServerRuntimeException always
     */
    public function setWriteBufferSize(int $size): static {}

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * setStreamWriteBufferBytes() bounds the bytes queued on a connection or
     * stream (4 KiB to 4 MiB; HTTP/1, HTTP/2 and WebSocket).
     *
     * @throws HttpServerRuntimeException always
     */
    public function getWriteBufferSize(): int {}

    // === Protocol options ===

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * HTTP/2 is per listener: addListener() negotiates it, addHttp2Listener()
     * serves only HTTP/2, addHttp2Handler() handles it.
     *
     * @throws HttpServerRuntimeException always
     */
    public function enableHttp2(bool $enable): static {}

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * HTTP/2 is per listener: addListener() negotiates it, addHttp2Listener()
     * serves only HTTP/2, addHttp2Handler() handles it.
     *
     * @throws HttpServerRuntimeException always
     */
    public function isHttp2Enabled(): bool {}

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * HttpServer::addWebSocketHandler() enables WebSocket.
     *
     * @throws HttpServerRuntimeException always
     */
    public function enableWebSocket(bool $enable): static {}

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * HttpServer::addWebSocketHandler() enables WebSocket.
     *
     * @throws HttpServerRuntimeException always
     */
    public function isWebSocketEnabled(): bool {}

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * Protocol detection always runs, limited by each listener's protocols and
     * the registered handlers.
     *
     * @throws HttpServerRuntimeException always
     */
    public function enableProtocolDetection(bool $enable): static {}

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * Protocol detection always runs, limited by each listener's protocols and
     * the registered handlers.
     *
     * @throws HttpServerRuntimeException always
     */
    public function isProtocolDetectionEnabled(): bool {}

    // === TLS configuration (TODO) ===

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * TLS is per listener: addListener($host, $port, true), addHttp1Listener()
     * or addHttp2Listener(). The constructor's listener is plaintext, and HTTP/3
     * listeners are always TLS.
     *
     * @throws HttpServerRuntimeException always
     */
    public function enableTls(bool $enable): static {}

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * getListeners() reports 'tls' for each listener.
     *
     * @throws HttpServerRuntimeException always
     */
    public function isTlsEnabled(): bool {}

    /**
     * Set TLS certificate file
     *
     * @param string $path Path to certificate file (PEM)
     * @return static
     */
    public function setCertificate(string $path): static {}

    /**
     * Get certificate path
     */
    public function getCertificate(): ?string {}

    /**
     * Set TLS private key file
     *
     * @param string $path Path to private key file (PEM)
     * @return static
     */
    public function setPrivateKey(string $path): static {}

    /**
     * Get private key path
     */
    public function getPrivateKey(): ?string {}

    /**
     * Set the hq-interop (HTTP/0.9-over-QUIC) document root.
     *
     * Files under this directory are served verbatim to hq-interop clients
     * (the QUIC interop test matrix speaks hq, not h3). No effect on h3.
     *
     * @param string $path Document root directory
     * @return static
     */
    public function setHttp3HqDocroot(string $path): static {}

    /**
     * Get the hq-interop document root.
     */
    public function getHttp3HqDocroot(): ?string {}

    // === Body handling ===

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * It never decided when the handler starts. HTTP/1 starts it after the body;
     * HTTP/2 and HTTP/3 may start it after the headers, so call awaitBody() before
     * getBody(). setBodyStreamingEnabled(true) delivers a large body through
     * readBody().
     *
     * @throws HttpServerRuntimeException always
     */
    public function setAutoAwaitBody(bool $enable): static {}

    /**
     * Removed: the value it stored was read by nothing. The declaration stays for
     * one minor release and always throws.
     *
     * It never decided when the handler starts. HTTP/1 starts it after the body;
     * HTTP/2 and HTTP/3 may start it after the headers, so call awaitBody() before
     * getBody(). setBodyStreamingEnabled(true) delivers a large body through
     * readBody().
     *
     * @throws HttpServerRuntimeException always
     */
    public function isAutoAwaitBodyEnabled(): bool {}

    // === Logging / telemetry ===

    /**
     * Set minimum log severity. The logger is disabled by default
     * (LogSeverity::OFF). Setting any non-OFF value plus a stream via
     * setLogStream() activates the logger at server start.
     *
     * Severity is fixed at server start — runtime changes are not
     * supported (single-threaded, lock-free model).
     *
     * @return static
     */
    public function setLogSeverity(\TrueAsync\LogSeverity $level): static {}

    /**
     * Get currently configured log severity.
     */
    public function getLogSeverity(): \TrueAsync\LogSeverity {}

    /**
     * Set log sink. Accepts any php_stream resource (file, php://stderr,
     * php://memory, user wrapper). Logger remains disabled until both
     * a non-OFF severity and a stream are supplied.
     *
     * @param resource|null $stream A php_stream resource, or null to clear.
     * @return static
     */
    public function setLogStream(mixed $stream): static {}

    /**
     * Get configured log sink stream, or null if unset.
     *
     * @return resource|null
     */
    public function getLogStream(): mixed {}

    /**
     * Configure multiple log sinks — each a destination with its own format
     * and severity. A record fans out to every sink whose level admits it, so
     * you can e.g. write JSON to a file and a coloured console at once. Given,
     * this overrides the setLogSeverity()/setLogStream() single-stream sugar.
     *
     * Each element is an array:
     *   - 'type'     => 'stream' | 'file' | 'stdout' | 'stderr' | 'syslog'  (required)
     *   - 'stream'   => resource               (required for 'stream')
     *   - 'path'     => string                 (required for 'file')
     *   - 'target'   => 'tcp://host:port' | 'udp://host:port' | 'udg:///dev/log'
     *                                          (required for 'syslog')
     *   - 'facility' => 'user' | 'daemon' | 'local0'..'local7' | …  (syslog, default 'user')
     *   - 'format'   => 'plain' | 'logfmt' | 'json' | 'pretty' | 'template'
     *                                          (default 'plain'; ignored for syslog)
     *   - 'template' => string                 (required for format 'template')
     *   - 'category' => 'app' | 'access' | 'all'  (default 'app')
     *   - 'level'    => LogSeverity            (required)
     *
     * Use 'file' (not 'stream') under a worker pool: each worker reopens the
     * path itself, whereas a parent-opened stream resource cannot cross into
     * worker threads.
     *
     * 'pretty' auto-decides colour from the target (NO_COLOR / CLICOLOR_FORCE /
     * isatty). 'syslog' emits RFC 5424: octet-framed (RFC 6587) over TCP, one
     * record per datagram on udp/udg. 'template' renders each record through a
     * custom line layout: {ts} (ISO-8601) or {ts:PATTERN} (date()-style subset
     * Y y m d H i s v, e.g. '{ts:Y-m-d H:i:s.v}'), {level}, {msg}, {attrs},
     * {trace}, {span}; any other text is literal. 'category' routes record
     * kinds: 'app' gets server diagnostics, 'access' gets one structured record
     * per completed request (OpenTelemetry HTTP semconv attributes:
     * http.request.method, url.path, url.query, http.response.status_code,
     * network.protocol.version, http.response.body.size,
     * http.server.request.duration, client.address, client.port, trace
     * context), 'all' gets both — so a JSON access log and a pretty
     * diagnostics console can coexist. At most 8 sinks. Invalid specs throw at
     * call time.
     *
     * There is no sink that calls back into PHP. Records are emitted from IO
     * callbacks and from reactor threads that have no PHP context, so the log
     * path must not re-enter the VM. To export logs from userland, point a
     * sink at a file or socket with 'format' => 'json' and drain it from your
     * own coroutine — which also keeps exporter latency off the request path.
     *
     * @param array $sinks List of sink spec arrays (see above).
     * @return static
     */
    public function setLogSinks(array $sinks): static {}


    /**
     * Enable or disable telemetry. When enabled, the server parses
     * incoming traceparent / tracestate headers (W3C Trace Context) and
     * attaches them to the request — accessible via HttpRequest API.
     *
     * @return static
     */
    public function setTelemetryEnabled(bool $enabled): static {}

    /**
     * Check whether telemetry is enabled.
     */
    public function isTelemetryEnabled(): bool {}

    // === Streaming (issue #26) ===

    /**
     * Stream request bodies into a per-request queue (issue #26) instead
     * of accumulating into `req->body`. A large or unsized body streams and
     * is consumed via {@see HttpRequest::readBody()}; a small one and a form
     * are still buffered. getBody() returns "" for a body that streams.
     *
     * @return static
     */
    public function setBodyStreamingEnabled(bool $enabled): static {}

    /**
     * Check whether request-body streaming is enabled.
     */
    public function isBodyStreamingEnabled(): bool {}

    // === State ===

    /**
     * Check if config is locked (after server start)
     *
     * Locked config cannot be modified.
     */
    public function isLocked(): bool {}
}
