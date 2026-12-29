<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/error_mode_probe.php';

// A park inside a call of an error handler lends the worker the handler that
// will stand once the call returns: the one it was made with, unless the call
// changes it. PHP runs a handler it reaches through __call() or __callStatic()
// in the frame of the call, with the method's name and its arguments, and that
// call is lent its handler as any other. The other request's handler here,
// inside its own call, puts back the handler under it and installs one PHP
// reaches through __call() — [$object, method] — or, with ?static=1 and
// ?string=1, through __callStatic(), as [Class, method] and "Class::method".
// With ?alias=1, ?self=1 and ?parent=1 the class goes by another name than its
// own, and with ?this=1 PHP calls [Class, method] on the object whose method
// raised the error, through __call().
// That one then hears an error raised there and parks. Once both calls return,
// the one installed inside stands, and that is the one lent meanwhile, not the
// outer one, which the request has removed.

$form = 'object';
foreach (['static', 'string', 'alias', 'self', 'parent', 'this'] as $name) {
    if (isset($_GET[$name])) {
        $form = $name;
    }
}
$run = bin2hex(random_bytes(4));
$in = static fn (): bool => OxphpErrorModeProbe::$inWindow["via-call-$run"] ?? false;

$parked = OxphpErrorModeProbe::send("mode=via-call&form=$form&run=$run", 'fixture_error_handler_park.php');
for ($i = 0; $i < 100 && !$in(); $i++) {
    usleep(20_000);
}
$before = $in();
// Read without changing it: set and put straight back.
$standing = set_error_handler(null);
restore_error_handler();
$inCall = $before && $in();
$parkedResp = OxphpErrorModeProbe::read($parked);

$t = new TestCase('error_handler_reached_through_call_is_lent_while_a_request_is_parked_inside_it' . ($form !== 'object' ? "_$form" : ''), 'fibers');

$t->assertTrue('premise: the other request was parked inside the call through the magic method while this one looked', $inCall);
$t->assertSame(
    'the handler installed inside stands for this one',
    is_array($standing) ? 'array:' . ($standing[1] ?? '') : (is_string($standing) ? "string:$standing" : get_debug_type($standing)),
    $form === 'string' ? 'string:OxphpErrorHandlerViaCallStatic::viaCall' : 'array:viaCall',
);
$t->assertContains('the handler installed inside the outer call stands once both return', $parkedResp, "HANDLER-AFTER:via-call\n");
$t->assertContains('the other request ran to its end', $parkedResp, "DONE\n");

$t->done();
