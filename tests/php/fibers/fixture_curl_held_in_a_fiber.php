<?php

declare(strict_types=1);

// Inner requests for fibers/test_a_fiber_a_curl_bailout_is_held_in_does_not_suspend.
//
// Runs a transfer in a Fiber the worker keeps. Its debug callback fails at the
// first bytes of the body, and the stream wrapper libcurl writes them to next,
// before it waits again, then suspends the Fiber; what that throws while the
// bailout is held goes to /tmp/oxphp_curl_held_fiber_refused, and the write
// fails.
// ?step=stamp answers with the time it ran.

if (($_GET['step'] ?? '') === 'stamp') {
    echo sprintf('%.6F', microtime(true));

    return;
}

require_once __DIR__ . '/destruct_probe.php';

if (!class_exists('OxphpCurlSuspendingStream', false)) {
    final class OxphpCurlSuspendingStream
    {
        public $context;

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            return true;
        }

        public function stream_write(string $data): int
        {
            try {
                Fiber::suspend();
            } catch (\FiberError $e) {
                file_put_contents('/tmp/oxphp_curl_held_fiber_refused', $e->getMessage());

                return 0;
            }

            return strlen($data);
        }
    }
}
if (!in_array('oxphpcurlsuspend', stream_get_wrappers(), true)) {
    stream_wrapper_register('oxphpcurlsuspend', OxphpCurlSuspendingStream::class);
}

$fiber = new Fiber(static function (): void {
    $h = curl_init('http://127.0.0.1:9090/metrics');
    curl_setopt_array($h, [
        CURLOPT_FILE => fopen('oxphpcurlsuspend://body', 'w'),
        CURLOPT_VERBOSE => true,
        CURLOPT_DEBUGFUNCTION => static function ($h, int $type): void {
            if ($type === CURLINFO_DATA_IN) {
                oxphp_destruct_probe_fatal();
            }
        },
    ]);
    curl_exec($h);
});
$sharedState['curl_held_fiber'] = $fiber;
$fiber->start();

echo 'went on';
