<?php

declare(strict_types=1);

// A request ended inside a cURL transfer — by a fatal or its time limit, raised
// in one of the transfer's callbacks — leaves the handle it ran on usable and
// the worker in place, and the probe on the next line reads both.
//
// A bailout that left through libcurl in the middle of the transfer would pass
// the code that records the callback's end: ext/curl would keep the handle
// marked as inside a callback, and libcurl would refuse every later transfer on
// it as a recursive call. A handle the worker keeps for every request, as an
// application keeps its HTTP client, would then fail every transfer after it.
//
// ?via=multi runs the transfer through curl_multi_exec(); ?via=pause pauses it
// from the callback and resumes it with curl_pause(), inside which libcurl hands
// the held-back data to the callback again; ?via=remove and ?via=close leave it
// paused and end it with curl_multi_remove_handle() / curl_multi_close(), inside
// which libcurl reports the unfinished transfer's progress one last time;
// ?via=free does the same by letting go of the multi handle; ?via=timeout ends
// it by the request's time limit instead of a fatal; ?via=setopt fails in the
// CURLOPT_DEBUGFUNCTION that libcurl calls from inside curl_setopt(), with no
// transfer running; ?via=debug fails in that callback during the transfer,
// which no answer of the callback can stop, and the transfer ends at its next
// wait; ?via=header, ?via=read, ?via=progress and ?via=prereq fail in the
// callback of that name, and ?via=array in a write callback set by
// curl_setopt_array(); ?via=after lets the transfer return and fails the
// request after it.
// ?via=stream fails in a stream wrapper the transfer writes to as CURLOPT_FILE,
// which is no callback: the bailout then leaves through libcurl, and the worker
// is retired instead.
// The peer is the server's internal listener, which PHP does not serve: this
// profile has a single PHP worker, and it is busy running this request.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/bailout_leak_probe.php';
require_once __DIR__ . '/destruct_probe.php';

$via = $_GET['via'] ?? 'easy';
OxphpBailoutLeak::arm('curl_' . $via);

$h = curl_init('http://127.0.0.1:9090/metrics');
$sharedState['curl_' . $via] = $h;

if ($via === 'setopt') {
    $inSetopt = false;
    curl_setopt($h, CURLOPT_VERBOSE, true);
    curl_setopt($h, CURLOPT_DEBUGFUNCTION, static function () use (&$inSetopt): void {
        if ($inSetopt) {
            OxphpBailoutLeak::note('curl_setopt', 'failed_inside_curl_setopt', true);
            oxphp_destruct_probe_fatal();
        }
    });
    $inSetopt = true;
    // libcurl reports a boolean option given a value other than 0 or 1 to the
    // debug callback (lib/setopt.c, 8.23.0), and ext/curl passes it unchecked.
    curl_setopt($h, CURLOPT_TCP_NODELAY, 2);
    echo 'not reached';

    return;
}

if ($via === 'debug') {
    curl_setopt($h, CURLOPT_VERBOSE, true);
    curl_setopt($h, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($h, CURLOPT_DEBUGFUNCTION, static function ($h, int $type): void {
        if ($type === CURLINFO_HEADER_IN) {
            oxphp_destruct_probe_fatal();
        }
    });
    curl_exec($h);
    echo 'not reached';

    return;
}

$fatalCallbacks = [
    'header' => [CURLOPT_HEADERFUNCTION],
    'progress' => [CURLOPT_PROGRESSFUNCTION, CURLOPT_NOPROGRESS],
    'prereq' => [CURLOPT_PREREQFUNCTION],
    'read' => [CURLOPT_READFUNCTION, CURLOPT_UPLOAD],
];
if (isset($fatalCallbacks[$via])) {
    [$option, $switch] = $fatalCallbacks[$via] + [1 => null];
    if ($switch !== null) {
        curl_setopt($h, $switch, $switch === CURLOPT_UPLOAD);
    }
    // Without the wait for a 100 Continue, which the listener does not send, the
    // body goes out, and the read callback runs, before the answer comes in.
    curl_setopt($h, CURLOPT_HTTPHEADER, ['Expect:']);
    curl_setopt($h, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($h, $option, static function (): never {
        oxphp_destruct_probe_fatal();
    });
    curl_exec($h);
    echo 'not reached';

    return;
}

if ($via === 'array') {
    curl_setopt_array($h, [CURLOPT_WRITEFUNCTION => static function (): never {
        oxphp_destruct_probe_fatal();
    }]);
    curl_exec($h);
    echo 'not reached';

    return;
}

if ($via === 'stream') {
    if (!class_exists('OxphpCurlFailingStream', false)) {
        final class OxphpCurlFailingStream
        {
            public $context;

            public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
            {
                return true;
            }

            public function stream_write(string $data): never
            {
                oxphp_destruct_probe_fatal();
            }
        }
    }
    if (!in_array('oxphpcurlfail', stream_get_wrappers(), true)) {
        stream_wrapper_register('oxphpcurlfail', OxphpCurlFailingStream::class);
    }
    curl_setopt($h, CURLOPT_FILE, fopen('oxphpcurlfail://body', 'w'));
    curl_exec($h);
    echo 'not reached';

    return;
}

$paused = false;
$inPause = false;
$inRemove = false;
$endsPaused = $via === 'remove' || $via === 'close' || $via === 'free';
if ($endsPaused) {
    curl_setopt($h, CURLOPT_NOPROGRESS, false);
    curl_setopt($h, CURLOPT_XFERINFOFUNCTION, static function () use ($via, &$inRemove): int {
        if ($inRemove) {
            OxphpBailoutLeak::note('curl_' . $via, 'failed_inside_the_removal', true);
            oxphp_destruct_probe_fatal();
        }

        return 0;
    });
}
curl_setopt($h, CURLOPT_WRITEFUNCTION, static function ($h, string $data) use ($via, $endsPaused, &$paused, &$inPause): int {
    if ($endsPaused) {
        $paused = true;

        return CURL_WRITEFUNC_PAUSE;
    }
    if ($via === 'pause') {
        if (!$paused) {
            $paused = true;

            return CURL_WRITEFUNC_PAUSE;
        }
        OxphpBailoutLeak::note('curl_pause', 'failed_inside_curl_pause', $inPause);
    }
    if ($via === 'timeout') {
        set_time_limit(1);
        $spin = 0;
        while (true) {
            $spin++;
        }
    }
    if ($via !== 'after') {
        oxphp_destruct_probe_fatal();
    }

    return strlen($data);
});

if ($via === 'multi' || $via === 'pause' || $endsPaused) {
    $mh = curl_multi_init();
    curl_multi_add_handle($mh, $h);
    do {
        $status = curl_multi_exec($mh, $running);
        if ($paused && $endsPaused) {
            $inRemove = true;
            if ($via === 'remove') {
                curl_multi_remove_handle($mh, $h);
            } elseif ($via === 'close') {
                curl_multi_close($mh);
            } else {
                unset($mh);
            }
            $inRemove = false;
            break;
        }
        if ($paused && !$inPause) {
            $inPause = true;
            curl_pause($h, CURLPAUSE_CONT);
            $inPause = false;
        }
        if ($running) {
            curl_multi_select($mh, 1.0);
        }
    } while ($running && $status === CURLM_OK);
} else {
    curl_exec($h);
}

if ($via === 'after') {
    oxphp_destruct_probe_fatal();
}

echo 'not reached';
