--TEST--
HttpServer: a SIGHUP that comes while a reload runs the bootloader is answered by one more reload
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (PHP_OS_FAMILY === 'Windows') die('skip SIGHUP');
if (!function_exists('posix_kill')) die('skip posix required');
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
/* The bootloader reads the code first and is then busy for a while, so the
 * second deploy always lands after the running reload has read the first. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();
$file = sys_get_temp_dir() . '/tas_two_deploys_' . getmypid();
$booting = $file . '.booting';
file_put_contents($file, 'v1');
file_put_contents($booting, '');

$config = (new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setReadTimeout(5)
    ->setWriteTimeout(5)
    ->setWorkers(2)
    ->enableReloadOnSignal()
    ->setBootloader(static function () use ($file, $booting): void {
        $code = file_get_contents($file);
        define('APP_VERSION', $code);
        file_put_contents($booting, "$code\n", FILE_APPEND | LOCK_EX);

        if ($code !== 'v1') {
            usleep(500000);
        }

        if ($code === 'broken') {
            throw new RuntimeException('bad deploy');
        }
    });

$server = new HttpServer($config);
$server->addHttpHandler(static function ($request, $response): void {
    $response->setStatusCode(200)->setBody(APP_VERSION);
});

// The workers print to stderr from their own threads: a line goes out whole.
$say = static function (string $line): void {
    echo ">> $line\n";
};

spawn(static function () use ($server, $port, $file, $booting, $say): void {
    // The versions the two workers booted last and answer with, once they are all $version.
    $settled = static function (string $version) use ($port, $booting): string {
        for ($i = 0; $i < 60; $i++) {
            $seen = array_slice(file($booting, FILE_IGNORE_NEW_LINES), -2);

            if (array_unique($seen) === [$version]) {
                for ($j = 0; $j < 10; $j++) {
                    $seen[] = (string) shell_exec("curl -s --max-time 2 http://127.0.0.1:$port/");
                }
            }

            $seen = array_values(array_unique($seen));

            if ($seen === [$version]) {
                break;
            }

            delay(100);
        }

        sort($seen);
        return implode(' ', $seen);
    };

    $deploy = static function (string $code) use ($file): void {
        file_put_contents($file, $code);
    };

    $signal = static function (): void {
        posix_kill(getmypid(), SIGHUP);
    };

    $booted = static function (string $code) use ($booting): void {
        for ($i = 0; $i < 500 && !str_contains(file_get_contents($booting), "$code\n"); $i++) {
            delay(10);
        }
    };

    $say('up: ' . $settled('v1'));

    $deploy('v2');
    $signal();
    $booted('v2');
    $deploy('v3');
    $signal();
    $say('two deploys: ' . $settled('v3'));

    $deploy('broken');
    $signal();
    $booted('broken');
    $deploy('v4');
    $signal();
    $say('a broken deploy and its fix: ' . $settled('v4'));

    $deploy('v5');
    $reload = spawn(static fn() => $server->reload());
    $booted('v5');
    $deploy('v6');
    $signal();
    $say('reload() returned ' . var_export(await($reload), true));
    $say('reload() and a signal: ' . $settled('v6'));

    unlink($file);
    unlink($booting);
    $server->stop();
});

$server->start();
echo ">> end\n";
?>
--EXPECTF--
%A>> up: v1
%A>> two deploys: v3
%A[true-async-server] reload failed, the workers go on as they are: RuntimeException: bad deploy
%A>> a broken deploy and its fix: v4
%A>> reload() returned true
%A>> reload() and a signal: v6
%A>> end%A
