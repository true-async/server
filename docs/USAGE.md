# TrueAsync Server — Usage Guide

How to configure and run the server in production. The reference for what
each setter does is the inline doc on the C method; this document is the
narrative — what to wire up, in what order, why.

The entire surface lives in two classes:

| Class | Purpose |
|---|---|
| `TrueAsync\HttpServerConfig` | Pure configuration object. Mutable until handed to the server constructor; locked thereafter. |
| `TrueAsync\HttpServer`       | Runtime. Holds handlers, listeners, the event loop, and the lifecycle (`start()` / `stop()`). |

Configuration lives on the config object; handlers live on the server
object. The split exists so a config can be transferred to another worker
thread (`TrueAsync\ThreadChannel`) and reconstructed there without touching
the originating server.

---

## 1. Minimal server

```php
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;

$server = new HttpServer(
    (new HttpServerConfig())->addListener('0.0.0.0', 8080)
);

$server->addHttpHandler(function ($request, $response) {
    $response->setStatusCode(200)->setBody('hello');
});

$server->start();   // blocks until $server->stop() is called
```

`addListener()` opens a default TCP listener accepting both HTTP/1.1 and
HTTP/2. `addHttpHandler()` registers a single callable that fires for
every request on every protocol the listener accepts. `start()` runs the
event loop on the calling thread until something calls `stop()`.

---

## 2. Listeners

A listener is a `(transport, host, port[, tls])` tuple plus a protocol
mask. The server holds up to 16 listeners and the C-level dispatcher
matches each accepted connection back to its listener row.

| Method | Transport | Accepts |
|---|---|---|
| `addListener($host, $port, $tls = false)`        | TCP | HTTP/1.1 + HTTP/2 (default) |
| `addHttp1Listener($host, $port, $tls = false)`   | TCP | HTTP/1.1 only |
| `addHttp2Listener($host, $port, $tls = false)`   | TCP | HTTP/2 only — h2c on plaintext, h2 over ALPN on TLS |
| `addHttp3Listener($host, $port)`                 | UDP/QUIC | HTTP/3 (TLS 1.3 mandatory) |
| `addUnixListener($path)`                          | Unix domain | HTTP/1.1 + HTTP/2 |

### When to pick which

- **Default (`addListener`).** Sane choice for a public-facing HTTP port.
  On TLS the protocol is selected via ALPN; on plaintext the server
  watches the first bytes — `PRI * HTTP/2.0` routes to HTTP/2, anything
  else to HTTP/1.
- **HTTP/2-only (`addHttp2Listener`).** Use for a port that must reject
  HTTP/1.1 — typical for h2c benchmark profiles, or when fronted by an
  HTTP/2-aware proxy that should never fall back. A connection that
  doesn't open with the RFC 7540 §3.5 preface gets a compliant
  `GOAWAY(PROTOCOL_ERROR)` from nghttp2 and the socket closes.
- **HTTP/1-only (`addHttp1Listener`).** Use if you want a port that
  refuses speculative HTTP/2 upgrades. A client that opens with the
  HTTP/2 preface gets a 400 from llhttp.
- **HTTP/3 (`addHttp3Listener`).** Always parallel to a TCP port, never
  in place of one. QUIC clients arrive at the UDP listener directly;
  HTTP/1.1 and HTTP/2 clients learn about it via the `Alt-Svc` header
  the server adds automatically when an H3 listener is configured.

### Common multi-listener layouts

```php
// Public port + h2c-only port for benchmarks that probe HTTP/2 behaviour.
$config
    ->addListener('0.0.0.0', 8080)            // dual H1+H2
    ->addHttp2Listener('0.0.0.0', 8082);      // h2c only

// HTTPS + HTTP/3 on the same logical service.
$config
    ->addListener('0.0.0.0', 443, tls: true)
    ->addHttp3Listener('0.0.0.0', 443)        // UDP 443, advertised via Alt-Svc
    ->setCertificate('/etc/ssl/certs/site.pem')
    ->setPrivateKey('/etc/ssl/private/site.key');
```

### Effective protocol set

The protocol the server actually accepts on a connection is
**listener mask ∩ registered handlers**. Two consequences:

- A handler-less protocol is rejected even if the listener allows it.
  Register only `addHttp2Handler()` and even a default `addListener()`
  port will refuse HTTP/1.
- A listener can narrow further than the handler set. A server with both
  `addHttpHandler` and `addHttp2Handler` registered still rejects HTTP/1
  on a port opened with `addHttp2Listener`.

---

## 3. Handlers

```php
$server->addHttpHandler(function ($req, $res) { /* … */ });   // HTTP/1.1 + HTTP/2
$server->addHttp2Handler(function ($req, $res) { /* … */ });  // HTTP/2-specific (optional)
$server->addWebSocketHandler(function ($req, $res) { /* … */ });
```

