<?php

declare(strict_types=1);

// Parks holding an object in a function's variable, and reports from its shutdown
// function what ended it and whether the object went.
// See test_frames_of_a_request_ended_by_a_recycle_are_released.php.

require_once __DIR__ . '/frames_at_recycle_probe.php';

if (!function_exists('oxphp_frames_held_at_a_recycle')) {
    function oxphp_frames_held_at_a_recycle(): void
    {
        $held = new stdClass();
        OxphpFramesAtRecycle::$held = \WeakReference::create($held);
        OxphpFramesAtRecycle::$parked = true;
        // Hooked. The worker's exit ends it here.
        sleep(60);
        OxphpFramesAtRecycle::$parked = false;
    }
}

register_shutdown_function(static function (): void {
    file_put_contents(OxphpFramesAtRecycle::MARKER, json_encode([
        'message' => error_get_last()['message'] ?? null,
        'parked' => OxphpFramesAtRecycle::$parked,
        'freed' => OxphpFramesAtRecycle::$held?->get() === null,
    ]));
});
oxphp_frames_held_at_a_recycle();
