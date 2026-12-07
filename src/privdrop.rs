//! In-binary privilege drop for `oxphp serve --user=...`.
//!
//! Binds privileged sockets as root at startup, then permanently drops to a
//! non-root user/group before any request-handling thread is spawned. OxPHP is
//! single-process — "workers" are OS threads — so `setuid` demotes the *entire*
//! process (glibc/musl broadcast it to every live thread). The drop is meant to
//! run while single-threaded (only the logging writer thread may be alive), so
//! the only thing that ever needs root is binding the listener at startup.

use oxphp::cli::{DropIntent, DropTarget};
use oxphp::types::BoxError;

/// Permanently drop to the target user/group. Call this while the process is
/// effectively single-threaded (before spawning workers, the runtime, or the
/// async pool) and as root.
///
/// A target the process already runs as (`--user=root`) changes no ids: asking
/// for the same ones again would still need `CAP_SETGID`, and would replace the
/// supplementary groups the process was given.
#[cfg(unix)]
pub fn drop_to(t: &DropTarget) -> Result<(), BoxError> {
    // SAFETY: geteuid is async-signal-safe and never fails.
    if unsafe { libc::geteuid() } != 0 {
        return Err("--user requires starting as root".into());
    }
    if !runs_as(t) {
        switch_ids(t).map_err(|e| e.message)?;
    }
    finish_drop(t)
}

/// True when the real and effective ids are the target's.
#[cfg(unix)]
fn runs_as(t: &DropTarget) -> bool {
    // SAFETY: these four getters take no arguments and never fail.
    let (ruid, euid, rgid, egid) = unsafe {
        (
            libc::getuid(),
            libc::geteuid(),
            libc::getgid(),
            libc::getegid(),
        )
    };
    (ruid, euid) == (t.uid, t.uid) && (rgid, egid) == (t.gid, t.gid)
}

/// The gid and supplementary groups of the process.
#[cfg(unix)]
#[derive(PartialEq, Eq)]
struct GroupIds {
    gid: libc::gid_t,
    supplementary: Vec<libc::gid_t>,
}

#[cfg(unix)]
impl GroupIds {
    fn current() -> std::io::Result<Self> {
        // SAFETY: with size 0 getgroups only returns the number of groups.
        let count = unsafe { libc::getgroups(0, std::ptr::null_mut()) };
        if count < 0 {
            return Err(std::io::Error::last_os_error());
        }
        let mut supplementary = vec![0 as libc::gid_t; count as usize];
        // SAFETY: the buffer has room for the `count` entries asked for.
        if unsafe { libc::getgroups(count, supplementary.as_mut_ptr()) } != count {
            return Err(std::io::Error::last_os_error());
        }
        Ok(Self {
            // SAFETY: getegid never fails.
            gid: unsafe { libc::getegid() },
            supplementary,
        })
    }

    /// Put these groups back if the process has others now. Unchanged groups are
    /// left alone: setting them needs `CAP_SETGID`, which a process refused at the
    /// first step of a drop may not have.
    fn restore(&self) -> std::io::Result<()> {
        if Self::current()? == *self {
            return Ok(());
        }
        // The gid first: setgroups can fail on its own. A group that the user
        // namespace does not map reads back as the overflow gid (65534), which
        // setgroups refuses unless the namespace maps that one.
        // SAFETY: setgid with a plain gid value.
        if unsafe { libc::setgid(self.gid) } != 0 {
            return Err(std::io::Error::last_os_error());
        }
        // SAFETY: the pointer and length describe `supplementary`. `as _` adapts
        // the length to the platform's type (size_t on Linux, c_int on macOS).
        if unsafe { libc::setgroups(self.supplementary.len() as _, self.supplementary.as_ptr()) }
            != 0
        {
            return Err(std::io::Error::last_os_error());
        }
        Ok(())
    }
}

/// Why the ids were not switched.
#[cfg(unix)]
struct SwitchError {
    message: String,
    /// The kernel does not let this process have the ids: it lacks the capability
    /// (EPERM), or its user namespace does not map them (EINVAL). Any other error,
    /// such as an unreadable /etc/group, says nothing about that.
    refused: bool,
}

#[cfg(unix)]
impl SwitchError {
    fn new(call: &str, error: std::io::Error) -> Self {
        Self {
            message: format!("{call} failed: {error}"),
            refused: matches!(error.raw_os_error(), Some(libc::EPERM | libc::EINVAL)),
        }
    }
}

/// Switch to the target's groups, gid and uid. When a step fails, the process is
/// still root, and the groups already changed are put back.
#[cfg(unix)]
fn switch_ids(t: &DropTarget) -> Result<(), SwitchError> {
    let before = GroupIds::current().map_err(|e| SwitchError::new("getgroups", e))?;
    set_ids(t).map_err(|mut error| {
        if let Err(e) = before.restore() {
            error.message += &format!("; restoring the original groups failed: {e}");
        }
        error
    })
}

