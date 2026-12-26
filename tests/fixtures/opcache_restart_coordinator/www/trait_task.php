<?php

declare(strict_types=1);

// Scenario I: a task made from a method this script's class takes from a
// preloaded trait under a name of its own, parked for ?park= seconds.
class OpcacheRestartCoordUser
{
    use OpcacheRestartCoordTrait {
        park as parkHere;
    }
}

$id = oxphp_async(OpcacheRestartCoordUser::parkHere(...), (float) ($_GET['park'] ?? 1));
error_log('MARK-TASK-START');
oxphp_async_await_all([$id], 30.0);
error_log('MARK-TASK-END');
echo "ok\n";
