<?php
/* For the tests of stop() in a scope around start() that is cancelled. They wait for what has happened,
 * not for a time. */

use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;

require_once __DIR__ . '/../_free_port.inc';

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

/* A server that notes what becomes of its requests: "began", "cancelled", "ended", "finally". */
final class DrainedServer
{
    /** @var array<string, list<string>> */
    public array $log = [];
    public HttpServer $server;
    public ?Async\Coroutine $start = null;
    public ?int $running_at_return = null;
    public readonly int $port;
    /** @var list<resource> */
    private array $clients = [];

    /* $handler gets the request, the response and a function that takes a note. */
    public function __construct(callable $handler, int $timeout, bool $request_scope = true)
    {
        $this->port = tas_free_port();
        $this->server = new HttpServer(
            (new HttpServerConfig())
                ->addListener('127.0.0.1', $this->port)
                ->setReadTimeout(60)
                ->setWriteTimeout(60)
                ->setShutdownTimeout($timeout)
                ->setRequestScope($request_scope)
        );

        $this->server->addHttpHandler(function ($request, $response) use ($handler): void {
            $path = $request->getPath();
            $this->run($path, fn() => $handler($request, $response, fn(string $what) => $this->note($path, $what)));
        });
    }

    public function note(string $name, string $what): void
    {
        $this->log[$name][] = $what;
    }

    /* Runs $body and notes how it ended. */
    public function run(string $name, callable $body): void
    {
        $this->note($name, 'began');

        try {
            $body();
            $this->note($name, 'ended');
        } catch (Async\AsyncCancellation $cancellation) {
            $this->note($name, 'cancelled');
            throw $cancellation;
        } finally {
            try {
                delay(5);
            } finally {
                /* A cancellation may come while this block waits. */
                $this->note($name, 'finally');
            }
        }
    }

    public function running(): int
    {
        return count(array_filter($this->log, static fn(array $log) => end($log) !== 'finally'));
    }

    public function start(Scope $around): void
    {
        $this->running_at_return = null;
        $this->start = $around->spawn(function (): void {
            try {
                $this->server->start();
            } finally {
                $this->running_at_return = $this->running();
            }
        });
        until(fn() => $this->server->isRunning());
    }

    /* Sends a request and waits until its handler has begun. */
    public function send(string $path): mixed
    {
        $this->clients[] = $client = stream_socket_client("tcp://127.0.0.1:$this->port");
        fwrite($client, "GET $path HTTP/1.1\r\nHost: x\r\n\r\n");
        until(fn() => isset($this->log[$path]));

        return $client;
    }

    /* stop() has been called, and start() waits for the requests. */
    public function stop(): void
    {
        $this->server->stop();
        until(fn() => !$this->server->isRunning());
        delay(20);
    }

    /* Waits for start() and prints what became of the requests. */
    public function report(): void
    {
        until(fn() => $this->running_at_return !== null);

        foreach ($this->log as $name => $log) {
            echo "  $name: ", implode(', ', $log), "\n";
        }

        echo "  start() has returned, requests still running: $this->running_at_return\n";
    }
}
