<?php

declare(strict_types=1);

// What tests/opcache_restart_coordinator.sh asks of a request, in ?op=. The
// marks it writes to the log tell the script the order things happened in.
switch ($_GET['op'] ?? 'noop') {
    case 'sleep':
        usleep((int) ((float) ($_GET['s'] ?? 1) * 1e6));
        error_log('MARK-END ' . ($_GET['tag'] ?? ''));
        echo "slept\n";
        break;
    case 'reset':
        echo 'reset ', var_export(opcache_reset(), true), "\n";
        break;
    case 'sleep_reset':
        usleep((int) ((float) ($_GET['s'] ?? 1) * 1e6));
        error_log('MARK-RESET ' . var_export(opcache_reset(), true));
        echo "reset\n";
        break;
    default:
        echo "noop\n";
}
