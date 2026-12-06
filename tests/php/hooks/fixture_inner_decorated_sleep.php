<?php

declare(strict_types=1);

// Served in its own request fiber, while the outer test's decorated call is
// suspended; its own decorated call is still open when the outer one ends.
require __DIR__ . '/fixture_decorated_sleepers.php';
hooks_dec_sleeper(2);
echo 'inner-done';
