//! The parts of exporting PHP's log records that need no PHP.

use std::cell::Cell;
use std::os::raw::c_int;

use crate::plugin::PhpLogTrace;

/// The syslog level OxPHP's own lines pass to the SAPI's logger,
/// `OXPHP_LOG_SERVER` in the bridge header: PHP passes only 0 to 7 and -1.
pub const OXPHP_LOG_SERVER: c_int = 1000;

thread_local! {
    static ECHO_ARMED: Cell<bool> = const { Cell::new(false) };
}

/// Keeps out of the export the line PHP's own error callback logs for an
/// error the server's error callback has already exported.
///
/// Armed, with `log_errors` on, before that error is handed to PHP's callback,
/// which logs it before anything else it does; taken by the next line the
/// SAPI's logger hands it, which is any line but OxPHP's own. The line can go
/// elsewhere (`error_log` naming a file, where the script's own `error_log()`
/// lines go too), and a fatal error does not return from the callback, so the
/// caller clears it after the callback returns, and it is cleared before the
/// next request or async task runs on the thread.
pub struct EchoMark;

impl EchoMark {
    pub fn arm() {
        ECHO_ARMED.with(|armed| armed.set(true));
    }

    pub fn clear() {
        ECHO_ARMED.with(|armed| armed.set(false));
    }

    /// Whether `message`, received at `syslog_type`, is the echo: the mark was
    /// armed, and the line is one of PHP's (`LOG_*` level, `PHP ` prefix).
    /// Takes the mark in every case.
    pub fn take_if_echo(syslog_type: c_int, message: &[u8]) -> bool {
        ECHO_ARMED.with(|armed| armed.replace(false))
            && (0..=7).contains(&syslog_type)
            && message.starts_with(b"PHP ")
    }
}

/// A record's trace context from the request's hex ids: `trace_id` 32 and
/// `span_id` 16 hex digits, neither all zeros, and the sampled flag the low bit
/// of the `traceparent` flags (its last two digits). `None` when an id is not
/// valid, so that a record never names a trace no span can belong to.
pub fn trace_from_hex(trace_id: &str, span_id: &str, traceparent: &str) -> Option<PhpLogTrace> {
    let trace_id: [u8; 16] = hex_bytes(trace_id)?;
    let span_id: [u8; 8] = hex_bytes(span_id)?;
    if trace_id == [0; 16] || span_id == [0; 8] {
        return None;
    }
    let sampled = traceparent
        .len()
        .checked_sub(2)
        .and_then(|at| traceparent.get(at..))
        .and_then(hex_bytes::<1>)
        .is_some_and(|[flags]| flags & 1 == 1);
    Some(PhpLogTrace {
        trace_id,
        span_id,
        sampled,
    })
}

/// The trace context of the async task running on this thread: that of the
/// request that dispatched it. `None` when no task runs, or it was dispatched
/// outside a request.
pub fn task_trace() -> Option<PhpLogTrace> {
    // SAFETY: no precondition; the bridge answers null without a task fiber.
    let trace = unsafe { crate::bridge::ffi::oxphp_bridge_current_task_trace() };
    // SAFETY: a non-null answer is the `TaskTrace` the running task's spawn was
    // handed, which the pool's in-flight entry keeps alive until the fiber is
    // released, and the fiber is running on this thread now.
    unsafe { trace.cast::<crate::async_types::TaskTrace>().as_ref() }.map(|task| task.0)
}

/// The text PHP logs for an exception nothing caught, as `zend_exception_error`
/// writes it around `Exception::__toString()` (Zend/zend_exceptions.c, PHP 8.4
/// to 8.6): without a `__toString()` the class overrides and without the
/// exceptions it chains.
pub fn uncaught_text(
    class: &str,
    message: &str,
    file: &str,
    line: u32,
    trace: Option<&str>,
) -> String {
    let trace = trace
        .filter(|trace| !trace.is_empty())
        .unwrap_or("#0 {main}\n");
    if message.is_empty() {
        format!("Uncaught {class} in {file}:{line}\nStack trace:\n{trace}\n  thrown")
    } else {
        format!("Uncaught {class}: {message} in {file}:{line}\nStack trace:\n{trace}\n  thrown")
    }
}

