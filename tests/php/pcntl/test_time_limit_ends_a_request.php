<?php

declare(strict_types=1);

// Spins past its time limit: 504 where the limit's signal reaches the thread.
// Bounded, so that a worker the signal no longer reaches still answers.

set_time_limit(1);
$until = microtime(true) + 4.0;
while (microtime(true) < $until) {
}

echo 'outlived its time limit';
