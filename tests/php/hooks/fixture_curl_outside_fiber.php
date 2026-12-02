<?php

declare(strict_types=1);

// Roles for test_curl_call_outside_a_fiber_is_refused_while_a_fiber_is_in_one:
// PHP that runs in no request, making cURL calls on the handles a request parked
// by fixture_curl_hold.php is in the middle of a call on.
//
// ?role=holder registers a userland save handler that nothing but the session
// module holds, opens its session and parks with it open for a second. The
// neighbour registers a handler of its own in that second, so once the holder's
// session is written and closed nothing holds the holder's handler any more, and
// its destructor runs between two slices of the worker, in no request. That
// destructor makes the calls ?via= names on $sharedState['curl_ch'] (and
// $sharedState['curl_mh']) and stores how each one ended in
// $sharedState['curl_outside']:
//
//   ?via=easy   the parked request is in curl_exec() on curl_ch: curl_setopt()
//               of CURLOPT_RETURNTRANSFER on it, and curl_multi_exec() given it.
//   ?via=multi  the parked request is in curl_multi_select() on curl_mh, curl_ch
//               in it: curl_setopt() of CURLOPT_URL on curl_ch, and a loop of
//               curl_multi_exec() on curl_mh run while it reports a transfer
//               running, cut off after 1000 calls.
//   ?via=member curl_setopt() of CURLOPT_URL on $sharedState['curl_member'], in a
//               multi handle no call is on ($sharedState['curl_member_mh']), added
//               by a request that is in curl_exec() on another handle; then
//               curl_multi_remove_handle() of it from that multi handle, and
//               curl_multi_add_handle() of it to a new one.
//   ?via=cleanup the parked request is in curl_multi_select() on curl_mh, and
//               $sharedState['curl_victim'] is a transfer another request added to
//               it: what Symfony HttpClient's CurlResponse does once a response is
//               destroyed — curl_setopt() of CURLOPT_PRIVATE, curl_multi_remove_handle(),
//               curl_setopt_array() unsetting its callbacks, here also giving it a
//               URL and CURLOPT_RETURNTRANSFER, and curl_setopt() of CURLOPT_VERBOSE
//               and CURLOPT_STDERR that ends its debug log, whose length it records
//               — then curl_multi_remove_handle() of it from
//               $sharedState['curl_other_mh'], a multi handle it is not in.
//               &call=closure makes the curl_multi_remove_handle() through a Closure
//               of it, freed once it returns, whose memory a Closure of strlen()
//               made right after takes. Closure::fromCallable(), as PHP 8.6 caches
//               the closure of `f(...)` for the request. &then=setopt raises
//               $sharedState['curl_gap'] once done.
//   ?via=late   the parked request is suspended between two calls on curl_mh, no
//               call on it: curl_setopt() of CURLOPT_URL on $sharedState['curl_victim'],
//               stored, with whether that request was in its gap, in
//               $sharedState['curl_outside_late'].

set_error_handler(null);
set_exception_handler(null);

$role = (string) ($_GET['role'] ?? '');
$via = (string) ($_GET['via'] ?? 'easy');
$byClosure = ($_GET['call'] ?? '') === 'closure';
$thenSetopt = ($_GET['then'] ?? '') === 'setopt';

if (!class_exists('OxphpCurlOutsideFiberQuietHandler', false)) {
    class OxphpCurlOutsideFiberQuietHandler implements SessionHandlerInterface
    {
        public function open(string $path, string $name): bool
        {
            return true;
        }

        public function close(): bool
        {
            return true;
        }

        public function read(string $id): string
        {
            return '';
        }

        public function write(string $id, string $data): bool
        {
            return true;
        }

        public function destroy(string $id): bool
        {
            return true;
        }

        public function gc(int $max_lifetime): int|false
        {
            return 0;
        }

        // PHP 8.6 warns once for each of these a handler class lacks.
        public function create_sid(): string
        {
            return bin2hex(random_bytes(16));
        }

        public function validateId(string $id): bool
        {
            return true;
        }
    }

    final class OxphpCurlOutsideFiberHandler extends OxphpCurlOutsideFiberQuietHandler
    {
        public function __construct(private readonly \Closure $onDestruct)
        {
        }

        public function __destruct()
        {
            ($this->onDestruct)();
        }
    }
}

// PHP 8.6 turns session.use_strict_mode on by default; the ids here are the
// clients' cookies.
ini_set('session.use_strict_mode', '0');

header('Content-Type: application/json');

