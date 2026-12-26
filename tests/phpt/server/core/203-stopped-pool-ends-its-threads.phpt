--TEST--
HttpServer: the worker threads of a server end when it is stopped, not with the process
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!PHP_ZTS) die('skip ZTS required');
?>
--FILE--
<?php
/* The workers waited for the next task of a pool that nobody closed, so every
 * start() left its threads behind, each with a reactor of its own. A shutdown
 * function that a bootloader registers runs when its thread ends. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';

$port = tas_free_port();
$ended = sys_get_temp_dir() . '/tas_ended_' . getmypid();
file_put_contents($ended, '');

$server = new HttpServer((new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setWorkers(2)
    ->setBootloader(static function () use ($ended): void {
        register_shutdown_function(static function () use ($ended): void {
            file_put_contents($ended, 'x', FILE_APPEND);
        });
    }));
$server->addHttpHandler(static fn($request, $response) => $response->setBody('pong'));

foreach ([1, 2] as $run) {
    spawn(static function () use ($server, $port): void {
        for ($i = 0; $i < 500 && !($client = @stream_socket_client("tcp://127.0.0.1:$port")); $i++) {
            delay(20);
        }

        fclose($client);
        $server->stop();
    });

    $server->start();

    for ($i = 0; $i < 500 && strlen(file_get_contents($ended)) < 2 * $run; $i++) {
        delay(20);
    }

    echo "run $run: ", strlen(file_get_contents($ended)), " threads have ended\n";
}

unlink($ended);
?>
--EXPECTF--
%Arun 1: 2 threads have ended
%Arun 2: 4 threads have ended
