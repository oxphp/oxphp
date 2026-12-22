<?php

declare(strict_types=1);

// Inner request for fibers/test_a_curl_transfer_a_debug_callback_failed_in_ends_at_its_next_wait.
// Fails in its debug callback at the first bytes of the body of a transfer of the
// metrics page that CURLOPT_MAX_RECV_SPEED_LARGE stretches to several seconds.
// libcurl writes those bytes to a stream wrapper next, before it waits again, and
// the wrapper sleeps for 1 s in a hooked usleep() the first time it is written to.

require_once __DIR__ . '/destruct_probe.php';

if (!class_exists('OxphpCurlSleepingStream', false)) {
    final class OxphpCurlSleepingStream
    {
        public $context;
        private bool $slept = false;

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            return true;
        }

        public function stream_write(string $data): int
        {
            if (!$this->slept) {
                $this->slept = true;
                usleep(1_000_000);
            }

            return strlen($data);
        }
    }
}
if (!in_array('oxphpcurlsleep', stream_get_wrappers(), true)) {
    stream_wrapper_register('oxphpcurlsleep', OxphpCurlSleepingStream::class);
}

$h = curl_init('http://127.0.0.1:9090/metrics');
curl_setopt_array($h, [
    CURLOPT_FILE => fopen('oxphpcurlsleep://body', 'w'),
    CURLOPT_VERBOSE => true,
    CURLOPT_MAX_RECV_SPEED_LARGE => 3_000,
    CURLOPT_DEBUGFUNCTION => static function ($h, int $type): void {
        if ($type === CURLINFO_DATA_IN) {
            oxphp_destruct_probe_fatal();
        }
    },
]);
curl_exec($h);

echo 'not reached';
