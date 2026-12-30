<?php

declare(strict_types=1);

// Shared between fibers/test_ini_is_the_requests_own and the test after it in
// the suite. PHP_WORKERS=1 in this profile, so a static set by one test request
// is there for the next.

final class OxphpIniProbeState
{
    public static ?string $timezoneBaseline = null;
    public static ?string $backtrackBaseline = null;

    /** Written by the task the first test leaves running, as it starts. */
    public const TASK_STARTED = '/tmp/oxphp-ini-last-out-task-started';

    /** And when it finishes. */
    public const TASK_DONE = '/tmp/oxphp-ini-last-out-task-done';
}
