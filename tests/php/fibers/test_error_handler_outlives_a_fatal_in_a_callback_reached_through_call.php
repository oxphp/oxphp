<?php

declare(strict_types=1);

// A fatal in code reached through __call() or __callStatic() that PHP calls from
// C, in the place a call of the error handler had and from the function that
// raised the error the handler heard, leaves the worker's handler as it was. The
// server reads such a frame as the handler's call still running only when it has
// the message of that error, and while the handler does not stand, which PHP has it
// do again once the call returns. Read as running, the fatal would have the server
// give back a reference the handler's call had already given back, and the handler
// would be freed while it stands. The first six forms call other code than the
// handler, the rest the handler itself:
//
//   (none)    a Closure, and a usort() comparator reached through __call();
//   ?object=1 [$object, 'stream_open'], and the stream_open() of a stream
//             wrapper of the same class, which is another object;
//   ?same=1   [Class, 'stream_open'], and that wrapper's stream_open(), on an
//             object of Class rather than on the class;
//   ?class=1  [Other, 'stream_open'], and Class::stream_open() called statically,
//             through __callStatic(), with four arguments;
//   ?name=1   [Class, 'stream_opened'], and that same static call;
//   ?args=1   [Class, 'compare'], and that comparator, which gets two arguments;
//   ?own=1    [Class, 'stream_open'], and that same static call;
//   ?replaced=1 the same, but the handler has set another in its place, so that it
//             does not stand again: the message alone tells the call;
//   ?reused=1 [Class, 'stream_open'], replaced as well, and that wrapper's
//             stream_open(), with a mode as long as the message was: PHP makes a
//             string of it for the call, in the memory the message had if nothing
//             holds that;
//   ?method=1 [Class, 'hear'], a method the class has, and a call of it: only the
//             handler standing again tells that;
//   ?nested=1 the same, but the callback raises an error, and the fatal is in the
//             handler called for that, so that no handler stands by then;
//   ?method_replaced=1, ?nested_replaced=1 those two with the handler having set
//             another in its place, so that it does not stand again: the message
//             alone tells the call, and only while a handler stands.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/error_handler_magic_probe.php';

$form = 'closure';
foreach (['object', 'same', 'class', 'name', 'args', 'own', 'replaced', 'reused', 'method', 'nested', 'method_replaced', 'nested_replaced'] as $name) {
    if (isset($_GET[$name])) {
        $form = $name;
    }
}
$t = new TestCase('error_handler_outlives_a_fatal_in_a_callback_reached_through_call' . ($form !== 'closure' ? "_$form" : ''), 'fibers');
$run = bin2hex(random_bytes(4));

// Built at run time: a literal array has no reference count to lose.
$handler = match ($form) {
    'closure' => static function (int $severity, string $message): bool {
        OxphpErrorHandlerMagic::$heard[] = "closure:$message";

        return true;
    },
    'object' => [new OxphpErrorHandlerMagic(), strtolower('STREAM_OPEN')],
    'same', 'own', 'replaced', 'reused' => [OxphpErrorHandlerMagic::class, strtolower('STREAM_OPEN')],
    'class' => [OxphpErrorHandlerMagicOther::class, strtolower('STREAM_OPEN')],
    'name' => [OxphpErrorHandlerMagic::class, strtolower('STREAM_OPENED')],
    'args' => [OxphpErrorHandlerMagic::class, strtolower('COMPARE')],
    'method', 'nested', 'method_replaced', 'nested_replaced' => [OxphpErrorHandlerMagic::class, strtolower('HEAR')],
};
$query = match ($form) {
    'closure', 'args' => 'via=usort',
    'object', 'same', 'reused' => 'via=open',
    default => 'via=self',
};
$query .= match ($form) {
    'args' => '&static=1',
    'reused' => '&mode=as_the_message',
    'method', 'method_replaced' => '&name=hear',
    'nested', 'nested_replaced' => '&name=hear&path=raises',
    default => '',
};

$prefix = match ($form) {
    'closure' => 'closure',
    'class' => 'other-stream_open',
    default => $handler[1],
};
$raised = match (true) {
    str_starts_with($query, 'via=open') => 'Failed to open stream',
    str_starts_with($query, 'via=self') => 'Use of "self" in callables is deprecated',
    default => 'Returning bool from comparison function is deprecated',
};

$replaced = $form === 'reused' || str_ends_with($form, 'replaced');

OxphpErrorHandlerMagic::$heard = [];
OxphpErrorHandlerMagic::$next = $replaced ? static function (int $severity, string $message): bool {
    if ($message === 'raised in the callback') {
        oxphp_destruct_probe_fatal();
    }

    return true;
} : null;
// The last error raised before the callback: a method the class has is looked up once.
OxphpErrorHandlerMagic::$nextAt = $form === 'replaced' ? 2 : 1;
set_error_handler($handler);
$before = OxphpErrorHandlerMagic::references($handler);
$body = fiber_inner_request("/tests/fibers/fixture_error_handler_callback_fatal.php?$query&run=$run", 10.0);
$after = OxphpErrorHandlerMagic::references($handler);
$heardInner = OxphpErrorHandlerMagic::$heard;
OxphpErrorHandlerMagic::$next = null;
OxphpErrorHandlerMagic::$heard = [];
trigger_error("after-$run", E_USER_WARNING);
$heardAfter = OxphpErrorHandlerMagic::$heard;
restore_error_handler();

$t->assertContains('premise: the inner request fataled in the callback', $body, 'OxphpDestructProbeFatal');
$t->assertNotContains('premise: and went no further', $body, 'not reached');
// array_map() raises its deprecation twice: once for its argument, and once
// more as it calls, where PHP looks the callable up again.
$t->assertTrue('premise: the handler heard what was raised before the callback, and returned', $heardInner !== []);
$t->assertSame(
    'premise: all of it raised by the function that then called the callback',
    array_values(array_filter($heardInner, static fn (string $heard): bool => !str_starts_with($heard, "$prefix:") || !str_contains($heard, $raised))),
    [],
);
if ($replaced) {
    $t->assertSame('premise: the handler heard the last of it as it set the next', count($heardInner), OxphpErrorHandlerMagic::$nextAt);
    $t->assertSame('the handler loses the reference of its place on the thread and no other', $after, $before - 1);
} else {
    $t->assertSame("the handler's references are what they were", $after, $before);
    $t->assertSame('and it hears the next error', $heardAfter, ["$prefix:after-$run"]);
}

$t->done();
