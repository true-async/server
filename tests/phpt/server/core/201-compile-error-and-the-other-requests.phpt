--TEST--
HttpServer: an error of the compiler in one request takes nothing from the others
--EXTENSIONS--
true_async_server
true_async
--INI--
opcache.enable=1
opcache.enable_cli=1
opcache.file_update_protection=0
opcache.revalidate_freq=0
--FILE--
<?php
/* The compiler and the tables of functions and classes are those of the whole worker. */

require __DIR__ . '/_exit_status.inc';

use Async\Channel;
use function Async\await;
use function Async\delay;
use function Async\spawn;

interface Shape { public function area(): int; }

/* A request to / works, with $good, while one to /fail fails. It tells $is_ready, and goes on when $go has a value. */
function serve_both(callable $good, callable $fail, ?callable $client = null): void
{
    $server = new TrueAsync\HttpServer((new TrueAsync\HttpServerConfig())->addListener('127.0.0.1', $port = tas_free_port()));
    $is_ready = new Channel(1);
    $go = new Channel(1);
    $server->addHttpHandler(static function ($request) use ($good, $fail, $is_ready, $go): void {
        $request->getPath() === '/fail' ? $fail($is_ready, $go) : $good($is_ready, $go);
    });
    $client ??= static function (int $port) use ($is_ready, $go): void {
        $good = spawn(static fn() => get($port, '/'));
        $is_ready->recv();
        echo get($port, '/fail'), ', ';
        $go->send(true);
        echo await($good), ' ';
    };
    spawn(static function () use ($server, $port, $client): void {
        until(static fn() => $server->isRunning());
        $client($port);
        $server->stop();
    });
    $server->start();
    echo 'start() has returned, ';
}

$autoload = static function (array $classes): void {
    spl_autoload_register(static function (string $class) use ($classes): void {
        ($classes[$class] ?? static fn() => null)();
    });
};
$cases = [];

/* The compiler was reset, and with it the checks that the other request had still to make: a crash. With an error in the
 * error handler before it the second one is a bailout. */
foreach ([
    '' => static fn() => eval('function broken() { break; }'),
    ', two errors' => static function (): void {
        set_error_handler(static fn() => trigger_error('mine', E_USER_ERROR));
        eval('function deprecated(int $a = null, $b) {} function broken() { break; }');
    },
] as $suffix => $fail) {
    $cases["a class whose types are being checked$suffix"] = static function () use ($autoload, $fail): void {
        $wait = null;
        $autoload(['Narrow' => static function () use (&$wait): void {
            $wait();
            eval('class Narrow extends Wide {}');
        }, 'Wide' => static fn() => eval('class Wide {}')]);
        serve_both(static function (Channel $is_ready, Channel $go) use (&$wait): void {
            $wait = static function () use ($is_ready, $go): void {
                $is_ready->send(true);
                $go->recv();
            };
            eval('class Maker { function make(): Wide {} } class NarrowMaker extends Maker { function make(): Narrow { return new Narrow(); } }');
            echo get_class((new NarrowMaker())->make()), ' ';
        }, $fail);
    };
}

/* The next class that was linked asked for what the checks of the failed one had still needed. */
foreach ([
    'compile error' => static fn() => eval('class First extends Base { function f() { break; } }'),
    'missing method' => static fn() => eval('if (true) { class First extends Base implements Shape {} }'),
    'E_USER_ERROR' => static fn() => trigger_error('mine', E_USER_ERROR),
    'bailout' => 'fail_with_a_bailout',
] as $name => $fail) {
    $cases["the class that is linked next, $name"] = static function () use ($autoload, $fail): void {
        $autoload([
            'First' => $fail,
            'Second' => static fn() => throw new LogicException('Second is of the failed request'),
            'Base' => static fn() => eval('class Base {}'),
            'Narrow' => static fn() => eval('class Narrow extends Wide {}'),
            'Wide' => static fn() => eval('class Wide {}'),
        ]);
        serve_both(static function (): void {
            eval('class Maker { function make(): Wide {} } class NarrowMaker extends Maker { function make(): Narrow { return new Narrow(); } }');
            echo get_class((new NarrowMaker())->make()), ' ';
        }, static fn() => eval('class A { function f(): Base {} function g(): Base {} } class B extends A { function f(): First {} function g(): Second {} }'),
        static function (int $port): void {
            echo get($port, '/fail'), ', ', get($port, '/'), ' ';
        });
    };
}

/* What a file has declared is there for the requests that have included it before. */
foreach (['' => false, ', opcache' => true] as $suffix => $is_opcache) {
    $cases["the functions and classes of a page$suffix"] = static function () use ($is_opcache): void {
        $is_opcache || ini_set('opcache.enable', 0);
        $file = sys_get_temp_dir() . '/async_server_201_' . getmypid();
        file_put_contents($file, '<?php
            if (!function_exists("page_title")) { function page_title() { return "title"; } }
            if (!class_exists("PageView")) { class PageView { function show() { return "shown"; } } }
            if ($is_broken) { class Broken implements Shape {} }');
        touch($file, time() - 100);
        serve_both(static function (Channel $is_ready, Channel $go) use ($file): void {
            $is_broken = false;
            include $file;
            $is_ready->send(true);
            $go->recv();
            echo page_title(), ' ', (new PageView())->show(), ' ';
            include $file;
        }, static function () use ($file): void {
            $is_broken = true;
            include $file;
        });
        unlink($file);
    };
}

/* A file with an error stayed open. */
$cases['open files'] = static function (): void {
    $file = sys_get_temp_dir() . '/async_server_201_' . getmypid();
    file_put_contents($file, '<?php class Broken { function f() { break; } }');
    $count = static fn() => is_dir('/proc/self/fd') ? count(scandir('/proc/self/fd')) : 0;
    serve_both(static function (): void {}, static fn() => include $file, static function (int $port) use ($count): void {
        get($port, '/fail');
        $before = $count();

        for ($i = 0; $i < 20; $i++) {
            $status = get($port, '/fail');
        }

        echo $status, $count() - $before < 5 ? '' : ' files stay open', ', ', get($port, '/'), ' ';
    });
    unlink($file);
};

run_cases($cases);
?>
--EXPECT--
a class whose types are being checked: 500, Narrow 200 start() has returned, the script has ended; exit status 0, survived
a class whose types are being checked, two errors: 500, Narrow 200 start() has returned, the script has ended; exit status 0, survived
the class that is linked next, compile error: 500, Narrow 200 start() has returned, the script has ended; exit status 0, survived
the class that is linked next, missing method: 500, Narrow 200 start() has returned, the script has ended; exit status 0, survived
the class that is linked next, E_USER_ERROR: 500, Narrow 200 start() has returned, the script has ended; exit status 0, survived
the class that is linked next, bailout: 500, Narrow 200 start() has returned, the script has ended; exit status 0, survived
the functions and classes of a page: 500, title shown 200 start() has returned, the script has ended; exit status 0, survived
the functions and classes of a page, opcache: 500, title shown 200 start() has returned, the script has ended; exit status 0, survived
open files: 500, 200 start() has returned, the script has ended; exit status 0, survived
