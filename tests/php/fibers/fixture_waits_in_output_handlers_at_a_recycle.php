<?php

declare(strict_types=1);

// Waits in its body, then in a shutdown function and in three output handlers: once more
// than a worker that exits has a request go on from where it waits. The last handler is
// ended as the request's Fiber is destroyed. With ?rewrites=1 PHP's own URL rewriter is
// below them, and gets what that one returns.

require_once __DIR__ . '/frames_at_recycle_probe.php';

register_shutdown_function(static function (): void {
    oxphp_sleep(60.0);
});
if (isset($_GET['rewrites'])) {
    output_add_rewrite_var('added', '1');
}
foreach (['outermost', 'middle', 'innermost'] as $handler) {
    ob_start(static function () use ($handler): string {
        try {
            oxphp_sleep(60.0);
        } finally {
            file_put_contents(OxphpFramesAtRecycle::MARKER, json_encode([$handler => ob_get_level()]));
        }
        return '';
    });
}
echo 'x';
OxphpFramesAtRecycle::$parked = true;
oxphp_sleep(60.0);
