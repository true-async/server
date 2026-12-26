--TEST--
HttpServer: an allocation of more than twice memory_limit fails its request, not the process, unless the script has set the hard limit
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (getenv('USE_ZEND_ALLOC') === '0') die('skip Zend MM disabled');
?>
--INI--
memory_limit=32M
--FILE--
<?php
/* PHP ends the process at the hard limit, by default twice memory_limit, with exit code 137. */

require __DIR__ . '/_exit_status.inc';

$pass_twice_the_limit = static function (): void {
    $part = str_repeat('x', 15 * 1024 * 1024);
    $data = "$part$part$part$part";
};

run_cases([
    'string of 60 MB' => static fn() => serve($pass_twice_the_limit, 'fail_and_go_on'),
    'string of 60 MB in a Fiber' => static fn() => serve(
        static fn() => (new Fiber($pass_twice_the_limit))->start(),
        'fail_and_go_on',
    ),
    'set by the script' => static function (): void {
        ini_set('memory_hard_limit_percent', '300');
        serve(static function (): void {
            echo ini_get('memory_hard_limit_percent'), '% ';
        }, 'fail_and_go_on');
    },
]);
?>
--EXPECT--
string of 60 MB: 500 200, start() has returned, the script has ended; exit status 0, survived
string of 60 MB in a Fiber: 500 200, start() has returned, the script has ended; exit status 0, survived
set by the script: 300% 200 200, start() has returned, the script has ended; exit status 0
