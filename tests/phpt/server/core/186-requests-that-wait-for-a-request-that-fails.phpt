--TEST--
HttpServer: a request that waits for what another one does goes on when a fatal error ends that one
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* PHP does some work once, and every other coroutine that needs it waits: the initializer of a lazy object, a file of
 * require_once, a missing class, a write to a stream. */

require __DIR__ . '/_exit_status.inc';

use function Async\await;
use function Async\spawn;

final class Lazy
{
    public string $value;
}

final class Works extends php_user_filter
{
    public function filter($in, $out, &$consumed, bool $closing): int
    {
        while ($bucket = stream_bucket_make_writeable($in)) {
            work();
            $consumed += $bucket->datalen;
            stream_bucket_append($out, $bucket);
        }

        return PSFS_PASS_ON;
    }
}

/* The first request fails in it as soon as the second one is there. */
function work(): void
{
    if (!$GLOBALS['is_second_there']) {
        until(static fn() => $GLOBALS['is_second_there']);
        $GLOBALS['fail']();
    }
}

function serve_two_requests(callable $use): void
{
    $GLOBALS['fail'] ??= 'fail_to_compile';
    $GLOBALS['is_second_there'] = false;
    $is_first_there = false;
    serve(static function ($request) use ($use, &$is_first_there): void {
        $is_first_there = true;
        $GLOBALS['is_second_there'] = (bool) $request->getQueryParam('second');
        echo $use(), ' ';
    }, static function (int $port) use (&$is_first_there): void {
        $first = spawn(static fn() => get($port, '/fail'));
        until(static function () use (&$is_first_there): bool {
            return $is_first_there;
        });
        echo get($port, '/fail?second=1'), ', the first one ', await($first), ', ';
    });
}

$cases = [
    'lazy object' => static function (): void {
        $object = (new ReflectionClass(Lazy::class))->newLazyGhost(static function (Lazy $object): void {
            work();
            $object->value = 'initialized';
        });
        serve_two_requests(static fn() => $object->value);
    },
    'require_once' => static function (): void {
        $file = __DIR__ . '/186.' . getmypid() . '.inc';
        file_put_contents($file, '<?php work();');
        /* The file counts as included then, as after an exception. */
        serve_two_requests(static fn() => (require_once $file) ? 'included' : 'not included');
        unlink($file);
    },
    'autoloader' => static function (): void {
        spl_autoload_register(static function (string $class): void {
            work();
            eval("class $class {}");
        });
        serve_two_requests(static fn() => class_exists('Missing') ? 'declared' : 'missing');
    },
    'unserialize_callback_func' => static function (): void {
        eval('function declare_class(string $class): void { work(); class_exists($class, false) || eval("class $class {}"); }');
        ini_set('unserialize_callback_func', 'declare_class');
        serve_two_requests(static fn() => get_class(unserialize('O:7:"Missing":0:{}')));
    },
    'write to a stream' => static function (): void {
        stream_filter_register('works', 'Works');
        $stream = fopen('php://temp', 'w+');
        stream_filter_append($stream, 'works', STREAM_FILTER_WRITE);
        serve_two_requests(static fn() => fwrite($stream, 'text'));
    },
];

/* What waits is woken in another way after a bailout: no call of the first request returns. */
foreach ($cases as $name => $case) {
    $cases["$name, bailout"] = static function () use ($case): void {
        $GLOBALS['fail'] = 'fail_with_a_bailout';
        $case();
    };
}

run_cases($cases);
?>
--EXPECT--
lazy object: initialized 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
require_once: included 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
autoloader: declared 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
unserialize_callback_func: Missing 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
write to a stream: 4 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
lazy object, bailout: initialized 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
require_once, bailout: included 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
autoloader, bailout: declared 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
unserialize_callback_func, bailout: Missing 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
write to a stream, bailout: 4 200, the first one 500, start() has returned, the script has ended; exit status 0, survived
