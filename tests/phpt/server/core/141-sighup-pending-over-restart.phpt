--TEST--
HttpServer: a SIGHUP waiting for a reload() when the server is stopped does not outlive the next start()
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (PHP_OS_FAMILY === 'Windows') die('skip SIGHUP');
if (!function_exists('posix_kill')) die('skip posix required');
?>
--FILE--
<?php
/* The first run ends while the signal waits for the reload() of another caller;
 * the second begins at once and answers a signal of its own. The process has
 * to end after it. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();
$slow = sys_get_temp_dir() . '/tas_restart_' . getmypid();

$server = new HttpServer((new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setWorkers(2)
    ->setShutdownTimeout(1)
    ->enableReloadOnSignal()
    ->setBootloader(static function () use ($slow): void {
        if (is_file($slow)) {
            usleep(150000);
        }
    }));
$server->addHttpHandler(static function ($request, $response): void {
    $response->setStatusCode(200)->setBody('pong');
});

foreach ([1, 2] as $run) {
    spawn(static function () use ($server, $port, $slow, $run): void {
        for ($i = 0; $i < 200 && !($up = @stream_socket_client("tcp://127.0.0.1:$port")); $i++) {
            delay(20);
        }

        fclose($up);
        delay(200);

        if ($run === 1) {
            touch($slow);
            spawn(static function () use ($server): void {
                try {
                    $server->reload();
                } catch (Throwable) {
                }
            });
            delay(20);
            posix_kill(getmypid(), SIGHUP);
            delay(20);
        } else {
            posix_kill(getmypid(), SIGHUP);
            delay(700);
        }

        $server->stop();
    });

    $server->start();
    @unlink($slow);
    echo ">> run $run ended\n";
}
?>
--EXPECTREGEX--
(?!.*(?:process timed out|Termsig=)).*>> run 1 ended.*>> run 2 ended.*
