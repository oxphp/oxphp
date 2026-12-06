//! `Map::setMany()` against N individual `set()` calls.
//!
//! ### Rust FFI-level numbers (Apple M-series, release build)
//!
//! | N    | N×set    | setMany  | ratio |
//! |------|----------|----------|-------|
//! | 10   | ~ 830 ns | ~ 1.3 µs | ~0.7× |
//! | 100  | ~ 7.7 µs | ~ 11 µs  | ~0.7× |
//! | 1000 | ~ 78 µs  | ~ 111 µs | ~0.7× |
//!
//! At the Rust layer the batch is the slower path: the per-entry DashMap
//! shard lock + insert is O(N) in both, and the batch also decodes a
//! `[key, value]` list for every pair. What it saves is PHP's side of N
//! method calls, which this bench does not run.
//!
//! Grouping the batch by shard would take one lock per DashMap shard instead of
//! one per key. It needs the `raw-api` feature of `dashmap`, which is off.
//!
//! Both columns also empty the map after each round, which pulls the ratio
//! towards 1. One thread runs, where in the server others take the same shard
//! locks.
//!
//! ### From PHP
//!
//! `tests/php/shared/test_map_perf_set_many.php` measures both through the PHP
//! methods and asks for 3×, as each `set()` also pays for a method call and its
//! arguments. It is in no suite, and does not pass: 100 keys in one `setMany()`
//! take slightly longer than 100 `set()` calls (0.9×, arm64, PHP 8.5).

use criterion::{criterion_group, criterion_main, BenchmarkId, Criterion};
use oxphp::plugins::ox_shared::config::{LockDiagnosticsLevel, SharedConfig};
use oxphp::plugins::ox_shared::registry::{init_registry, Entry};
use oxphp::plugins::ox_shared::types::map::{
    oxphp_shared_map_clear, oxphp_shared_map_create, oxphp_shared_map_set,
    oxphp_shared_map_set_many,
};
use oxphp::plugins::ox_shared::value::{sv_to_portbuf, SharedArray, SharedValue};
use std::sync::Arc;

#[global_allocator]
static GLOBAL: mimalloc::MiMalloc = mimalloc::MiMalloc;

fn ensure_registry() {
    init_registry(SharedConfig {
        enabled: true,
        max_entries: 1_000_000,
        max_bytes: 1 << 30,
        metrics_enabled: false,
        introspection_enabled: false,
        introspection_preview_enabled: false,
        cycle_detect_depth: 16,
        cycle_detect_edges: 10_000,
        max_value_size: 1 << 20,
        max_channel_bytes: 64 << 20,
        lock_diagnostics: LockDiagnosticsLevel::Off,
        lock_poll_interval_ms: 100,
        preview_string_limit: 256,
        preview_array_limit: 20,
    });
}

/// Pre-encoded per-value portbuf payloads, keyed by stable
/// per-index strings. Mirrors what the PHP side does before calling
/// each single `set`.
fn build_single_payloads(n: usize) -> Vec<(String, Vec<u8>)> {
    (0..n)
        .map(|i| {
            let key = format!("k{i:05}");
            let val = sv_to_portbuf(&SharedValue::Long(i as i64));
            (key, val)
        })
        .collect()
}

/// Pre-encoded single portbuf payload covering all N pairs, a list of
/// `[key, value]` lists — this is what reaches `oxphp_shared_map_set_many`.
fn build_batch_payload(n: usize) -> Vec<u8> {
    let list = |int_keyed| {
        SharedValue::Array(Arc::new(SharedArray {
            int_keyed,
            ..Default::default()
        }))
    };
    let pairs = (0..n)
        .map(|i| {
            list(vec![
                SharedValue::String(Arc::from(format!("k{i:05}"))),
                SharedValue::Long(i as i64),
            ])
        })
        .collect();
    sv_to_portbuf(&list(pairs))
}

fn bench_map_set_many_vs_single(c: &mut Criterion) {
    ensure_registry();
    let mut group = c.benchmark_group("map_set_batch");

    for &n in &[10usize, 100, 1_000] {
        let singles = build_single_payloads(n);
        let batch_buf = build_batch_payload(n);

        // Path A: N FFI crossings, each with its own portbuf payload.
        group.bench_with_input(BenchmarkId::new("N_ffi_sets", n), &n, |b, _| {
            let mut id: *const Entry = std::ptr::null();
            let rc = unsafe { oxphp_shared_map_create(0, &mut id) };
            assert_eq!(rc, 0);
            b.iter(|| {
                for (k, v) in &singles {
                    let rc = unsafe {
                        oxphp_shared_map_set(
                            id,
                            1, // KEY_KIND_STR
                            0,
                            k.as_ptr(),
                            k.len(),
                            v.as_ptr(),
                            v.len(),
                        )
                    };
                    assert_eq!(rc, 0);
                }
                let mut removed: u64 = 0;
                unsafe { oxphp_shared_map_clear(id, &mut removed) };
            });
            unsafe { oxphp::plugins::ox_shared::registry::oxphp_shared_handle_drop(id) };
        });

        // Path B: single FFI crossing with the whole batch.
        group.bench_with_input(BenchmarkId::new("setMany_one_ffi", n), &n, |b, _| {
            let mut id: *const Entry = std::ptr::null();
            let rc = unsafe { oxphp_shared_map_create(0, &mut id) };
            assert_eq!(rc, 0);
            b.iter(|| {
                let mut inserted: u64 = 0;
                let rc = unsafe {
                    oxphp_shared_map_set_many(
                        id,
                        batch_buf.as_ptr(),
                        batch_buf.len(),
                        &mut inserted,
                    )
                };
                assert_eq!(rc, 0);
                assert_eq!(inserted as usize, n);
                let mut removed: u64 = 0;
                unsafe { oxphp_shared_map_clear(id, &mut removed) };
            });
            unsafe { oxphp::plugins::ox_shared::registry::oxphp_shared_handle_drop(id) };
        });
    }

    group.finish();
}

criterion_group!(benches, bench_map_set_many_vs_single);
criterion_main!(benches);
