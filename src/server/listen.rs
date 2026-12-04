//! Listening sockets for the HTTP and internal servers.

use std::io;
use std::net::TcpListener;
use std::os::fd::AsRawFd;

/// Bind a non-blocking TCP listener whose accept queue is as long as the kernel
/// allows: `net.core.somaxconn` of the server's network namespace on Linux
/// (4096 by default since 5.4, 128 before), `kern.ipc.somaxconn` on macOS.
///
/// `std::net::TcpListener::bind` listens with a queue of 128 (std 1.91). Once
/// that queue is full, Linux drops every further SYN and the client sends it
/// again one second later, then three: a burst of new connections — clients
/// without keep-alive, a load balancer reconnecting after a deploy — waits
/// whole seconds on a server that has cores to spare.
pub fn bind_listener(addr: &str) -> io::Result<TcpListener> {
    let listener = TcpListener::bind(addr)?;
    // SAFETY: `listener` owns the descriptor for the whole call.
    // On a socket already listening, listen() only sets the backlog, and a
    // backlog above the limit is cut to the limit (read in Linux 5.4 and 6.12:
    // `__sys_listen()`, then `inet_listen()` / `__inet_listen_sk()` from 6.6;
    // xnu-12377: `solisten()`). `c_int::MAX` rather than -1, which POSIX reads
    // as 0.
    if unsafe { libc::listen(listener.as_raw_fd(), libc::c_int::MAX) } == -1 {
        return Err(io::Error::last_os_error());
    }
    listener.set_nonblocking(true)?;
    Ok(listener)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn listener_is_nonblocking() {
        let listener = bind_listener("127.0.0.1:0").unwrap();
        let err = listener.accept().unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::WouldBlock);
    }

    /// A queue of 128 holds 129 connections that nobody accepts; past that the
    /// kernel drops the SYN and `connect_timeout` runs out.
    #[cfg(target_os = "linux")]
    #[test]
    fn accept_queue_holds_more_than_std_default() {
        const CONNECTIONS: usize = 300;
        let somaxconn: usize = std::fs::read_to_string("/proc/sys/net/core/somaxconn")
            .ok()
            .and_then(|s| s.trim().parse().ok())
            .unwrap_or(0);
        if somaxconn < CONNECTIONS {
            eprintln!("skipped: net.core.somaxconn is {somaxconn}");
            return;
        }
        let listener = bind_listener("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let clients: Vec<_> = (0..CONNECTIONS)
            .map(|i| {
                std::net::TcpStream::connect_timeout(&addr, std::time::Duration::from_millis(500))
                    .unwrap_or_else(|e| panic!("connection {i} not queued: {e}"))
            })
            .collect();
        assert_eq!(clients.len(), CONNECTIONS);
    }
}
