<?php

declare(strict_types=1);

// Inner self-request for fibers/test_error_handler_hears_after_a_fatal_while_recorded_errors_show.
//
// Includes a file whose compilation raises two deprecations and then fails. From
// PHP 8.5 the engine shows such kept errors ahead of the fatal, and displaying
// the first here runs an output handler that fatals itself — with ?pair=1 after it
// has set an error handler, raised an error it hears, and taken it off again. Where
// the handler parks, the file is one that raises and fails as its class is linked,
// since a request does not park in the middle of a compile.
//
//   ?goes=on     has it not fatal;
//   ?goes=parks  has it park until the test lets it go on, and not fatal, and send
//                the request the test has prepared, if any, right before a park;
//   ?goes=gone   has it park like that on a stream, with an error handler left set.
//                PHP then writes to a client that has gone, which ends the request
//                with no error reported. It sends the request prepared as it ends:
//                ?restores=1, which takes that handler off and raises "after".
//   ?caught=1    gives the file to opcache_compile_file(), where PHP catches the fatal
//                itself, then sets an error handler, takes it off and raises "caught".
//                PHP keeps the output of such a request off, so it leaves a mark.

require_once __DIR__ . '/destruct_probe.php';

if (isset($_GET['restores'])) {
    restore_error_handler();
    @trigger_error('after', E_USER_WARNING);
    echo 'restored';
    OxphpDestructProbe::nextIsOver();

    return;
}

OxphpDestructProbe::reset(['recorded_shown']);
$goes = (string) ($_GET['goes'] ?? '');
if ($goes === 'gone') {
    // Nothing is sent yet: a stream that has sent its headers is not watched for its
    // client leaving while it is parked.
    header('Content-Type: text/event-stream');
    register_shutdown_function(static function (): void {
        if ((error_get_last()['type'] ?? null) === E_DEPRECATED) {
            OxphpDestructProbe::mark('ended_by_write');
        }
        OxphpDestructProbe::sendNext();
    });
}
ini_set('display_errors', '1');
$parks = in_array($goes, ['parks', 'gone'], true);
ob_start(static function (string $buffer) use ($goes, $parks): string {
    if (!OxphpDestructProbe::destructed('recorded_shown') && str_contains($buffer, 'Deprecated')) {
        OxphpDestructProbe::mark('recorded_shown');
        if (isset($_GET['pair'])) {
            set_error_handler(static function (): bool {
                OxphpDestructProbe::mark('pair_heard');

                return true;
            });
            @trigger_error('raised in the pair', E_USER_WARNING);
            restore_error_handler();
        }
        if ($goes === 'gone') {
            set_error_handler(static fn (): bool => true);
        }
        for ($i = 0; $parks && $i < 300 && !OxphpDestructProbe::destructed('go_on_1'); $i++) {
            if ($goes === 'parks') {
                OxphpDestructProbe::sendNext();
            }
            usleep(10_000);
        }
        if ($goes === '') {
            oxphp_destruct_probe_fatal();
        }
    }

    return $buffer;
}, 1);

if (isset($_GET['caught'])) {
    opcache_compile_file(__DIR__ . '/recorded_error_then_fatal.inc.php');
    set_error_handler(static fn (): bool => true);
    restore_error_handler();
    @trigger_error('caught', E_USER_WARNING);
    OxphpDestructProbe::mark('went_on');

    return;
}

include __DIR__ . ($parks ? '/recorded_error_then_link_fatal.inc.php' : '/recorded_error_then_fatal.inc.php');

echo 'not reached';
