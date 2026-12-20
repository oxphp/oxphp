<?php

declare(strict_types=1);

// Inner self-request for fibers/test_fatal_past_the_end_spares_the_neighbours.
//
// Leaves something that the end of the request, which lets go of its superglobals
// in its own fiber, does not get to. The worker lets go of it once the request is
// over, and its destructor ends in a fatal error.
//
//   ?way=put_back  the destructor of one thing in $_GET puts another there;
//   ?way=client    the client leaves while the destructor of the first of two
//                  superglobals writes, which ends the release at that one;
//   ?way=promise   the destructor of the thing in $_GET dispatches a task that
//                  does not start, whose closure holds the other.

require_once __DIR__ . '/destruct_probe.php';

// Declared conditionally for the reason fixture_closure_fatal.php gives.
if (!class_exists('OxphpPastTheEndFatal', false)) {
    final class OxphpPastTheEndFatal
    {
        public function __destruct()
        {
            OxphpDestructProbe::mark('past_the_end');
            oxphp_destruct_probe_fatal();
        }
    }

    final class OxphpPastTheEndLeaves
    {
        public function __construct(private readonly string $way)
        {
        }

        public function __destruct()
        {
            if ($this->way === 'put_back') {
                $_GET['left'] = new OxphpPastTheEndFatal();
            } elseif ($this->way === 'promise') {
                $box = null;
                oxphp_async(static function () use (&$box): void {
                });
                // Assigned after the dispatch, which checks only what the closure
                // captured then; the closure is then the only holder.
                $box = new OxphpPastTheEndFatal();
            } else {
                for ($i = 0; $i < 100; $i++) {
                    echo str_repeat('w', 8192);
                    oxphp_stream_flush();
                    usleep(20_000);
                }
                OxphpDestructProbe::mark('wrote_all');
            }
        }
    }
}

$way = (string) ($_GET['way'] ?? '');
if ($way === 'client') {
    header('Content-Type: text/event-stream');
    echo ": open\n\n";
    oxphp_stream_flush();
    $_POST['writes'] = new OxphpPastTheEndLeaves($way);
    $_GET['left'] = new OxphpPastTheEndFatal();
} else {
    $_GET['leaves'] = new OxphpPastTheEndLeaves($way);
    echo "HANDLER ENDED\n";
}
