<?php
// A request inside a blocking call when the drain deadline passes, for
// tests/graceful_drain.sh (Scenario Q2): run as a script in a classic process,
// where nothing interrupts the call.
usleep((int)($_GET['ms'] ?? 15000) * 1000);
echo 'block-done';