`addHttpHandler` is the common case. `addHttp2Handler` exists for two
scenarios:

1. **HTTP/2-only deployments** where you don't register an HTTP/1
   handler — the server-wide mask is then narrowed to H2 and the
   detector rejects HTTP/1 traffic.
2. **Protocol-specific dispatch** when the same port serves both H1 and
   H2 but you want an H2-aware handler (e.g. to push promises, or to
   read trailers).

A handler runs in its own coroutine on the server's TrueAsync scope.
HTTP/1 spawns one handler coroutine per request; HTTP/2 and HTTP/3
spawn one per stream. Suspending the handler (e.g. `await`) does **not**
block other connections or streams — that's the whole point.

The request object is read-only. The response object is the only
mechanism for output; the server emits the response when the handler
returns or when `$res->end()` is called explicitly.

### An exception nobody catches

One thrown by the handler itself becomes the response: the code of an
`HttpException`, 500 for anything else, whose text goes to the log.

One thrown in a coroutine that a handler started, `spawn()` without `await()`
say, does not end the server or touch other requests. It goes to the first of
these that exists:

1. an exception handler (`setExceptionHandler()`,
   `setChildScopeExceptionHandler()`) of the scope the coroutine was started
   in, or of a scope above it that the handler made;
2. the handler of `set_exception_handler()`, that of the worker thread in a
   pool. What it throws is logged;
3. the log: `uncaught exception in a background coroutine: …`, an `E_WARNING`.

(2) and (3) are the exception handler of the server's own scope, so a handler on
a scope around `start()` does not get these exceptions.

Unless (1) took it, the exception also cancels the other coroutines of its own
request. A handler still running then answers 500, or, if the response has
begun, breaks it off. With `setRequestScope(false)` nothing is cancelled and the
handler goes on.

A scope made by `new Scope()` belongs to no request. An exception that nobody
catches in it ends the process, as in any script, or with `setWorkers()` the
worker thread, while the other workers go on. Give it an exception handler or use
`Scope::inherit()`.

### A fatal error

A fatal error (`memory_limit`, `max_execution_time`, a compile error,
`E_USER_ERROR`) is reported as in any script and ends the code it came in, not
the server:

- in a handler, or in a `Fiber` that a handler runs, the request is answered 500;
- in another coroutine of a request it is an `Error` with the text, the file and
  the line of the fatal error: `await()` throws it, and without one it is an
  exception nobody catches;
- in a scope made by `new Scope()` it ends the process, or the worker thread.

The other requests go on, also those that waited for something the failed one was
doing, and the exit status of the script stays. No `finally` block runs in the
code that such an error ends. These four errors release what the request holds. Any
other fatal error, of an extension for example, does not: the memory stays taken
until the worker ends, and only a connection of a PDO pool goes back.

A file that does not compile, or that a fatal error cuts off, is not included, by
`include_once` neither: every request that needs it gets an error. So does every
request that declares a class with a fatal error. A file that did not compile has
declared nothing and works as soon as it is repaired, and so does a file with
nothing but the class. One that a fatal error cut off while it ran needs
`HttpServer::reload()` or a restart of the script: what it had declared stays, and
to declare it again is a fatal error.

`set_time_limit()` in a handler limits that request, waiting included. A thread
has one timer, so the last call counts, and the limit ends with its request.

PHP ends the process with exit code 137 when a thread takes more memory than its
hard limit, by default twice `memory_limit`. `start()` sets the hard limit to 1 GB
above `memory_limit`, so that a large allocation fails its request instead. The
INI setting `memory_hard_limit_percent` overrides that.

---

## 3.5. The response body

A body is produced in one of three modes. The first body call fixes the mode
for that response, and a call belonging to another one throws
`HttpServerRuntimeException`.

| Mode | Calls | Reaches the client | Framing |
|---|---|---|---|
| Buffered | `setBody()`, `appendBody()`, `json()`, `html()` | at `end()` | `Content-Length`, computed from the buffer |
| Streamed | `write()`, `sseEvent()`, `writeMessage()` | at each call | chunked encoding (HTTP/1.1) or DATA frames closed by END_STREAM (HTTP/2, HTTP/3); a `Content-Length` set before the first `write()` frames the body instead, and an HTTP/1.0 client gets a body the connection close delimits — see below |
| File | `sendFile()` | after the handler returns | `Content-Length` from the file; a satisfiable `Range` yields `206` with `Content-Range` |

### Buffered

