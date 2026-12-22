--TEST--
HttpServer: a reload whose bootloader fails leaves the old workers serving, from reload() and from SIGHUP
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
/* Before, the workers were told to leave first: the replacement that died in
 * its bootloader closed the pool, start() returned and the exit code was 0. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();
$file = sys_get_temp_dir() . '/tas_bad_deploy_' . getmypid();
$tried = $file . '.tried';
$booted = $file . '.booted';
file_put_contents($booted, '');
file_put_contents($file, 'v1');

$config = (new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setReadTimeout(5)
    ->setWriteTimeout(5)
    ->setWorkers(2)
    ->enableReloadOnSignal()
    ->setBootloader(static function () use ($file, $tried, $booted): void {
        $code = file_get_contents($file);

        if ($code !== 'v1' && $code !== 'v2') {
            file_put_contents($tried, 'x', FILE_APPEND | LOCK_EX);
        }

        match ($code) {
            'throw' => throw new RuntimeException('bad deploy'),
            'class' => eval('class ConfigError extends Exception {} throw new ConfigError("no dsn");'),
            'exit' => exit(1),
            'fatal' => eval('class Broken { abstract function missing(); }'),
            default => null,
        };

        define('APP_VERSION', $code);
        file_put_contents($booted, 'x', FILE_APPEND | LOCK_EX);
    });

$server = new HttpServer($config);
$server->addHttpHandler(static function ($request, $response): void {
    $response->setStatusCode(200)->setBody(APP_VERSION);
});

// The workers print to stderr from their own threads: a line goes out whole.
$say = static function (string $line): void {
    echo ">> $line\n";
};

spawn(static function () use ($server, $port, $file, $tried, $booted, $say): void {
    $get = static fn(): string => (string) shell_exec("curl -s --max-time 2 http://127.0.0.1:$port/");
    $wait = static function (string $version) use ($get): string {
        for ($i = 0; $i < 100 && ($answer = $get()) !== $version; $i++) {
            delay(100);
        }

        return $answer;
    };

    // Both workers have read the file before it changes.
    for ($i = 0; $i < 200 && strlen(file_get_contents($booted)) < 2; $i++) {
        delay(50);
    }

    $say('up: ' . $wait('v1'));

    foreach (['throw', 'class', 'exit', 'fatal'] as $code) {
        file_put_contents($file, $code);

        try {
            $say('reload() returned ' . var_export($server->reload(), true));
        } catch (Throwable $e) {
            $say("$code: " . get_class($e) . ': ' . $e->getMessage());
        }

        $answers = array_unique(array_map(static fn() => $get(), range(1, 10)));
        $say('served: ' . implode(' ', $answers));
    }

    file_put_contents($file, 'throw');
    @unlink($tried);
    posix_kill(getmypid(), SIGHUP);

    for ($i = 0; $i < 100 && !is_file($tried); $i++) {
        delay(50);
    }

    delay(300);
    $say('served after SIGHUP: ' . $get());

    file_put_contents($file, 'v2');
    $reloaded = var_export($server->reload(), true);
    $say("good code: $reloaded, served: " . $wait('v2'));

    unlink($file);
    unlink($tried);
    unlink($booted);
    $server->stop();
});

$server->start();
echo ">> end\n";
?>
--EXPECTF--
%A>> up: v1
%A>> throw: RuntimeException: bad deploy
%A>> served: v1
%A>> class: Async\ThreadTransferException: ConfigError: no dsn
%A>> served: v1
%A>> exit: Async\ThreadTransferException: ThreadPool worker terminated via exit()
%A>> served: v1
%A>> fatal: Async\ThreadTransferException: Class Broken %s
%A>> served: v1
%A[true-async-server] reload failed, the workers go on as they are: RuntimeException: bad deploy
%A>> served after SIGHUP: v1
%A>> good code: true, served: v2
%A>> end%A
