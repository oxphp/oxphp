//! PHP worker pool configuration.
//!
//! `WorkerMode` lives here (not in the executor) so `Config::from_env()`
//! can parse `PHP_WORKERS` exactly once and hand the result to
//! `SapiExecutor::new()`. Always compiled, including without the `php`
//! feature, so `cargo test --no-default-features` can exercise the parser.

use std::fmt;

/// Worker scaling mode parsed from `PHP_WORKERS` env var.
#[derive(Debug, Clone, PartialEq)]
pub enum WorkerMode {
    /// Fixed number of workers.
    Static(usize),
    /// Dynamic scaling between min and max.
    Dynamic { min: usize, max: usize },
}

impl WorkerMode {
    /// Initial worker count: exact for static, min for dynamic.
    pub fn worker_count(&self) -> usize {
        match self {
            WorkerMode::Static(n) => *n,
            WorkerMode::Dynamic { min, .. } => *min,
        }
    }

    /// Maximum worker count: exact for static, max for dynamic.
    pub fn max_worker_count(&self) -> usize {
        match self {
            WorkerMode::Static(n) => *n,
            WorkerMode::Dynamic { max, .. } => *max,
        }
    }
}

impl fmt::Display for WorkerMode {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            WorkerMode::Static(n) => write!(f, "{n}"),
            WorkerMode::Dynamic { min, max } => write!(f, "{min}:{max}"),
        }
    }
}

/// The most workers the static default gives. What is sized from the pool —
/// the queue and HTTP/2 stream defaults, the database connections — grows with
/// it, and the largest host the default was measured on had 16 CPUs.
pub const DEFAULT_WORKERS_CAP: usize = 32;

/// Static pool size when `PHP_WORKERS` is unset or `0`: twice the CPUs, from 1
/// to [`DEFAULT_WORKERS_CAP`]. Too few workers cost capacity at once — a pool
/// of half the cores lost 19% of the peak rate on a framework page and 43% on a
/// page waiting for its database — while a pool past the cores costs only a
/// few percent of CPU per request.
pub fn default_static_workers(cpus: usize) -> usize {
    cpus.saturating_mul(2).clamp(1, DEFAULT_WORKERS_CAP)
}

/// Parse `PHP_WORKERS` env var into a `WorkerMode`.
///
/// Formats:
/// - `""` or `"0"` → Static([`default_static_workers`])
/// - `"N"` → Static(N)
/// - `"MIN:MAX"` → Dynamic { min, max }
/// - `"0:0"` → Dynamic { min: cpu/4 (min 1), max: [`default_static_workers`],
///   raised to `min` if below it }; a `0` on one side alone gets the same
pub fn parse_php_workers(val: &str) -> Result<WorkerMode, String> {
    let cpu = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(4);
    parse_php_workers_for(val, cpu)
}

