<?php

declare(strict_types=1);

// A fatal raised from a warning the engine gives while it passes an argument,
// before it has stored it: about an undefined variable (?send=undefined), or
// about a value that has to be passed by reference, of an array's named key
// (?send=array, and ?send=array-collected for one a variadic collects, with no other
// argument passed). ?send=named passes the undefined variable by name to a closure of
// evaluated code, where the engine keeps no note of the parameter it found. The argument
// stored ahead of it is the probe's $kept object, which the call does own. The slot of
// the warned one still holds what the stack held there: the $held object the previous
// call at the same place was passed, a reference it has already given back.
//
// With &from=local the handler of that warning returns, and what fatals is the
// destructor of an object it had in a variable; with &from=generator, the `finally`
// block of a generator it had there.
//
// ?send=traced warns about an undefined variable passed to a call nested in
// the arguments of another, in a loop the tracing JIT has compiled by the time
// the warning fatals. The compiled loop links the inner call to the frame only
// when it makes it, so the frame names the outer one as the call it was
// passing arguments to. The outer call's second slot holds the $held object
// the inner call returned on the previous turn, which the outer call has
// already given back.
//
// ?send=traced-kept is the same loop with $kept passed ahead in both calls.
//
// Some arguments are stored by the time of the warning, $kept among them: a value
// passed where a variable is expected (?send=value, and ?send=value-internal for
// a function known as the call is compiled); one a named argument left a gap
// before, which the undefined variable fills (?send=gap); one followed by a
// named argument a variadic collects (?send=collected, and ?send=collected-rest for
// one the variadic has collected too); one an array holds ahead of the value that has
// to be passed by reference (?send=array-list), or that is not passed by reference
// itself (?send=array-gap); and one unpacked from a Traversable into a by-reference
// parameter (?send=unpack). ?send=iterated unpacks $kept from an iterator that fatals
// as it goes on to the next value.
//
// ?send=reported and ?send=reported-method pass $kept to a deprecated function,
// which is reported once the call is ready and before it is made.
//
// ?send=generator passes $kept from a generator, ?send=generator-loop holds it as
// the subject of a loop in one, and ?send=generator-delegating has passed it to a
// call that waits for what the generator yields from.
//
// ?send=autoload fatals in the autoloader of a class instantiated as the second
// argument, from the opcode that begins the constructor call: the call taking
// $kept is open, the constructor call is not.
//
// ?send=jump runs out of its time limit instead, noticed on a jump to the opcode that
// passes the argument, which has not run yet: the null-safe call it would pass the
// result of is skipped. Its slot too holds what the previous call was passed.
// See test_fatal_in_an_argument_warning_leaves_its_slot_alone.php.

require_once __DIR__ . '/../engine_fatal.php';
require_once __DIR__ . '/argument_probe.php';
require_once __DIR__ . '/fixture_trampoline_time_limit.php';

OxphpArgumentProbe::$held ??= new stdClass();
OxphpArgumentProbe::$kept ??= new stdClass();

$send = (string) ($_GET['send'] ?? 'undefined');

// Warnings let through before the one that fatals: enough turns of the loop
// for the JIT to compile it and run it compiled.
$quiet = str_starts_with($send, 'traced') ? 1000 : 0;

$from = (string) ($_GET['from'] ?? 'handler');

set_error_handler(static function () use (&$quiet, $from): bool {
    if ($quiet-- > 0) {
        return true;
    }
    if ($from === 'handler') {
        engine_fatal('OxphpArgumentWarningFatal');
    }
    $local = $from === 'local' ? new OxphpArgumentFatalDestructor() : oxphp_argument_fatal_generator();
    $from === 'generator' && $local->current();
    return true;
}, E_ALL);
spl_autoload_register('oxphp_argument_autoload');

(static function (string $send): void {
    $k = OxphpArgumentProbe::$kept;
    // In a variable, not a temporary: the operand of the operation that fatals
    // is not released, and an array holding $kept there would keep it counted.
    $args = match ($send) {
        'array' => [$k, 'a' => 1],
        'array-list' => [$k, 1],
        'array-gap' => ['b' => $k, 'a' => 1],
        'array-collected' => ['a' => 1],
        'named' => eval('return static function (mixed $k, mixed $a): void {};'),
        'unpack' => new ArrayIterator(['a' => 1]),
        'iterated' => new OxphpArgumentFatalIterator(),
        default => null,
    };
    $o = OxphpArgumentProbe::$held;
    OxphpArgumentProbe::take2($k, $o);
    match ($send) {
        'array', 'array-list' => call_user_func_array([OxphpArgumentProbe::class, 'takeRef2'], $args),
        'array-gap' => call_user_func_array([OxphpArgumentProbe::class, 'takeRefFirst'], $args),
        'array-collected' => call_user_func_array([OxphpArgumentProbe::class, 'takeRestRef'], $args),
        'named' => $args($k, a: $undefined),
        'unpack' => OxphpArgumentProbe::takeRef2($k, ...$args),
        'iterated' => OxphpArgumentProbe::take2(...$args),
        'traced' => (static function (): void {
            for ($i = 0; $i < 2000; $i++) {
                oxphp_argument_outer(1, oxphp_argument_inner(2, 3, $undefined));
            }
        })(),
        'traced-kept' => (static function (object $k): void {
            for ($i = 0; $i < 2000; $i++) {
                oxphp_argument_outer($k, oxphp_argument_inner($k, 3, $undefined));
            }
        })($k),
        'value' => OxphpArgumentProbe::takeRef2(1, oxphp_argument_value($k)),
        'value-internal' => array_pop(oxphp_argument_value([$k])),
        'gap' => OxphpArgumentProbe::take3(c: $k, a: $undefined),
        'collected' => OxphpArgumentProbe::takeRest($k, x: $undefined),
        'collected-rest' => OxphpArgumentProbe::takeRest(1, $k, x: $undefined),
        'reported' => oxphp_argument_old($k),
        'reported-method' => OxphpArgumentProbe::takeOld($k),
        'generator' => iterator_count(oxphp_argument_generator($k)),
        'generator-loop' => iterator_count(oxphp_argument_generator_loop($k)),
        'generator-delegating' => iterator_count(oxphp_argument_generator_delegating($k)),
        'jump' => (static function (object $o): void {
            $levels = oxphp_trampoline_levels();
            $a = oxphp_trampoline_tree($levels);
            $b = oxphp_trampoline_tree($levels);
            $probe = new OxphpArgumentProbe();
            $none = null;
            set_time_limit(1);
            OxphpArgumentProbe::take($o);
            $same = $a == $b;
            $probe->take($none?->getId());
        })($o),
        'autoload' => OxphpArgumentProbe::take2($k, new OxphpArgumentUnloaded()),
        default => OxphpArgumentProbe::take2($k, $undefined),
    };
})($send);

echo "NOT-REACHED\n";