/// The order is security-critical: `initgroups → setgid → setuid`. Using
/// `setuid` (not `seteuid`) drops the real, effective, and saved uids together,
/// so the drop cannot be undone.
#[cfg(unix)]
fn set_ids(t: &DropTarget) -> Result<(), SwitchError> {
    // 1. Supplementary groups FIRST — this needs root and would fail once the
    //    uid is dropped.
    match &t.user {
        // Named user: install its full supplementary group list (nginx-like).
        Some(name) => {
            // SAFETY: `name` is a valid NUL-terminated CString; `gid` is plain.
            // `as _` adapts to the platform's basegroup type (gid_t on Linux,
            // c_int on macOS).
            if unsafe { libc::initgroups(name.as_ptr(), t.gid as _) } != 0 {
                return Err(SwitchError::new(
                    "initgroups",
                    std::io::Error::last_os_error(),
                ));
            }
        }
        // Bare numeric uid with no passwd entry: there is no list to expand, so
        // restrict the process to just its primary group (least privilege).
        None => {
            let groups = [t.gid];
            // SAFETY: `groups` is a 1-element array matching the given length.
            if unsafe { libc::setgroups(1, groups.as_ptr()) } != 0 {
                return Err(SwitchError::new(
                    "setgroups",
                    std::io::Error::last_os_error(),
                ));
            }
        }
    }

    // 2. gid before uid.
    // SAFETY: setgid with a plain gid value.
    if unsafe { libc::setgid(t.gid) } != 0 {
        let error = std::io::Error::last_os_error();
        return Err(SwitchError::new(&format!("setgid({})", t.gid), error));
    }

    // 3. uid last; setuid drops real+effective+saved → irreversible.
    // SAFETY: setuid with a plain uid value.
    if unsafe { libc::setuid(t.uid) } != 0 {
        let error = std::io::Error::last_os_error();
        return Err(SwitchError::new(&format!("setuid({})", t.uid), error));
    }
    Ok(())
}

/// Verify the drop and lock it in. An error here is fatal whoever asked for the
/// drop: the ids were switched, and the process can still become root.
#[cfg(unix)]
fn finish_drop(t: &DropTarget) -> Result<(), BoxError> {
    // Paranoid verify: after dropping to a non-root uid, regaining root via
    // setuid(0) MUST fail. If it succeeds the drop did not stick — abort.
    // SAFETY: setuid(0) is a probe; success here is a fatal security failure.
    if t.uid != 0 && unsafe { libc::setuid(0) } == 0 {
        return Err("privilege drop failed: process regained root".into());
    }

    // Defense in depth (Linux only): forbid regaining privileges later via
    // setuid/file-capability binaries.
    #[cfg(target_os = "linux")]
    // SAFETY: PR_SET_NO_NEW_PRIVS takes plain integers and no pointers. The flag
    // must be 1 and the unused arguments 0, or the kernel answers EINVAL.
    // Best-effort — failure is non-fatal.
    unsafe {
        libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    }

    // `privilege_drop` in the log means the process is no longer root.
    let (event, outcome) = if t.uid == 0 {
        ("privilege_drop_opted_out", "staying root:")
    } else {
        ("privilege_drop", "dropped privileges to")
    };
    tracing::info!(
        event,
        uid = t.uid,
        gid = t.gid,
        user = t.user.as_ref().and_then(|c| c.to_str().ok()).unwrap_or(""),
        "{outcome} uid={} gid={}",
        t.uid,
        t.gid,
    );
    Ok(())
}

/// Non-unix stub. `--user` is rejected at parse time on these platforms, but a
/// stub keeps the `main()` call site cross-platform.
#[cfg(not(unix))]
pub fn drop_to(_t: &DropTarget) -> Result<(), BoxError> {
    Err("privilege drop is not supported on this platform".into())
}

/// Default user for the no-`--user` best-effort drop.
#[cfg(unix)]
const DEFAULT_DROP_USER: &str = "www-data";

/// Outcome of evaluating the best-effort default drop.
#[cfg(unix)]
#[derive(Debug, PartialEq, Eq)]
enum DropPlan {
    /// Not root — already running unprivileged; skip.
    Skip,
    /// Root but the default user does not resolve — stay root, warn.
    StayRoot,
    /// Root and the default user resolved — drop to it.
    Drop(DropTarget),
}

/// Pure decision for the default (`www-data`) drop, split out so the branch
/// logic is unit-testable without performing a real `setuid`.
#[cfg(unix)]
fn plan_default_drop(is_root: bool, resolved: Option<DropTarget>) -> DropPlan {
    match (is_root, resolved) {
        (false, _) => DropPlan::Skip,
        (true, None) => DropPlan::StayRoot,
        (true, Some(t)) => DropPlan::Drop(t),
    }
}