```php
$res->setBody('one ')       // replaces the buffer
    ->appendBody('two')     // appends to it
    ->setHeader('Content-Type', 'text/plain')
    ->end();                // 7 bytes leave here, Content-Length: 7
```

Nothing is committed until `end()`, so status and headers stay writable for as
long as the handler runs, and `getBody()` returns what has accumulated. This is
the mode to use when the body fits in memory: one write syscall, and the
compressor sees the whole payload at once.

### Streamed

```php
$res->setStatusCode(200)->setHeader('Content-Type', 'text/plain');
foreach ($rows as $row) {
    $res->write(format($row));   // the first call commits status + headers
}
$res->end();
```

The first `write()` commits the status line and the headers; from then on
`setStatusCode()`, `setHeader()` and `setBody()` throw, and `isHeadersSent()`
answers true.

#### Framing by declared length

A `Content-Length` set before the first `write()` reaches the client on every
protocol, and the body is framed by it: HTTP/1 sends no `Transfer-Encoding`, no
chunk size lines and no terminator, and HTTP/2 and HTTP/3 carry the field
alongside the DATA frames so the peer can check one against the other.

The server then holds the body to that number.

```php
$res->setHeader('Content-Length', (string) $size);
$res->write($first);        // counted against $size
$res->write($rest);         // throws if the two together pass it
$res->end();                // short of $size: the stream is failed, not finished
```

A write that would pass the declared length throws `HttpServerRuntimeException`
and queues nothing, so the handler can catch it and still finish the body it
promised. A body that ends short is failed the way `abort()` fails one —
HTTP/1 withholds the last bytes and drops keep-alive, HTTP/2 and HTTP/3 reset
the stream — because ending it cleanly would tell the client it has a whole
body when it has part of one.

Two consequences follow from holding the body to a number. The response is not
compressed: a codec would put a different count on the wire, which is why it
deletes the header when it engages. And a graceful shutdown that interrupts
such a stream fails it rather than ending it cleanly, unlike an undeclared
stream, whose bytes were never promised in advance.

A `Content-Length` that is not a decimal byte count, is larger than the server
frames, or was set twice through `addHeader()`, throws from that first call —
while the response is still uncommitted, so the handler can still answer with a
status.

A response declares at its first streaming call, whichever it is: `write()`,
`tryWrite()`, `writeMessage()` or `tryWriteMessage()`, each counted by the bytes
it puts on the wire rather than by the payload passed in. Three responses
declare nothing: a gRPC call, whose body is closed by a trailer frame the
handler never sees; an SSE stream, which starts through `sseStart()` and keeps
its own framing; and a `HEAD`, which keeps the length on the buffered path where
it describes the body a `GET` would return. A status that carries no content has
no body to declare a length for — see below.

#### An HTTP/1.0 client

Chunked coding arrived with HTTP/1.1, so a 1.0 client has no decoder for it and
RFC 9112 §6.1 forbids sending it one. A streamed body with no declared length
reaches such a client as its own bytes, with `Connection: close` in the header
block and the close as the boundary:

```
HTTP/1.0 200 OK
Content-Type: text/plain
Connection: close

alphabeta
```

The close is the framing, so the connection carries this one response and ends;
a request the client pipelined behind it goes unanswered, because a reply would
arrive as the body's last bytes. Declaring a `Content-Length` gives the peer
its boundary, so the close is no longer needed to mark the end. Whether the
connection then survives is the client's call, not the length's: a 1.0 request
carrying `Connection: keep-alive` keeps it and gets that header echoed back,
which such a client needs before it will reuse a socket, and a 1.0 request
without it is closed as the version's default requires.

HTTP/1.1 clients are unaffected: they keep chunked encoding.

#### A status that carries no body

`204` and `304` end at the header block, and so does every response to a `HEAD`
(RFC 9112 §6.3 rule 1). `205` carries no content either (RFC 9110 §15.3.6), and
differs in one way that matters: rule 1 does not name it, so the client still
looks for framing and the server states `Content-Length: 0` rather than leaving
the field out. A `1xx` never reaches this at all — `setStatusCode()` refuses an
interim status, because the client would read it and go on waiting for a final
response the handler has no way to send.

Bytes written past the header block are read by the client as the start of the
next response, so the server does not send them, and the two body modes say so
differently:

```php
$res->setStatusCode(204);
$res->write('anything');        // throws: the response is still uncommitted,
                                // so the handler can answer with a real status

$res->setStatusCode(204)->setBody('anything')->end();   // 204, no body sent
```

A streaming call refuses because at that moment the response can still become
something else. A buffered body is dropped instead, because the status may have
been decided after the body was built — a conditional `GET` renders a
representation and then finds the `ETag` matches — and by the time the response
is serialised there is nothing left to tell. `sseStart()` refuses on such a
status for the same reason `write()` does.

