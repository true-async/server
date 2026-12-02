--TEST--
StaticHandler::setSymlinkTargets(): a directory symlink may resolve into a named target outside the root (issue #459)
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
/* symlink() needs privilege on Windows, so the fixture cannot be built there. */
if (substr(PHP_OS, 0, 3) === 'WIN') die('skip symlink fixture needs POSIX symlink()');
?>
--FILE--
<?php
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use TrueAsync\StaticHandler;
use TrueAsync\StaticSymlinks;
use TrueAsync\HttpServerInvalidArgumentException;
use function Async\spawn;
use function Async\await;

/* The layout of Laravel's `php artisan storage:link`: public/storage points at a
 * directory outside the document root. Beside it, a link to a directory nobody
 * named, a link inside the target that leads further out, and a file link. */
$base = sys_get_temp_dir() . '/static-targets-' . getmypid() . '-' . bin2hex(random_bytes(4));
$public  = "$base/public";
$cached  = "$base/cached";
$owned   = "$base/owned";
$store   = "$base/store";
$other   = "$base/other";
$further = "$base/further";

foreach ([$public, $cached, $owned, $store, $other, $further] as $dir) {
    mkdir($dir, 0700, true);
}

file_put_contents("$store/a.txt", 'stored');
/* Above the 64 KiB inline-slurp threshold: the send_file engine serves it even on a
 * cache hit, where a small file is read inline. */
file_put_contents("$store/big.bin", str_repeat('B', 100000));
file_put_contents("$other/x.txt", 'other');
file_put_contents("$further/x.txt", 'further');
symlink($store, "$public/storage");
symlink($store, "$cached/storage");
symlink($store, "$owned/storage");
symlink($other, "$public/other");
symlink($further, "$store/evil");
symlink("$store/a.txt", "$public/link.txt");

register_shutdown_function(function () use ($base) {
    $rm = function ($p) use (&$rm) {
        if (is_link($p) || is_file($p)) { @unlink($p); return; }
        if (is_dir($p)) {
            foreach (scandir($p) as $e) {
                if ($e !== '.' && $e !== '..') { $rm("$p/$e"); }
            }
            @rmdir($p);
        }
    };
    $rm($base);
});

/* Every directory is checked as the root is, and the list is all or nothing. */
$refused = function (callable $call): string {
    try {
        $call();
        return 'accepted';
    } catch (HttpServerInvalidArgumentException $e) {
        return 'refused';
    }
};
echo 'whole volume: ', $refused(fn () => (new StaticHandler('/v/', $public))->setSymlinkTargets('/')), "\n";
echo 'missing: ', $refused(fn () => (new StaticHandler('/v/', $public))->setSymlinkTargets("$base/nope")), "\n";
echo 'empty: ', $refused(fn () => (new StaticHandler('/v/', $public))->setSymlinkTargets('')), "\n";
echo 'relative: ', $refused(fn () => (new StaticHandler('/v/', $public))->setSymlinkTargets('store')), "\n";
echo 'contains the root: ', $refused(fn () => (new StaticHandler('/v/', $public))->setSymlinkTargets($base)), "\n";
echo 'cleared: ', $refused(fn () => (new StaticHandler('/v/', $public))->setSymlinkTargets($store)->setSymlinkTargets()), "\n";

require_once __DIR__ . '/../_free_port.inc';

$port = tas_free_port();
$server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', $port));
$server->addStaticHandler(new StaticHandler('/plain/', $public));
$server->addStaticHandler((new StaticHandler('/t/', $public))->setSymlinkTargets($store));
$server->addStaticHandler((new StaticHandler('/f/', $public))
    ->setSymlinkPolicy(StaticSymlinks::FOLLOW)->setSymlinkTargets($store));
/* The open-file cache is one per server, keyed by path, and /c/ turns it on for every
 * mount: a path another mount already served is a hit, and skips the checks. So each
 * mount that must run its own checks has a root of its own, or is asked first. */
$server->addStaticHandler((new StaticHandler('/o/', $owned))
    ->setSymlinkPolicy(StaticSymlinks::OWNER_MATCH)->setSymlinkTargets($store));
$server->addStaticHandler((new StaticHandler('/c/', $cached))
    ->setSymlinkTargets($store)->setOpenFileCache(16, 60));

$client = spawn(function () use ($port, $server) {
    for ($i = 0; $i < 100; $i++) {
        $fp = @stream_socket_client("tcp://127.0.0.1:$port", $errno, $errstr, 0.05);
        if ($fp) { fclose($fp); break; }
        usleep(20000);
    }

    $get = function (string $path) use ($port): string {
        $fp = stream_socket_client("tcp://127.0.0.1:$port", $errno, $errstr, 2);
        stream_set_timeout($fp, 2);
        fwrite($fp, "GET $path HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
        $resp = '';
        while (!feof($fp)) {
            $chunk = fread($fp, 65536);
            if ($chunk === '' || $chunk === false) break;
            $resp .= $chunk;
        }
        fclose($fp);
        [$head, $body] = array_pad(explode("\r\n\r\n", $resp, 2), 2, '');
        $status = explode(' ', strtok($head, "\r\n"))[1] ?? '?';
        return $status === '200' ? "200 " . (strlen($body) > 20 ? strlen($body) . ' bytes' : $body) : $status;
    };

    echo 'no targets: ', $get('/plain/storage/a.txt'), "\n";
    echo 'named target: ', $get('/t/storage/a.txt'), "\n";
    echo 'named target, engine: ', $get('/t/storage/big.bin'), "\n";
    echo 'unnamed target: ', $get('/t/other/x.txt'), "\n";
    echo 'further out from the target: ', $get('/t/storage/evil/x.txt'), "\n";
    echo 'file link under REJECT: ', $get('/t/link.txt'), "\n";
    echo 'file link under FOLLOW: ', $get('/f/link.txt'), "\n";
    echo 'owner match: ', $get('/o/storage/a.txt'), "\n";
    echo 'cached, first: ', $get('/c/storage/a.txt'), "\n";
    echo 'cached, second: ', $get('/c/storage/a.txt'), "\n";

    $server->stop();
});

$server->start();
await($client);
echo "done\n";
--EXPECT--
whole volume: refused
missing: refused
empty: refused
relative: refused
contains the root: refused
cleared: accepted
no targets: 404
named target: 200 stored
named target, engine: 200 100000 bytes
unnamed target: 404
further out from the target: 404
file link under REJECT: 404
file link under FOLLOW: 200 stored
owner match: 200 stored
cached, first: 200 stored
cached, second: 200 stored
done
