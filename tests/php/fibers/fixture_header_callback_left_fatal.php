<?php

declare(strict_types=1);

// Inner request that leaves a header callback registered: one registered while
// its headers were being sent, which PHP keeps until a request starts. The worker
// lets go of it once the request is over, and with it of an object whose
// destructor, run with no request current,
//
//   ?do=fatal   ends in a fatal;
//   ?do=tick    leaves an object in $_GET, which marks "left_beside" as it goes,
//               and ends in one inside a declare(ticks) function;
//   ?do=caught  has PHP catch a fatal itself, in a file opcache_compile_file()
//               is given, and marks "compile-failed" past it. With ?run=<run> it
//               raises the error "between-<run>" first.
//   ?do=thrown  throws, which leaves the worker an exception to drop, and has PHP
//               catch that fatal as the exception goes.
//   ?do=get, ?do=shutdown, ?do=buffer  leaves another object behind, in $_GET, in
//               a shutdown function or in the handler of an output buffer, whose
//               destructor marks "beside_destructed", writes and ends in a fatal.
//               With ?late=1 it is left by the destructor of what a shutdown
//               function holds, the last thing the worker lets go of.
//
// Marks "left_destructed" first.
//
// With ?then=1 it sends the worker one more request, which the worker takes while
// the test is still paused, and leaves the connection in OxphpTickProbe::$next.

require_once __DIR__ . '/tick_probe.php';
require_once __DIR__ . '/tick_probe_run.inc.php';

if (!class_exists('OxphpHeaderCallbackLeft', false)) {
    final class OxphpFatalOnRelease
    {
        public function __destruct()
        {
            OxphpDestructProbe::mark('beside_destructed');
            echo 'written for nobody';
            oxphp_destruct_probe_fatal();
        }
    }

    final class OxphpLeavesBeside
    {
        public function __construct(private readonly string $where, private readonly object $beside)
        {
        }

        public static function leave(string $where, object $beside): void
        {
            match ($where) {
                'get' => $_GET['beside'] = $beside,
                'shutdown' => register_shutdown_function(static fn () => $beside),
                'buffer' => ob_start(static fn (string $buffer): string => $beside ? $buffer : ''),
            };
        }

        public function __destruct()
        {
            self::leave($this->where, $this->beside);
        }
    }

    final class OxphpThrownBetweenRequests extends RuntimeException
    {
        public function __construct(private readonly object $held)
        {
            parent::__construct('thrown between two requests');
        }
    }

    final class OxphpHeaderCallbackLeft
    {
        public function __construct(private readonly string $do, private readonly string $run, private readonly bool $late)
        {
        }

        public function __destruct()
        {
            OxphpDestructProbe::mark('left_destructed');
            if ($this->do === 'tick') {
                $_GET['beside'] = new OxphpDestructProbe('left_beside');
                OxphpTickProbe::$armed = true;
                register_tick_function([OxphpTickProbe::class, 'tick']);
                oxphp_tick_probe_run();
            }
            if ($this->do === 'fatal') {
                oxphp_destruct_probe_fatal();
            }
            if (in_array($this->do, ['get', 'shutdown', 'buffer'], true)) {
                $beside = new OxphpFatalOnRelease();
                if ($this->late) {
                    OxphpLeavesBeside::leave('shutdown', new OxphpLeavesBeside($this->do, $beside));
                } else {
                    OxphpLeavesBeside::leave($this->do, $beside);
                }

                return;
            }
            if ($this->run !== '') {
                trigger_error("between-{$this->run}", E_USER_WARNING);
            }
            $caught = new OxphpCompileFatalOnRelease(sys_get_temp_dir() . "/oxphp-left-{$this->run}");
            if ($this->do === 'thrown') {
                throw new OxphpThrownBetweenRequests($caught);
            }
            unset($caught);
        }
    }
}

$left = new OxphpHeaderCallbackLeft((string) ($_GET['do'] ?? ''), (string) ($_GET['run'] ?? ''), isset($_GET['late']));
header_register_callback(static function () use ($left): void {
    header_register_callback(static function () use ($left): void {
        header('X-Left: standing');
    });
});
unset($left);

if (isset($_GET['then'])) {
    OxphpTickProbe::$next = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
    fwrite(OxphpTickProbe::$next, "GET /tests/fibers/fixture_next_request.php HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
}

echo 'left';
