<?php

declare(strict_types=1);

// Inner request for the tests of what a request that its time limit ended still sends.
// ?buffered=1 writes into an output buffer of its own.

ini_set('display_errors', '1');
ini_set('html_errors', '0');

register_shutdown_function(static function (): void {
    echo "FIRST\n";
    flush();
});
register_shutdown_function(static function (): void {
    echo "SECOND\n";
});

if (isset($_GET['buffered'])) {
    ob_start();
}
echo "WRITTEN\n";

(static function (): void {
    set_time_limit(1);
    while (true) {
    }
})();
