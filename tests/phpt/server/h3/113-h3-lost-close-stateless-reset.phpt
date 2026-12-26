--TEST--
HttpServer: HTTP/3 stateless reset ends a client that lost the CONNECTION_CLOSE
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
require __DIR__ . '/_h3_skipif.inc';
$n = PHP_OS_FAMILY === 'Windows'
    ? (int) getenv('NUMBER_OF_PROCESSORS')
    : (int) @shell_exec('nproc 2>/dev/null');
if ($n < 2) die('skip migration-storm guard exercised under the reactor pool (>=2 cores)');
h3_skipif(['openssl_cli' => true, 'h3client' => true]);
?>
--ENV--
TRUE_ASYNC_SERVER_REACTOR_POOL=1
PHP_HTTP3_DISABLE_RETRY=1
--FILE--
<?php
/* The migration-storm guard sheds a connection with one CONNECTION_CLOSE and
 * forgets it. When that datagram is lost, the client retransmits its request
 * and gets a stateless reset. It accepts the reset only if it knows the token
 * of the CID it uses: the handshake CID, whose token travels in the
 * stateless_reset_token transport parameter (RFC 9000 §10.3, §18.2). Without
 * that parameter the client waits for its deadline.
 *
 * The client rebinds before every request, the 9th rebind passes the cap of 8,
 * and the client drops the first datagram after it: the CONNECTION_CLOSE. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\spawn;

require __DIR__ . '/_h3_skipif.inc';

$tmp = __DIR__ . '/tmp-113';
@mkdir($tmp, 0700, true);
$cert = $tmp . '/cert.pem';
$key  = $tmp . '/key.pem';
if (!h3_gen_cert($key, $cert)) { echo "cert gen failed\n"; exit(1); }
register_shutdown_function(function () use ($tmp, $cert, $key) {
    @unlink($cert); @unlink($key); @rmdir($tmp);
});

require_once __DIR__ . '/../_free_port.inc';

$port = tas_free_port_span(2);
$config = (new HttpServerConfig())
    ->addListener('127.0.0.1', $port + 1)   /* TCP listener required by start() */
    ->addHttp3Listener('127.0.0.1', $port)
    ->setCertificate($cert)->setPrivateKey($key)
    ->setWorkers(2);
$server = new HttpServer($config);
$server->addHttpHandler(function ($req, $res) {
    $res->setStatusCode(200)->setBody('steer-ok');
});

$client_bin = __DIR__ . '/../../../h3client/h3client';

spawn(function () use ($server, $port, $client_bin) {
    /* Reactors + workers need a moment to thread up and bind. */
    usleep(700000);

    $cmd = sprintf(
        'H3CLIENT_REQUEST_COUNT=16 H3CLIENT_MIGRATE_AFTER=1 H3CLIENT_LOSE_AFTER_MIGRATION=9 '
        . 'H3CLIENT_DEADLINE_MS=6000 %s 127.0.0.1 %d / GET 2>&1',
        escapeshellarg($client_bin), $port);

    $t0  = hrtime(true);
    $out = shell_exec($cmd) ?? '';
    $elapsed = (hrtime(true) - $t0) / 1e9;

    /* The reactor counts a reset after it has sent it, so the client can be
     * gone before the counter moves. */
    for ($i = 0; $i < 100; $i++) {
        $shed = 0;
        $resets = 0;
        foreach ($server->getHttp3Stats() as $st) {
            $shed   += (int)($st['quic_migration_storm_shed'] ?? 0);
            $resets += (int)($st['quic_stateless_reset_sent'] ?? 0);
        }
        if ($resets >= 1) break;
        usleep(10000);
    }

    echo "close_lost=", substr_count($out, 'LOST len='), "\n";
    echo "shed=", $shed, "\n";
    echo "reset_sent_ge1=", ($resets >= 1 ? 1 : 0), "\n";
    echo "reset_accepted=", ($elapsed < 4.0 ? 1 : 0), "\n";

    $server->stop();
});

$server->start();
?>
--EXPECTF--
%Aclose_lost=1
shed=1
reset_sent_ge1=1
reset_accepted=1
%A