A `HEAD` is the one case where the drop is silent: the chunk is accepted and the
bytes go nowhere, while the response stays uncommitted, so `setHeader()` and
`setStatusCode()` go on working and an uncaught exception still becomes the
status: an `HttpException`'s code, or 500 for any other exception, whose text
goes to the log rather than to the client. What changes is the length — the server states none, because a count
taken from a buffer nobody filled claims the `GET` body is empty. Set a
`Content-Length` if the client should learn the size a `GET` would report.

A `HEAD` is the one case that drops on both paths: there the handler is meant to
produce the body a `GET` would return, since that is where its `Content-Length`
comes from, and only the bytes are held back.

`write()` parks the handler coroutine while the outbound queue is full: HTTP/2
and HTTP/3 park once every ring slot is live or the queued bytes reach
`HttpServerConfig::setStreamWriteBufferBytes()` (256 KiB by default), HTTP/1
parks on the socket write itself. Three calls cover the cases where parking is
the wrong answer:

- `tryWrite($chunk)` queues the chunk or answers false, having queued nothing —
  the same chunk can be offered again. HTTP/1 keeps no queue of its own, so it
  never refuses and an accepted chunk still waits for the socket.
- `awaitWritable($timeoutMs = null)` waits for the room `tryWrite()` refused.
  It answers false where a transport can be full and offers no wait, since
  "go ahead" would spin a handler that trusts it.
- `isWritable()` reports whether output is still possible at all: `end()` not
  called, no `sendFile()` seal, peer still there. A false answer is final,
  which is what makes it the right condition for leaving a streaming loop.

The two dialects have the same pair. `trySseEvent()` and `tryWriteMessage()`
answer false on a full queue with nothing queued and no header committed, so
the same event or message can be offered again after `awaitWritable()` — which
an SSE handler may call, because waiting puts no bytes of its own on the wire.
Where `awaitWritable()` answers false it did not wait, so the retry belongs
after a fall back to the blocking twin rather than inside a loop around it;
HTTP/3 is where that matters, since it refuses once per chunk on a congested
path and offers no wait to park on.

A peer that departs mid-stream arrives as `HttpException` with code 499 out of
the next call, so a `try`/`catch` around the loop is how a handler winds down.
`isEnded()` reports the response, not the connection: it stays false until the
handler finishes it, with `end()` or with `abort()`.

### A stream that failed

`end()` tells the client the body is whole, and once the status is on the wire
there is no status left to say otherwise. `abort()` is the other ending:

```php
try {
    foreach ($rows as $row) {
        $res->write(format($row));
    }
    $res->end();
} catch (\Throwable $e) {
    $res->abort();      // the client must not read this as a complete export
    throw $e;
}
```

What it costs is protocol-specific, and that is the point — each protocol has
exactly one way to report a body that stopped:

| | On the wire | What the client sees |
|---|---|---|
| HTTP/1.1 | no terminating chunk, connection closed | `curl` exits 18, `CURLE_PARTIAL_FILE` |
| HTTP/1.0 | connection closed | a complete body — see below |
| HTTP/2 | `RST_STREAM(INTERNAL_ERROR)` | a stream error; other streams on the connection are unaffected |
| HTTP/3 | `RESET_STREAM(H3_INTERNAL_ERROR)` | the same, per stream |

HTTP/1.0 is the row with nothing to report. A body with no declared length is
delimited there by the connection close, so a stream that stopped and a stream
that finished end with the same byte and the client cannot tell them apart. A
handler that needs the distinction on 1.0 declares a `Content-Length`: a short
body then fails the way it fails everywhere else.

`abort($errorCode)` names the code instead. It is the reset code of whichever
protocol is carrying the response and does not travel between them — HTTP/2 and
HTTP/3 number the same conditions differently, and HTTP/1 has no field for one,
so a handler that names a code should know its protocol from
`getProtocolVersion()`. The range is 0 to 4294967295; anything else throws.

A handler that throws without catching gets this anyway: the server aborts a
committed stream on its own rather than finishing it. A cancellation is not a
failure and still ends cleanly, so a graceful shutdown does not truncate the
feeds it interrupts. A stream that declared a `Content-Length` is the exception:
there the promise is a byte count, so a body short of it is failed whatever
stopped the handler.

How much of the partial body the client keeps is the transport's business, not
a promise: HTTP/1 has already written everything the handler handed over,
HTTP/2 discards whatever it had queued but not yet framed, and HTTP/3 flushes
what it holds before resetting. A client must discard the body of an aborted
response either way, which is the point.

There is a body to disown only in the third of these states, and only the
fourth is an error:

