<?php

declare(strict_types=1);

// The bootstrap installs a save handler of its own, so session.save_handler's
// baseline is "user", which PHP takes from session_set_save_handler() only. A
// request that switches it to another handler gets it put back once the worker
// has nothing in flight — to "user", with the bootstrap's handler under it, and
// on the same worker. The handler extends SessionHandler, whose methods call the
// module that stood when a handler was registered: that one is back with it, and
// not the "user" one, which would have the handler call itself.
//
//   ?step=switch    switches to the files handler
//   ?step=register  switches to it, and registers a handler over it again
//   ?step=check     the next request, after the worker went idle in between

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('ini_user_save_handler_is_put_back_when_idle', 'workeroutside');
// TestCase sets handlers of its own, which would outlive this request on the
// worker and stand in front of the boot's.
restore_error_handler();
restore_exception_handler();

$record = sys_get_temp_dir() . '/oxphp-workeroutside-save-handler-boot';

$step = $_GET['step'] ?? '';
if ($step === 'switch' || $step === 'register') {
    $t->assertSame('the bootstrap\'s handler is the baseline', ini_get('session.save_handler'), 'user');
    file_put_contents($record, OxphpIniIdleProbe::$bootId);
    ini_set('session.save_handler', 'files');
    $t->assertSame('the request switched it', ini_get('session.save_handler'), 'files');
    if ($step === 'register') {
        session_set_save_handler(new OxphpIniIdleSaveHandler(), true);
        $t->assertSame('and registered a handler over it', ini_get('session.save_handler'), 'user');
    }
} else {
    $bootId = is_file($record) ? (string) file_get_contents($record) : null;
    if (is_file($record)) {
        unlink($record);
    }
    $t->assertSame('the same worker serves it', OxphpIniIdleProbe::$bootId, $bootId);
    $t->assertSame('the directive is back', ini_get('session.save_handler'), 'user');
    $opens = OxphpIniIdleProbe::$handlerOpens;
    session_id('oxidle' . bin2hex(random_bytes(6)));
    $t->assertTrue('a session starts', session_start());
    $_SESSION['oxidle'] = 'kept';
    session_write_close();
    $t->assertTrue('and starts again', session_start());
    $t->assertSame('with what was written to it', $_SESSION['oxidle'] ?? null, 'kept');
    session_destroy();
    $t->assertSame('both opened by the application\'s handler', OxphpIniIdleProbe::$handlerOpens, $opens + 2);
}

$t->done();
