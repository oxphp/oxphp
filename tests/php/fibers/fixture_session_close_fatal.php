<?php

declare(strict_types=1);

// Inner self-request for the fibers/test_fatal_swallowed_by_session_destroy_*
// tests.
//
// Opens a session with a save handler whose close() fatals, and ends it with
// session_destroy(), which PHP runs that close() under a guard of its own in:
// the fatal stops there and the request goes on. Then parks until the test has
// done what it does meanwhile, or with ?polls=<n> for n looks at whether it has.
//
//   ?keep=1      has the worker hold an object made after that.
//   ?then=fatal  fatals once more after that, with nothing to catch it, beside
//                whatever the test made while this request was parked.
//   ?run=<id>    raises the error that a handler made by
//                OxphpErrorHandlerFatalProbe::handler() for that run fatals on,
//                in place of the fatal in close().
//   ?pair=1      sets an error handler ahead of each park and takes it off again.
//   ?within=1    has an error handler set none and take that back inside its call
//                after it, and raise another error there: says "heard again" if the
//                handler hears that one too.
//   ?at=flush    does it in an output handler called as the request ends, past
//                the request's own code, and does not park. With ?at=release, in
//                the destructor of an object the request left in $_GET.
//   ?rounds=<n>  does all of it n times, parking each time until the test has
//                let that round go.
//
// Marks "destroy_returned_<n>" ahead of each park and "left_the_park_<n>" past it:
// parked is the first without the second.

require_once __DIR__ . '/session_close_fatal_handler.php';

ini_set('display_errors', '0');

session_set_save_handler(new OxphpSessionCloseFatalHandler($_GET['run'] ?? null), false);

if (($_GET['at'] ?? '') === 'flush') {
    session_start();
    ob_start(static function (string $buffer): string {
        session_destroy();
        OxphpDestructProbe::mark('destroy_returned_1');

        return $buffer;
    });
    echo 'went on';

    return;
}

if (($_GET['at'] ?? '') === 'release') {
    // The response is under way by then, so no cookie can be sent.
    ini_set('session.use_cookies', '0');
    $_GET['late'] = new class () {
        public function __destruct()
        {
            session_start();
            session_destroy();
            OxphpDestructProbe::mark('destroy_returned_1');
        }
    };
    echo 'went on';

    return;
}

$polls = (int) ($_GET['polls'] ?? 300);
for ($round = 1, $rounds = (int) ($_GET['rounds'] ?? 1); $round <= $rounds; $round++) {
    session_start();
    session_destroy();
    if (isset($_GET['pair'])) {
        set_error_handler(static fn (): bool => true);
        restore_error_handler();
    }
    if (isset($_GET['within'])) {
        $calls = 0;
        set_error_handler(static function () use (&$calls): bool {
            if (++$calls === 1) {
                set_error_handler(null);
                restore_error_handler();
                trigger_error('raised inside the handler', E_USER_NOTICE);
            }

            return true;
        });
        trigger_error('heard', E_USER_NOTICE);
        restore_error_handler();
        echo $calls === 1 ? 'heard once ' : 'heard again ';
    }
    OxphpDestructProbe::mark("destroy_returned_$round");

    // Hooked: parks this request until the test lets it go on.
    for ($i = 0; $i < $polls && !OxphpDestructProbe::destructed("go_on_$round"); $i++) {
        usleep(10_000);
    }
    OxphpDestructProbe::mark("left_the_park_$round");
}

if (isset($_GET['keep'])) {
    OxphpDestructProbe::$kept = new OxphpDestructProbe('kept');
}

if (($_GET['then'] ?? '') === 'fatal') {
    oxphp_destruct_probe_fatal();
}

echo 'went on';
