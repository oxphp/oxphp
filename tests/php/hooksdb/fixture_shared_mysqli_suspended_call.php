<?php

// No strict_types: the statement below hands mysqli an object for its SQL, which
// mysqli converts to a string, and strict types would refuse it before the call
// ran.
//
// For test_shared_mysqli_wait_gives_up_own_transaction_not_recorded_for_a_call_resumed_elsewhere.php,
// on the mysqli connection another request holds in shared_txn_conn.
//
// ?do=suspend: in a userland Fiber, where the wait for the holder gives up at
// once, begins a transaction of this request's own, then makes a query whose SQL
// suspends the Fiber while mysqli converts it to a string, before anything is
// sent. The Fiber goes in suspended_call, and the request ends with the call
// suspended.
//
// ?do=resume: resumes that Fiber, puts what its query returned in
// suspended_call_resumed, and ends once suspended_call_done is set.
$do = $_GET['do'] ?? '';

try {
    if ($do === 'suspend') {
        $conn = $sharedState['shared_txn_conn'];
        $fiber = new Fiber(static function () use ($conn): string {
            $conn->begin_transaction();
            $sql = new class {
                public function __toString(): string
                {
                    Fiber::suspend();

                    return 'SELECT 1';
                }
            };

            return (string) $conn->query($sql)->fetch_row()[0];
        });
        $fiber->start();
        $sharedState['suspended_call'] = $fiber;
        echo $fiber->isSuspended() ? 'call-suspended' : 'call-not-suspended';

        return;
    }

    $fiber = $sharedState['suspended_call'];
    $fiber->resume();
    $sharedState['suspended_call_resumed'] = $fiber->isTerminated() ? $fiber->getReturn() : 'not terminated';
    $deadline = microtime(true) + 10.0;
    while (!($sharedState['suspended_call_done'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    echo 'call-resumed';
} catch (\Throwable $e) {
    echo 'call-failed: ' . get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage());
}
