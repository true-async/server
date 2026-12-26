<?php
/* For the tests of the exit status after a fatal error that a server has survived. Only a whole
 * process has one, so the test runs itself once more for each case. They wait for what has happened,
 * not for a time. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require_once __DIR__ . '/../_free_port.inc';

/* Prints what each case has printed and its exit status. The log of the server goes to stderr. */
function run_cases(array $cases): void
{
    global $argv;

    if (isset($argv[1])) {
        $cases[$argv[1]]();
        echo 'the script has ended';
        return;
    }

    foreach ($cases as $name => $case) {
        $command = escapeshellarg(PHP_BINARY) . ' ' . getenv('TEST_PHP_EXTRA_ARGS')
            . ' -d display_errors=0 -d log_errors=0 '
            . escapeshellarg($argv[0]) . ' ' . escapeshellarg($name);
        $errors = tmpfile();
        $process = proc_open($command, [1 => ['pipe', 'w'], 2 => $errors], $pipes);
        $output = stream_get_contents($pipes[1]);
        $status = proc_close($process);
        rewind($errors);
        $log = stream_get_contents($errors);
        $reported = (str_contains($log, 'zend_bailout in') ? ', survived' : '')
            . (str_contains($log, 'worker ended by a fatal error') ? ', a worker has ended' : '');
        echo "$name: $output; exit status $status$reported\n";
    }
}

function until(callable $condition): void
{
    $deadline = hrtime(true) + 30_000_000_000;

    while (!$condition()) {
        if (hrtime(true) > $deadline) {
            throw new RuntimeException('waited 30 s for nothing');
        }

        delay(2);
    }
}

function pass_memory_limit(): void
{
    $data = str_repeat('x', 60 * 1024 * 1024);
    echo strlen($data);
}

function fail_to_compile(): void
{
    eval('class Twice {}');
    eval('class Twice {}');
}

/* The errors above unwind the calls of the request. Any other fatal error, this one of an internal function, is a
 * bailout: it jumps out of them, and what they hold is not released. */
function fail_with_a_bailout(): void
{
    var_dump(new class { public function __debugInfo() { return 1; } });
}

/* The status code of the answer over HTTP/1. */
function get(int $port, string $path): string
{
    $client = stream_socket_client("tcp://127.0.0.1:$port");
    fwrite($client, "GET $path HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");

    return substr(stream_get_contents($client), 9, 3);
}

/* Runs a server until $client, which gets the port and the server, has returned. A request for
 * another path than /fail is answered with 200. */
function serve(callable $fail, callable $client, ?callable $configure = null, ?callable $prepare = null): void
{
    $port = tas_free_port();
    $config = (new HttpServerConfig())->addListener('127.0.0.1', $port);

    if ($configure !== null) {
        $configure($config);
    }

    $server = new HttpServer($config);
    $server->addHttpHandler(static function ($request, $response) use ($fail): void {
        if ($request->getPath() === '/fail') {
            $fail($request, $response);
        }

        $response->setBody('ok');
    });

    if ($prepare !== null) {
        $prepare($server);
    }

    spawn(static function () use ($server, $port, $client): void {
        until(static fn() => $server->isRunning());
        $client($port, $server);
        $server->stop();
    });

    $server->start();
    echo 'start() has returned, ';
}

/* One request fails, the next one is served. */
function fail_and_go_on(int $port): void
{
    echo get($port, '/fail'), ' ', get($port, '/'), ', ';
}