fn hex_bytes<const N: usize>(hex: &str) -> Option<[u8; N]> {
    let hex = hex.as_bytes();
    if hex.len() != N * 2 || !hex.iter().all(u8::is_ascii_hexdigit) {
        return None;
    }
    let digit = |c: u8| (c as char).to_digit(16).map(|d| d as u8);
    let mut out = [0; N];
    for (byte, pair) in out.iter_mut().zip(hex.chunks_exact(2)) {
        *byte = digit(pair[0])? << 4 | digit(pair[1])?;
    }
    Some(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    const ENGINE_LINE: &[u8] = b"PHP Warning:  x in /app/a.php on line 1";

    const TRACE: &str = "4bf92f3577b34da6a3ce929d0e0e4736";
    const SPAN: &str = "00f067aa0ba902b7";

    #[test]
    fn a_trace_is_read_from_the_request_hex_ids() {
        let parent = format!("00-{TRACE}-{SPAN}-01");
        let trace = trace_from_hex(TRACE, SPAN, &parent).expect("valid");
        assert_eq!(trace.trace_id[0], 0x4b);
        assert_eq!(trace.trace_id[15], 0x36);
        assert_eq!(
            trace.span_id,
            [0x00, 0xf0, 0x67, 0xaa, 0x0b, 0xa9, 0x02, 0xb7]
        );
        assert!(trace.sampled);
    }

    #[test]
    fn the_sampled_flag_is_the_low_bit_of_the_traceparent_flags() {
        for (flags, sampled) in [("00", false), ("01", true), ("03", true), ("02", false)] {
            let parent = format!("00-{TRACE}-{SPAN}-{flags}");
            let trace = trace_from_hex(TRACE, SPAN, &parent).expect("valid");
            assert_eq!(trace.sampled, sampled, "{flags}");
        }
        // No traceparent at all: not sampled.
        assert!(!trace_from_hex(TRACE, SPAN, "").expect("valid").sampled);
    }

    #[test]
    fn an_id_that_is_not_hex_of_its_length_gives_no_trace() {
        for (trace, span) in [
            ("", SPAN),
            (TRACE, ""),
            (&TRACE[1..], SPAN),
            (TRACE, &SPAN[1..]),
            ("4bf92f3577b34da6a3ce929d0e0e473g", SPAN),
            (TRACE, "00f067aa0ba902bx"),
            // `from_str_radix` takes a sign.
            ("+bf92f3577b34da6a3ce929d0e0e4736", SPAN),
            ("00000000000000000000000000000000", SPAN),
            (TRACE, "0000000000000000"),
        ] {
            assert!(trace_from_hex(trace, span, "").is_none(), "{trace} {span}");
        }
    }

    // The bridge mock answers the getter; the real bridge needs a task fiber.
    #[cfg(not(feature = "php"))]
    #[test]
    fn a_task_has_the_trace_of_the_request_that_dispatched_it() {
        let dispatched = crate::async_types::TaskTrace(PhpLogTrace {
            trace_id: [9; 16],
            span_id: [8; 8],
            sampled: true,
        });
        crate::bridge::ffi::set_mock_task_trace(&dispatched as *const _ as *const _);
        assert_eq!(task_trace(), Some(dispatched.0));
        crate::bridge::ffi::set_mock_task_trace(std::ptr::null());
        assert_eq!(task_trace(), None, "no task running");
    }

    #[test]
    fn an_uncaught_exception_reads_as_php_logs_it() {
        assert_eq!(
            uncaught_text("App\\Boom", "no", "/app/w.php", 9, Some("#0 {main}")),
            "Uncaught App\\Boom: no in /app/w.php:9\nStack trace:\n#0 {main}\n  thrown"
        );
        assert_eq!(
            uncaught_text("Boom", "", "/app/w.php", 9, Some("#0 {main}")),
            "Uncaught Boom in /app/w.php:9\nStack trace:\n#0 {main}\n  thrown"
        );
        // PHP's own stand-in for a trace that came back empty.
        assert_eq!(
            uncaught_text("Boom", "no", "/app/w.php", 9, None),
            "Uncaught Boom: no in /app/w.php:9\nStack trace:\n#0 {main}\n\n  thrown"
        );
    }

    #[test]
    fn an_armed_mark_skips_one_engine_line_only() {
        EchoMark::arm();
        assert!(EchoMark::take_if_echo(4, ENGINE_LINE));
        assert!(!EchoMark::take_if_echo(4, ENGINE_LINE));
    }

    #[test]
    fn a_mark_never_skips_a_message_that_is_not_the_engines() {
        for (syslog_type, message) in [
            (5, &b"user text"[..]),
            (OXPHP_LOG_SERVER, ENGINE_LINE),
            (-1, ENGINE_LINE),
        ] {
            EchoMark::arm();
            assert!(!EchoMark::take_if_echo(syslog_type, message));
            // Taken all the same: the next engine line is not the echo.
            assert!(!EchoMark::take_if_echo(4, ENGINE_LINE));
        }
    }

    #[test]
    fn without_a_mark_nothing_is_skipped() {
        EchoMark::clear();
        assert!(!EchoMark::take_if_echo(4, ENGINE_LINE));
    }

    #[test]
    fn clear_drops_a_mark_a_bailout_left() {
        EchoMark::arm();
        EchoMark::clear();
        assert!(!EchoMark::take_if_echo(
            3,
            b"PHP Fatal error:  x in f on line 1"
        ));
    }
}