| State when `abort()` is called | What happens |
|---|---|
| never started streaming — buffered, or a `HEAD` | nothing; the handler's own exception still becomes the status (an `HttpException`'s code, otherwise 500) |
| started, nothing on the wire yet — `sseStart()` with no event | finished cleanly: the client gets the empty `200` the transport commits for it |
| started, and bytes have reached the client | the stream is failed as above |
| `end()` already called | throws — the client has been told the body is whole |

A second `abort()` is a no-op, because its place is a catch block where a throw
would bury the handler's own error.

In the second state a declared `Content-Length` is corrected rather than
carried: nothing has left, so the empty response the transport commits states
the count actually written instead of leaving the client waiting for bytes that
are not coming.

Under compression the codec stream is left unclosed too. A gzip trailer is a
second claim that the body is whole, and a decoder checks it.

### File

```php
$res->sendFile('/srv/assets/app.js');
```

`sendFile()` seals the response and returns at once; the file is delivered
after the handler returns. Every mutating call afterwards throws, including a
second `sendFile()`. Options — cache headers, download disposition, precomputed
compressed variants — go in a `SendFileOptions` passed as the second argument.

---

## 4. TLS

Once any listener has `tls: true` (or any HTTP/3 listener exists at all),
the cert/key paths become mandatory:

```php
$config
    ->addListener('0.0.0.0', 443, tls: true)
    ->setCertificate('/etc/ssl/certs/site.pem')
    ->setPrivateKey('/etc/ssl/private/site.key');
```

A single cert/key pair is shared by every TLS listener on a server
instance. Multi-cert SNI is delegated to OpenSSL's
`tlsext_servername_cb`; configure that out-of-band if you need it.

ALPN is wired automatically — `h2,http/1.1` for TCP TLS listeners and
`h3` for UDP listeners. There's no PHP-level ALPN setter; the listener
methods you used determine which protocols are advertised.

kTLS (kernel TLS offload) is opportunistic on Linux 5.4+. There's no
config knob — the server probes after the handshake and uses it when
both directions are available.

---

## 4.5. JSON responses

`HttpResponse::json()` is the framework's standard JSON path — encodes
arrays/objects via PHP's own `php_json_encode_ex`, ships strings as-is.

```php
$server->addHttpHandler(function ($req, $resp) {
    // Array → encoded with the per-server default flags
    // (JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES out of the box).
    return $resp->json(['ok' => true, 'msg' => 'привет/мир'])->end();
});

// Pre-encoded string passthrough — no re-encoding cost. Use this when
// you have JSON cached in Redis / Memcache / a file:
$resp->json($cached_json_string)->end();

// Custom HTTP status:
$resp->json(['error' => 'invalid input'], 422)->end();

// Per-call flag override (server default is bypassed when $flags != 0):
$resp->json($data, 200, JSON_PRETTY_PRINT)->end();

// Custom Content-Type — set BEFORE json() and it is preserved.
// Useful for application/problem+json (RFC 7807),
// application/vnd.api+json (JSON:API), etc.:
$resp->setHeader('Content-Type', 'application/problem+json')
     ->json(['type' => 'about:blank', 'title' => 'oops'], 400)
     ->end();
```

Encode failure (resources, recursion limit) yields a controlled
`500 {"error":"json encoding failed"}` — handlers never need to wrap
`json()` in try/catch. `JSON_THROW_ON_ERROR` is silently stripped for
the same reason.

Per-server defaults:

```php
$config->setJsonEncodeFlags(
    JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES
);
```

---

## 5. Compression