if ($role === 'holder') {
    $calls = static function () use (&$sharedState, $via, $byClosure, $thenSetopt): void {
        $attempt = static function (\Closure $call): string {
            try {
                return 'returned ' . var_export($call(), true);
            } catch (\Throwable $e) {
                return get_class($e) . ': ' . $e->getMessage();
            }
        };
        $out = [
            'request_id' => oxphp_request_id(),
            'curl_parked' => $sharedState['curl_parked'] ?? null,
            'in_select' => $sharedState['curl_in_select'] ?? null,
        ];
        $ch = $sharedState['curl_ch'];
        if ($via === 'member') {
            $out['adder_in_exec'] = $sharedState['curl_member_adder_in_exec'] ?? null;
            $member = $sharedState['curl_member'];
            $out['setopt'] = $attempt(static fn () => curl_setopt($member, CURLOPT_URL, 'http://127.0.0.1:1/member'));
            $memberMh = $sharedState['curl_member_mh'];
            $out['remove'] = $attempt(static fn () => curl_multi_remove_handle($memberMh, $member));
            $elsewhere = curl_multi_init();
            $out['add_elsewhere'] = $attempt(static fn () => curl_multi_add_handle($elsewhere, $member));
            curl_multi_remove_handle($elsewhere, $member);
        } elseif ($via === 'cleanup') {
            $mh = $sharedState['curl_mh'];
            $victim = $sharedState['curl_victim'];
            $otherMh = $sharedState['curl_other_mh'];
            $peer = getenv('NET_PEER') ?: 'hooks-netpeer';
            $out['private'] = $attempt(static fn () => curl_setopt($victim, CURLOPT_PRIVATE, '_0'));
            $out['remove'] = $attempt($byClosure
                ? static function () use ($mh, $victim, &$out): int {
                    $remove = \Closure::fromCallable('curl_multi_remove_handle');
                    $id = spl_object_id($remove);
                    $result = $remove($mh, $victim);
                    unset($remove);
                    $GLOBALS['oxphp_curl_outside_strlen'] = \Closure::fromCallable('strlen');
                    $out['closure_slot_reused'] = spl_object_id($GLOBALS['oxphp_curl_outside_strlen']) === $id;
                    return $result;
                }
                : static fn () => curl_multi_remove_handle($mh, $victim));
            $out['setopt_array'] = $attempt(static fn () => curl_setopt_array($victim, [
                CURLOPT_NOPROGRESS => true,
                CURLOPT_PROGRESSFUNCTION => null,
                CURLOPT_HEADERFUNCTION => null,
                CURLOPT_WRITEFUNCTION => null,
                CURLOPT_READFUNCTION => null,
                CURLOPT_URL => "http://{$peer}:8080/100/replayed",
                CURLOPT_RETURNTRANSFER => true,
            ]));
            $out['verbose'] = $attempt(static fn () => curl_setopt($victim, CURLOPT_VERBOSE, false));
            $out['stderr'] = $attempt(static fn () => curl_setopt($victim, CURLOPT_STDERR, null));
            $debug = $sharedState['curl_victim_debug'];
            rewind($debug);
            $out['debug_length'] = strlen((string) stream_get_contents($debug));
            $out['other_mh'] = $attempt(static fn () => curl_multi_remove_handle($otherMh, $victim));
            if ($thenSetopt) {
                $sharedState['curl_gap'] = true;
            }
        } elseif ($via === 'late') {
            $gapped = $sharedState['curl_gapped'] ?? null;
            $out['in_gap'] = is_array($gapped) && $gapped[1] === null;
            $victim = $sharedState['curl_victim'];
            $peer = getenv('NET_PEER') ?: 'hooks-netpeer';
            $out['setopt'] = $attempt(static fn () => curl_setopt($victim, CURLOPT_URL, "http://{$peer}:8080/100/late"));
        } elseif ($via === 'easy') {
            $out['setopt'] = $attempt(static fn () => curl_setopt($ch, CURLOPT_RETURNTRANSFER, false));
            $out['multi_exec'] = $attempt(static function () use ($ch): int {
                return curl_multi_exec($ch, $running);
            });
        } else {
            $mh = $sharedState['curl_mh'];
            $out['setopt'] = $attempt(static fn () => curl_setopt($ch, CURLOPT_URL, 'http://127.0.0.1:1/intruder'));
            $calls = 0;
            $out['multi_exec'] = $attempt(static function () use ($mh, &$calls): int {
                do {
                    $calls++;
                    $status = curl_multi_exec($mh, $running);
                } while ($running > 0 && $status === CURLM_OK && $calls < 1000);
                return $status;
            });
            $out['multi_exec_calls'] = $calls;
        }
        $sharedState[$via === 'late' ? 'curl_outside_late' : 'curl_outside'] = $out;
    };
    session_set_save_handler(new OxphpCurlOutsideFiberHandler($calls), false);
    session_start();
    $_SESSION['who'] = 'holder';
    oxphp_sleep(1.0);
    session_write_close();
    echo json_encode(['who' => 'holder']);
    return;
}

if ($role === 'neighbour') {
    $sharedState['curl_outside_neighbour'] = true;
    oxphp_sleep(0.4);
    $configured = session_set_save_handler(new OxphpCurlOutsideFiberQuietHandler(), false);
    echo json_encode(['who' => 'neighbour', 'configured' => $configured]);
    return;
}

http_response_code(400);
echo "unknown role: $role";