/// Warn that the default drop is impossible. Returns the text when the log does
/// not take it, as under `LOG_LEVEL=error` or in `run`, which has no log.
#[cfg(unix)]
fn warn_stays_root(event: &str, error: Option<&str>, reason: &str) -> Option<String> {
    // The current gid, because `--user=root` switches to root's own group where
    // that is another one, and the kernel can refuse that as well.
    // SAFETY: getegid never fails.
    let gid = unsafe { libc::getegid() };
    let warning = format!(
        "running as root: {reason}, start as a non-root user, or pass --user=0:{gid} to keep \
         root on purpose."
    );
    if !tracing::enabled!(tracing::Level::WARN) {
        return Some(warning);
    }
    tracing::warn!(event, user = DEFAULT_DROP_USER, error, "{warning}");
    None
}

/// Apply a [`DropIntent`]. `Explicit` is fail-fast (delegates to `drop_to`).
/// `DefaultWwwData` is best-effort: it resolves `www-data` at call time, and a
/// drop that is impossible — no such user, or the kernel refuses to switch —
/// leaves the process root with a warning. Already non-root, it skips silently.
/// A drop that fails for another reason, or that can be undone, is an error.
///
/// `Some` is a warning that did not reach the log, for the caller to print.
#[cfg(unix)]
pub fn apply_drop(intent: &DropIntent) -> Result<Option<String>, BoxError> {
    match intent {
        DropIntent::Explicit(t) => drop_to(t).map(|()| None),
        DropIntent::DefaultWwwData => {
            // SAFETY: geteuid is async-signal-safe and never fails.
            let is_root = unsafe { libc::geteuid() } == 0;
            let resolved = DEFAULT_DROP_USER.parse::<DropTarget>().ok();
            match plan_default_drop(is_root, resolved) {
                DropPlan::Skip => {
                    tracing::debug!(
                        event = "privilege_drop_skipped",
                        "not started as root; running as the current user"
                    );
                    Ok(None)
                }
                DropPlan::StayRoot => Ok(warn_stays_root(
                    "privilege_drop_unavailable",
                    None,
                    &format!("user '{DEFAULT_DROP_USER}' not found. Pass --user=<name|uid>"),
                )),
                DropPlan::Drop(t) => match switch_ids(&t) {
                    Ok(()) => finish_drop(&t).map(|()| None),
                    Err(error) if error.refused => Ok(warn_stays_root(
                        "privilege_drop_refused",
                        Some(&error.message),
                        &format!(
                            "the kernel refused to drop privileges to '{DEFAULT_DROP_USER}' \
                             ({}). The drop needs CAP_SETUID and CAP_SETGID and, in a user \
                             namespace, a mapping for that user. Provide them",
                            error.message
                        ),
                    )),
                    Err(error) => Err(error.message.into()),
                },
            }
        }
    }
}

/// Non-unix stub. Explicit `--user` is rejected at parse time on these
/// platforms; the default intent is a no-op.
#[cfg(not(unix))]
pub fn apply_drop(intent: &DropIntent) -> Result<Option<String>, BoxError> {
    match intent {
        DropIntent::Explicit(t) => drop_to(t).map(|()| None),
        DropIntent::DefaultWwwData => Ok(None),
    }
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;

    #[test]
    fn rejects_when_not_root() {
        // Only meaningful as a non-root process. If the test runner happens to
        // be root we must NOT actually drop — that would demote the test
        // process — so skip; the real drop path is covered by a root-capable
        // integration environment, not the host unit suite.
        // SAFETY: geteuid never fails.
        if unsafe { libc::geteuid() } == 0 {
            return;
        }
        let target = DropTarget {
            uid: 12345,
            gid: 12345,
            user: None,
        };
        let err = drop_to(&target).expect_err("non-root drop must fail, never silently no-op");
        assert!(err.to_string().contains("root"));
    }

    fn sample_target() -> DropTarget {
        DropTarget {
            uid: 82,
            gid: 82,
            user: None,
        }
    }

    #[test]
    fn plan_nonroot_always_skips() {
        assert_eq!(plan_default_drop(false, None), DropPlan::Skip);
        assert_eq!(
            plan_default_drop(false, Some(sample_target())),
            DropPlan::Skip
        );
    }

    #[test]
    fn plan_root_without_user_stays_root() {
        assert_eq!(plan_default_drop(true, None), DropPlan::StayRoot);
    }

    #[test]
    fn plan_root_with_user_drops() {
        assert_eq!(
            plan_default_drop(true, Some(sample_target())),
            DropPlan::Drop(sample_target())
        );
    }
}