Inbound + outbound compression with three backends — gzip (issue #8),
Brotli + zstd (issue #9). Enabled by default; the response pipeline
picks the best codec the client advertises in `Accept-Encoding`,
preferring `zstd > br > gzip`. Codecs missing from the build skip
silently.

```php
$config
    ->setCompressionEnabled(true)        // default
    ->setCompressionLevel(6)             // gzip 1..9, zlib semantics
    ->setBrotliLevel(4)                  // 0..11, default 4
    ->setZstdLevel(3)                    // 1..22, default 3
    ->setCompressionMinSize(1024)        // skip below threshold
    ->setCompressionMimeTypes([          // wholesale replacement
        'text/html', 'text/plain', 'application/json',
        'application/javascript', 'image/svg+xml',
    ])
    ->setRequestMaxDecompressedSize(10 * 1024 * 1024);   // anti zip-bomb

// Discover what this build was compiled with — useful for ops health
// checks and for skipping codec-specific tests cleanly.
$encodings = HttpServerConfig::getSupportedEncodings();
// → ["zstd", "br", "gzip", "identity"]  (order: server preference)
```

`setCompressionLevel` retains its **gzip-only** meaning; brotli and zstd
have their own ranges (see comments above) because the level scales
differ enough that linear mapping would lose the high end of either.

A handler can opt out per-response — useful for endpoints that mix
secrets with reflected user input (BREACH mitigation):

```php
$server->addHttpHandler(function ($req, $resp) {
    $resp->setNoCompression()
         ->setHeader('Content-Type', 'application/json')
         ->setBody($payload)
         ->end();
});
```

See [docs/COMPRESSION.md](COMPRESSION.md) for the full negotiation
matrix, build flags, and the H1/H2/H3-specific behaviour.

---

## 6. Timeouts and admission control

```php
$config
    ->setReadTimeout(30)        // seconds, 0 = disabled
    ->setWriteTimeout(30)
    ->setKeepAliveTimeout(5)
    ->setShutdownTimeout(5)     // grace period after stop()

    ->setBacklog(1024)          // listen(2) backlog
    ->setMaxConnections(0)      // 0 = unlimited
    ->setMaxInflightRequests(0) // 0 = derived from max_connections at start

    ->setBackpressureTargetMs(5)            // CoDel target sojourn (RFC 8289)
    ->setMaxConnectionAgeMs(0)              // proactive drain — 0 disables
    ->setMaxConnectionAgeGraceMs(0)         // hard close grace after drain signal
    ->setDrainSpreadMs(5000)                // reactive drain spread window
    ->setDrainCooldownMs(10000);            // min gap between reactive drains
```

On HTTP/1 each timeout covers one phase of a connection:

- **read** — receiving a request, from its first byte to the last byte of its
  body, or from the accept for the first request. It is a limit on the whole,
  so a client that trickles bytes gains no time.
- **write** — a client that takes nothing of the response. It is not a limit on
  the whole response: a slow client that goes on reading gets all of it. A
  single `write()` of a large chunk over plaintext is still timed as one, and a
  file body over plaintext is not timed at all.
- **keep-alive** — the wait between the last byte of a response and the first
  byte of the next request.

None of them runs while a handler works. With body streaming on, that includes a
handler that waits in `readBody()` for a client that stopped sending.

Backpressure has two independent layers:

1. **Hard cap** — when `active_connections >= max_connections`, the
   listen socket is paused. SYNs accumulate in the kernel backlog
   instead of being accept()ed.
2. **CoDel** (off by default; set `setBackpressureTargetMs(5)` to
   enable) — samples per-request sojourn time and pauses the listener
   when min sojourn stays above target for one full window.

See [docs/RECOMMENDATIONS.md](RECOMMENDATIONS.md) for tuning guidance.

---

## 6.5. Request rate limits

A rule is a token bucket per client: `requests` tokens refill every
`perSeconds` seconds, and the bucket holds `burst` of them (default
`requests`). A request over the limit of any rule it matches is answered
`429 Too Many Requests` with `Retry-After` in seconds, and the handler does
not run.

```php
use TrueAsync\RateLimit;

$config->setTrustedProxies(['127.0.0.1', '::1', '10.0.0.0/8', 'unix']);
$server = new HttpServer($config);

$server->addRateLimit((new RateLimit(requests: 600, perSeconds: 60))->name('ip'));
$server->addRateLimit((new RateLimit(requests: 120, perSeconds: 60))->name('reads')
    ->paths('/api/works', '/api/search')->methods('GET', 'HEAD'));
```

- **Matching.** `paths()` takes prefixes: `/api` covers `/api` and
  `/api/...`, not `/apix`; `/` is every path, so `paths('/', '/api')` is the
  same as no `paths()` call and the other prefixes are dropped. The path is matched with `%XX`
  decoded and with `//`, `.` and `..` resolved, so `/api/%77orks` and
  `//api/./works` are `/api/works`; a target with a malformed `%` sequence
  matches every rule's paths. `methods()` upper-cases its tokens, and HEAD is
  its own method. A request is checked against every rule it matches first,
  and takes a token from each only when all of them admit it; a refusal
  reports the longest wait.
- **The client.** The socket peer, with an IPv4 client of a dual-stack
  listener (`::ffff:a.b.c.d`) keyed as its IPv4 address. IPv6 clients are
  keyed by their /64; `ipv6Prefix(48..128)` changes that per rule. From a
  peer listed in `setTrustedProxies()` the client is read from
  `X-Forwarded-For`, from the right: trusted hops are skipped, the first other
  address is the client, and an element that is not an address (`unknown`,
  an obfuscated name) leaves the last trusted hop as the client. The header of
  any other peer is ignored. `getRemoteAddress()` and the access log keep the
  socket peer.
- **Unix sockets.** A Unix-socket peer has no address: unless `unix` is
  trusted, every client of a Unix listener is the one key `unix`, and
  `start()` logs a warning saying so. Trust `unix` when a proxy on the same
  host forwards to it.
- **What is counted.** A file a static mount serves is not counted; a request
  it passes on (`StaticOnMissing::NEXT`, or a method it does not serve) is.
  Under the reactor pool HTTP/3 static files are served on the reactor
  thread before any rule. On HTTP/1 a request whose method is not GET or
  HEAD is judged when its headers end, so the body of a refused upload is
  read and dropped, never buffered or written to disk; it still counts
  against `setMaxBodySize()`, and past it the answer is 413, which is not
  counted as a refusal. A declared `Content-Length` past the limit is
  answered 413 before the verdict and spends no token. In a build with
  WebSocket support a request for a WebSocket, that is one with
  `Connection: upgrade` and an `Upgrade` that lists `websocket`, takes no
  verdict there: the upgrade path answers it (a valid upgrade is checked on
  that path, a faulty one gets 405, 426 or 400 uncounted), and its body is
  dropped unread. Any other `Upgrade`, `h2c` say, is ignored and the request
  judged like any other. HTTP/2 and HTTP/3
  judge a request once its body handling has started: a refused HTTP/2
  multipart upload may have parts on disk, and an HTTP/3 body is buffered,
  before the 429 is sent.
- **Protocols.** HTTP/1, HTTP/2 and HTTP/3 answer 429. A refused WebSocket
  upgrade over HTTP/1 gets 429 and the connection closes, as on every refused
  upgrade; over HTTP/2 a refused extended CONNECT gets 429 on its stream. A
  gRPC call over HTTP/2 or HTTP/3 keeps its `200` and ends with
  `grpc-status: 8` (RESOURCE_EXHAUSTED), `grpc-message` and
  `grpc-retry-pushback-ms`; over HTTP/1, gRPC-Web included, it gets the
  plain 429.
- **Memory and workers.** Each rule keeps `maxKeys()` buckets per server
  instance (default 65536, 24 bytes each, 1.5 MiB); a server's rules hold at
  most 2097152 in all. When a new client finds its four candidate buckets
  taken, it takes one whose bucket has refilled, else the one idle longest,
  and the client it displaced starts again with a full bucket. Every worker of
  `setWorkers(N)` keeps its own buckets, so a client spread over N workers may
  get up to N times the limit; under load the HTTP/3 reactor pool may route
  one client's requests to several workers.
- **Telemetry.** `requests_rate_limited_total` and
  `requests_rate_limit_evictions_total` in `getTelemetry()` and `getStats()`,
  and per rule, by `name()` (default `rule1`, `rule2`, ...),
  `getTelemetry()['rate_limits']`. A refusal is a response: it counts in
  `total_requests` and `responses_4xx_total`, or `responses_2xx_total` for a
  gRPC call.

A rule is locked once added: its setters throw, as `addRateLimit()` does
while the server runs and `setTrustedProxies()` does once the config is
handed to `new HttpServer()`.

---

## 7. Observability

### Metrics — `getStats()`

Opt in with `setStatsEnabled(true)`; without it `getStats()` throws (the
per-worker counter slab is only allocated when stats are enabled). The hot-path
counter bumps themselves are always on and cheap.

```php
$config->setStatsEnabled(true);
// … once running, from any thread:
$stats = $server->getStats();
```

The shape is **nested**, not flat — per-worker slots plus a summed total:

```php
[
    'enabled' => true,
    'workers' => [ 0 => ['total_requests' => …, 'conns_active_h1' => …, …], 1 => […] ],
    'totals'  => ['total_requests' => …, 'responses_2xx_total' => …, …],  // summed
]
```

`*_total` fields are monotonic counters (and survive a pool reload);
`conns_active_*`, `active_requests`, `h2_streams_active` are point-in-time
gauges. A request is counted when it has ended, just after its answer was
written, so a client can have the answer a moment before the count shows it.
Build any exposition format (Prometheus, OTLP, StatsD) in PHP on top of
this array — the server ships no embedded exporter. See
`examples/observability-server.php` for a Prometheus `/metrics` endpoint.

### Logging — sinks and formatters

`setLogSeverity()` + `setLogStream()` is the single-stream sugar. For more,
`setLogSinks()` fans each record out to up to 8 sinks, each with its own
severity floor, formatter and category:

```php
use TrueAsync\LogSeverity;

$config->setLogSinks([
    // structured access log (one record per completed request) as JSON to a file
    ['type' => 'file', 'path' => '/var/log/access.log', 'format' => 'json',
     'category' => 'access', 'level' => LogSeverity::INFO],
    // human diagnostics to a coloured console
    ['type' => 'stderr', 'format' => 'pretty',
     'category' => 'app', 'level' => LogSeverity::WARN],
]);
```

`type` is `stream` / `file` / `stdout` / `stderr` / `syslog`; `format` is
`plain` / `logfmt` / `json` / `pretty` / `template`; `category` routes record
kinds (`app` diagnostics, `access` per-request, `all`). Under a worker pool use
`file` (each worker reopens the path) — a parent-opened `stream` resource cannot
cross into worker threads. No sink calls back into PHP: records are emitted from
IO and reactor threads with no VM context, so export from userland by draining a
`json` file/socket sink in your own coroutine.

### Trace context

```php
$config->setTelemetryEnabled(true);   // ingest W3C traceparent / tracestate
```

---

## 8. Lifecycle

```php
$server = new HttpServer($config);   // config gets locked here

$server->addHttpHandler($handler);   // OK before start()

$server->start();                    // blocks the caller until stop()

// From a coroutine, signal handler, or another thread:
$server->stop();
```

The config object is **frozen at server construction**. Setters throw
after that point; create a new `HttpServerConfig` if you need to spin
up a second server with different settings.

`start()` blocks the calling coroutine. To run the server alongside
other work, spawn it:

```php
use function Async\spawn;

$server_co = spawn(fn () => $server->start());
// … do other work, then …
$server->stop();
await($server_co);
```

`stop()` is idempotent and safe from any context. It pauses listeners,
fires the configured graceful drain, and resolves the `start()` blocker
once all in-flight handlers finish (subject to `shutdown_timeout_s`).

A handler still running after the timeout is cancelled, and `start()` returns
when its `finally` blocks have run; they have `async.shutdown_grace` for that.
A cancellation of the scope around `start()` does the same at once, without the
timeout. A scope that lets its coroutines go on when it is cancelled, such as
one made by `Scope::inherit()` in the main script, leaves the server running,
and `stop()` gives every request its timeout as usual.

---

## 9. Multi-worker (built-in pool)

Set `setWorkers(N)` and `start()` spawns an internal `Async\ThreadPool`
of N workers. Each worker re-binds the same listeners; the kernel
load-balances accept() across them via `SO_REUSEPORT` on Linux.

```php
$config = (new HttpServerConfig())
    ->addListener('0.0.0.0', 8080)
    ->setWorkers(4);                    // 1 (default) = single-thread

$server = new HttpServer($config);
$server->addHttpHandler($handler);
$server->start();                       // blocks until every worker exits
```

When no worker can start, because the closure of `setBootloader()` fails for
example, `start()` prints the reason to stderr and returns `false`.

### Shutting the pool down

`$server->stop()` works on the pool parent. It retires every worker over
the pool's control channel and suspends until they have drained and the
listen sockets are closed, so it returns only once the server is really
down. Call it from a coroutine — typically a signal handler:

```php
Async\spawn(function () use ($server) {
    Async\signal(SIGTERM);
    $server->stop();               // returns when the pool is down
});

$server->start();                  // returns at the same moment
```

### Caveats

- **`SO_REUSEPORT` is Linux/BSD-only.** On Windows every worker accepts
  from its own duplicate of one shared socket, and connections spread
  unevenly: under light load one worker may take them all. CPU-bound
  handlers still scale, 2.8 times the throughput on 4 workers in our
  measurement (#375).
- **No worker init hook.** State that's expensive to build (preloaded
  fixtures, opcache warm-up) lives in your handler closure's by-value
  captures; transfer_obj clones it once per worker. If you need an
  explicit init step that runs *before* listeners come up, fall back
  to the manual pattern in
  [`examples/multi-worker-manual.php`](../examples/multi-worker-manual.php).

---

## 10. Where to look next

- [`examples/minimal-server.php`](../examples/minimal-server.php) — bench-grade single-handler.
- [`examples/demo-server.php`](../examples/demo-server.php) — routing-style dispatch.
- [`examples/multi-worker.php`](../examples/multi-worker.php) — built-in pool via `setWorkers()`.
- [`examples/multi-worker-manual.php`](../examples/multi-worker-manual.php) — manual `Async\ThreadPool` layout (per-worker init hook).
- [`docs/COMPRESSION.md`](COMPRESSION.md) — gzip pipeline, request and response.
- [`docs/RECOMMENDATIONS.md`](RECOMMENDATIONS.md) — backpressure, drain, kernel knobs.
- [`docs/CODING_STANDARDS.md`](CODING_STANDARDS.md) — internal conventions (only relevant if you're hacking the C core).
- [`FUTURES.md`](../FUTURES.md) — outstanding C-level features needed for HttpArena production tier.
