--TEST--
HttpServer: reload() cancelled while the bootloader is tried leaves the server up; stop() at that moment ends it
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
ob_start();
(new ReflectionExtension('true_async'))->info();
if (!preg_match('/ABI => TrueAsync ABI v([\d.]+)/', ob_get_clean(), $abi) || version_compare($abi[1], '0.29.0', '<')) {
    die('skip needs ThreadPool reload_ex(), TrueAsync ABI 0.29');
}
exec('curl --version 2>&1', $out, $rc);
if ($rc !== 0) die('skip curl CLI not available');
?>
--FILE--
<?php
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();
$slow = sys_get_temp_dir() . '/tas_slow_boot_' . getmypid();
@unlink($slow);

$config = (new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setReadTimeout(5)
    ->setWriteTimeout(5)
    ->setWorkers(2)
    ->setBootloader(static function () use ($slow): void {
        if (is_file($slow)) {
            usleep(800_000);
        }
    });

$server = new HttpServer($config);
$server->addHttpHandler(static function ($request, $response): void {
    $response->setStatusCode(200)->setBody('pong');
});

$say = static function (string $line): void {
    echo ">> $line\n";
};

$client = spawn(static function () use ($server, $port, $slow, $say): void {
    $get = static fn(): string => (string) shell_exec("curl -s --max-time 2 http://127.0.0.1:$port/");
    $reload = static function () use ($server): string {
        try {
            return 'returned ' . var_export($server->reload(), true);
        } catch (Throwable $e) {
            return 'threw ' . get_class($e);
        }
    };

    for ($i = 0; $i < 100 && $get() !== 'pong'; $i++) {
        delay(100);
    }

    touch($slow);
    $cancelled = spawn($reload);
    delay(200);
    $say('second reload() ' . $reload());
    $cancelled->cancel();
    $say('cancelled reload() ' . await($cancelled));
    $say('served: ' . $get());

    $stopped = spawn($reload);
    delay(200);
    $server->stop();
    $say('reload() met by stop() ' . await($stopped));
    unlink($slow);
});

$server->start();
await($client);
$say('end');
?>
--EXPECTF--
%A>> second reload() returned false
%A>> cancelled reload() threw Async\AsyncCancellation
%A>> served: pong
%A>> reload() met by stop() returned false
%A>> end%A
