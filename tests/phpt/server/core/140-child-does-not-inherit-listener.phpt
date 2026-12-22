--TEST--
HttpServer: a child process does not hold the address of a listener the workers share
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (PHP_OS_FAMILY === 'Windows') die('skip needs sleep');
?>
--ENV--
TRUE_ASYNC_SERVER_SHARED_LISTEN_FD=1
--FILE--
<?php
/* The child outlives the server; the address must be free all the same. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();
$path = sys_get_temp_dir() . '/tas_inherit_' . getmypid() . '.sock';

$server = new HttpServer((new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->addUnixListener($path)
    ->setWorkers(2));
$server->addHttpHandler(static function ($request, $response): void {
    $response->setStatusCode(200)->setBody('pong');
});

$child = null;

spawn(static function () use ($server, $port, $path, &$child): void {
    foreach (["tcp://127.0.0.1:$port", "unix://$path"] as $address) {
        for ($i = 0; $i < 100 && !($up = @stream_socket_client($address)); $i++) {
            delay(50);
        }

        echo '>> up: ', $up ? 'yes' : 'no', "\n";
        fclose($up);
    }

    $child = proc_open(['sleep', '30'], [], $pipes);
    delay(200);
    $server->stop();
});

$server->start();

echo '>> child runs: ', proc_get_status($child)['running'] ? 'yes' : 'no', "\n";
echo '>> address free: ', @stream_socket_server("tcp://127.0.0.1:$port") ? 'yes' : 'no', "\n";
proc_terminate($child, 9);
proc_close($child);
@unlink($path);
?>
--EXPECTF--
%A>> up: yes
%A>> up: yes
%A>> child runs: yes
%A>> address free: yes%A