fn parse_php_workers_for(val: &str, cpu: usize) -> Result<WorkerMode, String> {
    if let Some((left, right)) = val.split_once(':') {
        if left.is_empty() || right.is_empty() {
            return Err(format!(
                "invalid PHP_WORKERS: '{val}' (both MIN and MAX required)"
            ));
        }
        let min_raw: usize = left.parse().map_err(|_| format!("invalid MIN: '{left}'"))?;
        let max_raw: usize = right
            .parse()
            .map_err(|_| format!("invalid MAX: '{right}'"))?;
        let min = if min_raw == 0 {
            (cpu / 4).max(1)
        } else {
            min_raw
        };
        // The static default, cap included, and never below the minimum.
        let max = if max_raw == 0 {
            default_static_workers(cpu).max(min)
        } else {
            max_raw
        };
        if min > max {
            return Err(format!("PHP_WORKERS: min ({min}) > max ({max})"));
        }
        Ok(WorkerMode::Dynamic { min, max })
    } else {
        let n: usize = val
            .parse()
            .map_err(|_| format!("invalid PHP_WORKERS: '{val}'"))?;
        let count = if n == 0 {
            default_static_workers(cpu)
        } else {
            n
        };
        Ok(WorkerMode::Static(count))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_static_positive() {
        assert_eq!(parse_php_workers("8").unwrap(), WorkerMode::Static(8));
        assert_eq!(parse_php_workers("1").unwrap(), WorkerMode::Static(1));
    }

    #[test]
    fn parse_static_zero_uses_default() {
        let cpu = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4);
        assert_eq!(
            parse_php_workers("0").unwrap(),
            WorkerMode::Static(default_static_workers(cpu))
        );
    }

    #[test]
    fn default_static_workers_is_twice_the_cpus_up_to_the_cap() {
        assert_eq!(default_static_workers(0), 1);
        assert_eq!(default_static_workers(1), 2);
        assert_eq!(default_static_workers(4), 8);
        assert_eq!(default_static_workers(16), 32);
        assert_eq!(default_static_workers(64), DEFAULT_WORKERS_CAP);
    }

    #[test]
    fn parse_dynamic_explicit() {
        assert_eq!(
            parse_php_workers("2:16").unwrap(),
            WorkerMode::Dynamic { min: 2, max: 16 }
        );
        assert_eq!(
            parse_php_workers("4:4").unwrap(),
            WorkerMode::Dynamic { min: 4, max: 4 }
        );
    }

    #[test]
    fn parse_dynamic_auto_min_uses_default() {
        let cpu = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4);
        assert_eq!(
            parse_php_workers("0:16").unwrap(),
            WorkerMode::Dynamic {
                min: (cpu / 4).max(1),
                max: 16,
            }
        );
    }

    #[test]
    fn parse_dynamic_auto_max_uses_default() {
        let cpu = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4);
        assert_eq!(
            parse_php_workers("2:0").unwrap(),
            WorkerMode::Dynamic {
                min: 2,
                max: default_static_workers(cpu).max(2),
            }
        );
    }

    #[test]
    fn parse_dynamic_both_auto() {
        let cpu = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4);
        assert_eq!(
            parse_php_workers("0:0").unwrap(),
            WorkerMode::Dynamic {
                min: (cpu / 4).max(1),
                max: default_static_workers(cpu).max((cpu / 4).max(1)),
            }
        );
    }

    #[test]
    fn dynamic_auto_max_has_the_static_default_s_cap() {
        // What is sized from the maximum — HTTP/2 streams, slot tables, the
        // database connections each worker opens — grows with it, and the
        // static default stops at the cap for that reason.
        assert_eq!(
            parse_php_workers_for("0:0", 64).unwrap(),
            WorkerMode::Dynamic {
                min: 16,
                max: DEFAULT_WORKERS_CAP
            }
        );
        assert_eq!(
            parse_php_workers_for("4:0", 64).unwrap(),
            WorkerMode::Dynamic {
                min: 4,
                max: DEFAULT_WORKERS_CAP
            }
        );
        assert_eq!(
            parse_php_workers_for("4:0", 4).unwrap(),
            WorkerMode::Dynamic { min: 4, max: 8 },
            "below the cap it is twice the CPUs, as before"
        );
    }

    #[test]
    fn dynamic_auto_max_is_never_below_the_minimum() {
        // An automatic maximum must not turn an explicit minimum into an error.
        assert_eq!(
            parse_php_workers_for("40:0", 64).unwrap(),
            WorkerMode::Dynamic { min: 40, max: 40 }
        );
        assert_eq!(
            parse_php_workers_for("0:0", 256).unwrap(),
            WorkerMode::Dynamic { min: 64, max: 64 }
        );
    }

    #[test]
    fn parse_rejects_min_gt_max() {
        assert!(parse_php_workers("16:8").is_err());
    }

    #[test]
    fn parse_rejects_malformed() {
        assert!(parse_php_workers("abc").is_err());
        assert!(parse_php_workers(":8").is_err());
        assert!(parse_php_workers("8:").is_err());
        assert!(parse_php_workers("x:y").is_err());
    }

    #[test]
    fn worker_count_returns_min() {
        assert_eq!(WorkerMode::Static(4).worker_count(), 4);
        assert_eq!(WorkerMode::Dynamic { min: 2, max: 16 }.worker_count(), 2);
    }

    #[test]
    fn max_worker_count_returns_max() {
        assert_eq!(WorkerMode::Static(4).max_worker_count(), 4);
        assert_eq!(
            WorkerMode::Dynamic { min: 2, max: 16 }.max_worker_count(),
            16
        );
    }

    #[test]
    fn display_formats() {
        assert_eq!(WorkerMode::Static(4).to_string(), "4");
        assert_eq!(WorkerMode::Dynamic { min: 2, max: 16 }.to_string(), "2:16");
    }
}
