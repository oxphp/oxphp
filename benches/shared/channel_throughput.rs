//! `Channel` receive costs at the Rust level: `recv_many(10)` against ten
//! `try_recv()` calls, and a send + receive baseline.
//!
//! In `channel_recv_10` the batch is the slightly slower side, ~0.95× the speed
//! (Apple M-series, release build): `recv_many` takes the messages one by one
//! through `recv_blocking`, with the same locks as `try_recv`, and collects them
//! in a `Vec`.
//!
//! The batch pays off from PHP, where every `recv()` is also a method call that
//! returns a result object: there `recvMany(10)` is about 2× as fast as ten
//! `recv()` calls (arm64, PHP 8.4). This bench runs no PHP, so it cannot check
//! the 2× target for `recvMany(10)`.
//!
//! `channel_recv_10` also sends the ten messages it drains, which pulls its ratio
//! towards 1. One thread runs, where in the server others take the same locks and
//! cache lines.

use criterion::{criterion_group, criterion_main, Criterion};
use oxphp::plugins::ox_shared::types::channel::{ChannelInner, Payload};
use oxphp::plugins::ox_shared::types::timeout::Wait;
use std::sync::Arc;

#[global_allocator]
static GLOBAL: mimalloc::MiMalloc = mimalloc::MiMalloc;

fn bench_recv_single_vs_batched(c: &mut Criterion) {
    let ch = Arc::new(ChannelInner::new(1_000));

    let mut group = c.benchmark_group("channel_recv_10");

    // 10 individual try_recv calls on a pre-filled buffer.
    group.bench_function("10x_single", |b| {
        b.iter(|| {
            // Top up so the next drain has exactly 10 items.
            for i in 0..10u8 {
                let _ = ch.try_send(Payload::bytes_only(vec![i]));
            }
            for _ in 0..10 {
                let _ = ch.try_recv();
            }
        });
    });

    // Single recv_many(10, Forever) call. The buffer is already topped
    // up to 10 so no actual blocking happens — Wait::Forever just means
    // "no deadline", and recv_many returns as soon as the 10th item is
    // received.
    group.bench_function("batched_recv_many", |b| {
        b.iter(|| {
            for i in 0..10u8 {
                let _ = ch.try_send(Payload::bytes_only(vec![i]));
            }
            let _ = ch.recv_many(10, Wait::Forever);
        });
    });

    group.finish();
}

/// SPSC throughput baseline — measures steady-state cost of
/// send+recv for 10_000 small items on a pre-sized channel, driven
/// from a single thread so the result captures pure per-op overhead
/// (no lock contention). Extrapolate to 1M via Criterion's throughput
/// annotation on this group.
fn bench_spsc_throughput(c: &mut Criterion) {
    let mut group = c.benchmark_group("channel_spsc_throughput");
    group.throughput(criterion::Throughput::Elements(10_000));
    group.bench_function("send_recv_10k", |b| {
        let ch = ChannelInner::new(10_000);
        b.iter(|| {
            for i in 0..10_000u16 {
                let _ = ch.try_send(Payload::bytes_only(i.to_le_bytes().to_vec()));
            }
            for _ in 0..10_000 {
                let _ = ch.try_recv();
            }
        });
    });
    group.finish();
}

criterion_group!(benches, bench_recv_single_vs_batched, bench_spsc_throughput);
criterion_main!(benches);
