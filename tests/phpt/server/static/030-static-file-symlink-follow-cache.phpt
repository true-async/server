--TEST--
StaticHandler: a symlink to a file under FOLLOW is served again from the open-file cache
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (PHP_OS_FAMILY === 'Windows') die('skip symlink() needs a privilege on Windows');
?>
--FILE--
<?php
/* The second request for a small file takes the cached path, which opens the
 * file itself and then compares what it opened with what is at the path. Under
 * FOLLOW and OWNER_MATCH that is the target of the link, not the link. The link
 * that leads out of the root and the REJECT mount stay 404. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use TrueAsync\StaticHandler;
use TrueAsync\StaticSymlinks;
use function Async\spawn;
use function Async\await;

require_once __DIR__ . '/../_free_port.inc';

$tmp = __DIR__ . '/tmp-030';
$root = "$tmp/root";
@mkdir($root, 0700, true);
file_put_contents("$root/real.txt", 'REAL');
file_put_contents("$tmp/outside.txt", 'OUTSIDE');
symlink("$root/real.txt", "$root/link.txt");
symlink("$tmp/outside.txt", "$root/escape.txt");
register_shutdown_function(function () use ($tmp, $root) {
    foreach (["$root/link.txt", "$root/escape.txt", "$root/real.txt", "$tmp/outside.txt"] as $file) {
        @unlink($file);
    }
    @rmdir($root);
    @rmdir($tmp);
});

$policies = [
    'follow' => StaticSymlinks::FOLLOW,
    'owner'  => StaticSymlinks::OWNER_MATCH,
    'reject' => StaticSymlinks::REJECT,
];

/* The cache is shared by the mounts of a server, so each policy gets its own. */
foreach ($policies as $name => $policy) {
    $port = tas_free_port();
    $server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', $port));
    $server->addStaticHandler((new StaticHandler('/s/', $root))
        ->setSymlinkPolicy($policy)
        ->setOpenFileCache(16, 60));

    $client = spawn(function () use ($server, $port, $name) {
        usleep(50000);

        foreach (['link.txt', 'escape.txt', 'real.txt'] as $file) {
            echo "$name $file:";

            for ($i = 0; $i < 3; $i++) {
                $fp = stream_socket_client("tcp://127.0.0.1:$port", $errno, $errstr, 2);
                fwrite($fp, "GET /s/$file HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
                [$head, $body] = explode("\r\n\r\n", stream_get_contents($fp), 2);
                fclose($fp);
                echo ' ', substr($head, 9, 3), ' ', $body, $i < 2 ? ',' : "\n";
            }
        }

        $server->stop();
    });

    $server->start();
    await($client);
}
?>
--EXPECT--
follow link.txt: 200 REAL, 200 REAL, 200 REAL
follow escape.txt: 404 Not Found, 404 Not Found, 404 Not Found
follow real.txt: 200 REAL, 200 REAL, 200 REAL
owner link.txt: 200 REAL, 200 REAL, 200 REAL
owner escape.txt: 404 Not Found, 404 Not Found, 404 Not Found
owner real.txt: 200 REAL, 200 REAL, 200 REAL
reject link.txt: 404 Not Found, 404 Not Found, 404 Not Found
reject escape.txt: 404 Not Found, 404 Not Found, 404 Not Found
reject real.txt: 200 REAL, 200 REAL, 200 REAL
