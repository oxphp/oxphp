//! A configuration error stops `oxphp serve` before it listens, so what the
//! process prints on its way out is all an operator has to go on.

use std::io::{ErrorKind, PipeWriter, Read, Write};
use std::os::fd::AsRawFd;
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

const REASON: &str = "TRUSTED_PROXIES";

/// `oxphp serve` with a `TRUSTED_PROXIES` no parser accepts.
fn misconfigured_serve(document_root: &tempfile::TempDir) -> Command {
    let mut command = Command::new(env!("CARGO_BIN_EXE_oxphp"));
    command
        .arg("serve")
        // A setting of whoever runs the tests could stop the server on another
        // error first. LD_LIBRARY_PATH stays for a libphp.so installed where
        // the loader does not look by itself.
        .env_clear()
        .envs(std::env::var_os("LD_LIBRARY_PATH").map(|path| ("LD_LIBRARY_PATH", path)))
        .env("DOCUMENT_ROOT", document_root.path())
        .env("TRUSTED_PROXIES", "nonsense");
    command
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
