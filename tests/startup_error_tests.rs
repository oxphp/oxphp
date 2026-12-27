//! An error at startup stops `oxphp serve` before it answers anything, so what
//! the process prints on its way out is all an operator has to go on.

use std::io::{ErrorKind, PipeWriter, Read, Write};
use std::net::TcpListener;
use std::os::fd::AsRawFd;
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

const REASON: &str = "TRUSTED_PROXIES";

/// `oxphp serve` on a port and a document root of its own, with every other
/// setting at its default.
fn serve(document_root: &tempfile::TempDir) -> Command {
    let mut command = Command::new(env!("CARGO_BIN_EXE_oxphp"));
    command
        .arg("serve")
        // A setting of whoever runs the tests could stop the server on another
        // error first. LD_LIBRARY_PATH stays for a libphp.so installed where
        // the loader does not look by itself.
        .env_clear()
        .envs(std::env::var_os("LD_LIBRARY_PATH").map(|path| ("LD_LIBRARY_PATH", path)))
        .env("DOCUMENT_ROOT", document_root.path())
        .env("LISTEN_ADDR", "127.0.0.1:0");
    command
}

/// `oxphp serve` with a `TRUSTED_PROXIES` no parser accepts.
fn misconfigured_serve(document_root: &tempfile::TempDir) -> Command {
    let mut command = serve(document_root);
    command.env("TRUSTED_PROXIES", "nonsense");
    command
}

/// A log reader sees the failure once, under the event it can alert on: `reason`
/// on the only `ERROR` line.
fn assert_logged_once(log: &str, reason: &str) {
    let errors: Vec<&str> = log
        .lines()
        .filter(|line| line.contains(r#""level":"ERROR""#))
        .collect();
    assert!(
        matches!(errors[..], [line] if line.contains(reason)
            && line.contains(r#""event":"startup_failed""#)),
        "expected startup_failed with {reason:?} on the only ERROR line: {log}"
    );
}

/// Runs a server that cannot start, and checks that both the log and stderr say
/// why.
fn assert_reported(command: &mut Command, reason: &str) {
    let output = command.output().expect("run oxphp");
    assert_logged_once(&String::from_utf8_lossy(&output.stdout), reason);
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(
        stderr.contains(&format!("oxphp: {reason}")),
        "no reason on stderr: {stderr:?}"
    );
    assert_eq!(output.status.code(), Some(1));
}

fn set_nonblocking(pipe: &PipeWriter, on: bool) {
    let fd = pipe.as_raw_fd();
    // SAFETY: `fd` is open for as long as `pipe` is borrowed, and neither
    // command takes a pointer.
    let rc = unsafe {
        let flags = libc::fcntl(fd, libc::F_GETFL);
        let flags = if on {
            flags | libc::O_NONBLOCK
        } else {
            flags & !libc::O_NONBLOCK
        };
        libc::fcntl(fd, libc::F_SETFL, flags)
    };
    assert_eq!(rc, 0, "fcntl: {}", std::io::Error::last_os_error());
}

/// Writes until the pipe takes no more, a byte at a time so that no room is
/// left for a short line.
fn fill(pipe: &mut PipeWriter) {
    set_nonblocking(pipe, true);
    loop {
        match pipe.write(b"\n") {
            Ok(_) => {}
            Err(e) if e.kind() == ErrorKind::WouldBlock => break,
            Err(e) => panic!("filling the pipe: {e}"),
        }
    }
    // The flag belongs to the open pipe, so the child would inherit it and its
    // log writer would fail instead of waiting.
    set_nonblocking(pipe, false);
}

/// The log is written by a thread of its own, which an exit can outrun. A full
/// stdout holds that thread back every time, where on an idle one it loses the
/// race only now and then.
#[test]
fn a_config_error_reaches_the_log_before_the_process_exits() {
    // macOS checks a new binary the first time it runs, for longer than the wait
    // below: reading would start before the server got as far as its error.
    Command::new(env!("CARGO_BIN_EXE_oxphp"))
        .arg("--version")
        .output()
        .expect("run oxphp --version");

    let root = tempfile::tempdir().expect("tempdir");
    let (mut reader, mut writer) = std::io::pipe().expect("pipe");
    fill(&mut writer);

    let mut child = misconfigured_serve(&root)
        .stdout(writer)
        .stderr(Stdio::null())
        .spawn()
        .expect("spawn oxphp");

    // Well inside the second that dropping the guard waits for the log writer
    // (tracing-appender 0.2.5).
    let deadline = Instant::now() + Duration::from_millis(300);
    while child.try_wait().expect("try_wait").is_none() && Instant::now() < deadline {
        std::thread::sleep(Duration::from_millis(5));
    }

    let mut log = String::new();
    reader.read_to_string(&mut log).expect("read stdout");
    let status = child.wait().expect("wait");

    let log = log.trim();
    assert!(
        log.contains("config error") && log.contains(REASON),
        "the process exited ({status}) without logging the reason: {log:?}"
    );
    assert_logged_once(log, REASON);
    assert_eq!(status.code(), Some(1));
}

#[test]
fn a_config_error_is_reported_when_the_log_is_off() {
    let root = tempfile::tempdir().expect("tempdir");
    let output = misconfigured_serve(&root)
        .env("LOG_LEVEL", "off")
        .output()
        .expect("run oxphp");

    let stdout = String::from_utf8_lossy(&output.stdout);
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(stdout.is_empty(), "LOG_LEVEL=off still logged: {stdout:?}");
    assert!(
        stderr.contains(REASON),
        "the process exited ({}) without a reason on stderr: {stderr:?}",
        output.status
    );
    assert_eq!(output.status.code(), Some(1));
}

#[test]
fn an_address_in_use_is_logged() {
    let root = tempfile::tempdir().expect("tempdir");
    let taken = TcpListener::bind("127.0.0.1:0").expect("bind");
    let addr = taken.local_addr().expect("local_addr").to_string();
    assert_reported(
        serve(&root).env("LISTEN_ADDR", &addr),
        &format!("failed to bind {addr}"),
    );
}

/// Unlike a taken address, this one is found with the runtime already up, and
/// the PHP workers too in a build that has them.
#[test]
fn half_a_tls_pair_is_logged() {
    let root = tempfile::tempdir().expect("tempdir");
    assert_reported(
        serve(&root).env("TLS_CERT", "/cert.pem"),
        "TLS_CERT is set but TLS_KEY is missing",
    );
}

/// The log cannot report that it did not start.
#[test]
fn a_log_filter_error_is_reported_on_stderr() {
    let root = tempfile::tempdir().expect("tempdir");
    let output = serve(&root)
        .env("LOG_LEVEL", "a=b=c")
        .output()
        .expect("run oxphp");
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(
        stderr.starts_with("oxphp: error parsing level filter"),
        "no reason on stderr: {stderr:?}"
    );
    assert_eq!(output.status.code(), Some(1));
}

#[test]
fn a_closed_stderr_does_not_change_the_exit_code() {
    let root = tempfile::tempdir().expect("tempdir");
    let (reader, writer) = std::io::pipe().expect("pipe");
    drop(reader);
    let status = misconfigured_serve(&root)
        .stdout(Stdio::null())
        .stderr(writer)
        .status()
        .expect("run oxphp");
    assert_eq!(status.code(), Some(1));
}
