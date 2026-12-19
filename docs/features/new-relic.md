---
title: New Relic
description: Send OxPHP's traces and request duration metric straight to New Relic's OTLP endpoint for transactions, error rate and distributed tracing, with no agent or collector.
---

# New Relic

OxPHP's [OpenTelemetry export](distributed-tracing.md#opentelemetry-integration) can send straight to New Relic's OTLP endpoint, with no agent and no collector in between. New Relic shows the service in its APM experience for OpenTelemetry: transactions, throughput, latency and error rate from the [request duration metric](distributed-tracing.md#request-duration-metric), and traces from the spans.

## Configuration

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.17.0
    environment:
      - OTEL_ENABLED=true
      - OTEL_SERVICE_NAME=my-app
      - OTEL_EXPORTER_OTLP_PROTOCOL=http/protobuf
      - OTEL_EXPORTER_OTLP_ENDPOINT=https://otlp.nr-data.net
      - OTEL_EXPORTER_OTLP_HEADERS=api-key=${NEW_RELIC_LICENSE_KEY}
      - OTEL_EXPORTER_OTLP_COMPRESSION=zstd
      - OTEL_METRICS_EXPORTER=otlp
      - OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE=delta
      - OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION=base2_exponential_bucket_histogram
      - OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT=4095
      - OTEL_APM_MESSAGE_MAX_BYTES=4095
      - OTEL_APM_STACKTRACE_MAX_BYTES=4095
```

Then name each request's route from PHP — see [Transactions need the route](#transactions-need-the-route).

| Setting | Why |
|---------|-----|
| `OTEL_EXPORTER_OTLP_ENDPOINT` | The endpoint of your account's region: `https://otlp.nr-data.net` (US), `https://otlp.eu01.nr-data.net` (EU), `https://otlp.jp.nr-data.net` (JP) or `https://gov-otlp.nr-data.net` (US FedRAMP). New Relic lists ports 443, 4317 and 4318 for each; 443 takes both protocols, and an `https://` URL without a port uses it. With `http/protobuf` OxPHP sends spans to `/v1/traces` and the metric to `/v1/metrics` under it |
| `OTEL_EXPORTER_OTLP_PROTOCOL=http/protobuf` | New Relic recommends OTLP over HTTP across the public internet: proxies, firewalls and load balancers on the way can mishandle long-lived gRPC connections. OxPHP's default is `grpc` |
| `OTEL_EXPORTER_OTLP_HEADERS=api-key=…` | The license key of the account the data goes to. A missing or wrong key is refused: the [export error](distributed-tracing.md#span-export-errors-in-the-log) reads `status code: 401` or `403` over `http/protobuf`, `gRPC code: Unauthenticated` or `PermissionDenied` over gRPC |
| `OTEL_EXPORTER_OTLP_COMPRESSION=zstd` | New Relic takes `gzip` and `zstd`, and recommends `zstd`. It refuses a request of 1 MB (10^6 bytes) or more with an error status, or the request runs into the export timeout first. A span export carries up to `OTEL_BSP_MAX_EXPORT_BATCH_SIZE` spans, 512 by default; lower it if requests with many APM spans make exports of that size fail |
| `OTEL_METRICS_EXPORTER=otlp` | Exports `http.server.request.duration`, which New Relic builds the service's transactions from. OxPHP exports no metric without it |
| `OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE=delta` | New Relic recommends delta temporality: its metrics are delta, and cumulative metrics raise the data ingested |
| `OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION=base2_exponential_bucket_histogram` | New Relic recommends exponential histograms, whose buckets follow the range of the durations recorded, over fixed bounds |
| `OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT=4095` | New Relic truncates a string attribute value longer than 4095 characters and records an `NrIntegrationError` for it. The limit cuts such values of spans and span events in OxPHP before they are sent; the metric's attributes and the resource are not cut |
| `OTEL_APM_MESSAGE_MAX_BYTES=4095`, `OTEL_APM_STACKTRACE_MAX_BYTES=4095` | The caps of an `exception` event's message and stacktrace, 4096 and 8192 bytes by default, mark the cut with `…(truncated)`. They count bytes, and a character takes at least one, so at 4095 a value is cut by its cap, marker included, and the length limit above leaves it whole |

The other variables of the [OpenTelemetry plugin](distributed-tracing.md#opentelemetry-plugin) keep their defaults.

## Where New Relic Takes Each View From

| In New Relic | Built from | What OxPHP sends |
|--------------|-----------|------------------|
| Transactions, throughput and latency, the Summary page | The `http.server.request.duration` metric | Every request the server handles, whether the sampler kept its trace or not |
| A transaction's name | `WebTransaction/server/{http.request.method} {http.route}`, from the metric's attributes | The route set with `oxphp_apm_route()`; without one the name ends in `unknown` |
| Error rate | Metric points that carry `error.type` | `error.type` on a `5xx` response |
| Errors inbox | Spans whose status is `ERROR` | The root span of a `5xx` response, and other spans set to error |
| Distributed tracing | Spans | The spans of the requests the sampler kept |

New Relic's documentation derives web transactions from spans for its main APM pages only for OpenTelemetry Ruby, which has no metrics: without `OTEL_METRICS_EXPORTER=otlp`, OxPHP's service has traces, but its Summary and Transactions pages have no transactions. Only the older Span View (Legacy), which New Relic says will be phased out, charts transactions from spans. Spans still drive views such as a transaction's segment breakdown, and the database page when database calls come with no metric of their own; New Relic builds those from the requests the sampler kept.

A `4xx` response is not an error in either view, as the HTTP semantic conventions have it for a server.

## Transactions Need the Route

New Relic names a transaction from the route, not from the path. A request whose script set no route is counted in `WebTransaction/server/GET unknown`, together with every other `GET` without one. Call [`oxphp_apm_route()`](../php/functions.md#oxphp_apm_route) once the router has matched, before the handler runs:

```php
<?php
oxphp_apm_route('/users/{id}');
// The transaction is "WebTransaction/server/GET /users/{id}"
```

The route must be the template, never the path with its IDs in it: each distinct route becomes a transaction, and a series of the metric, of its own. `oxphp_apm_route()` works whether or not `OTEL_APM_ENABLED` is on.

## Sampling

The metric counts every request the server handles, and the sampler decides only which requests get spans. With `OTEL_TRACES_SAMPLER_ARG=0.1`, transactions, latency and error rate still cover all the traffic, while about one trace in ten is kept, and the errors inbox shows the errors of those traces only.

## Things to Know

- **Streamed responses.** A transaction's duration is the root span's: from when the request arrived to when OxPHP handed its response to the connection. For a streamed response, or a script that goes on after `oxphp_finish_request()`, it is the time to the response's headers. See [Request Duration Metric](distributed-tracing.md#request-duration-metric).
- **`telemetry.sdk.language` is `rust`**, the language of the OpenTelemetry library that exports, and New Relic uses it as the service's language tag. It also drives New Relic's runtime-specific pages, which its documentation describes for Java and Go. `OTEL_RESOURCE_ATTRIBUTES=telemetry.sdk.language=php` makes the tag `php`.
- **`service.instance.id`** is copied onto New Relic's APM metrics, so each server instance can be told apart. OxPHP draws a new one at every start; set `service.instance.id` in `OTEL_RESOURCE_ATTRIBUTES`, such as to the pod name, for one that outlives a restart. See [Resource](distributed-tracing.md#resource).
- **Export failures** are counted on `/metrics`: `oxphp_otel_export_failures_total` for spans and `oxphp_otel_metric_export_failures_total` for the metric — see [OpenTelemetry Export Metrics](../operations/metrics.md#opentelemetry-export-metrics). New Relic answers a request once it has checked the key, the size and the rate limit, and checks the data itself afterwards, so an export that succeeded can still be dropped there; it records such problems as `NrIntegrationError` events.

## See Also

- [Distributed Tracing & APM](distributed-tracing.md) -- the OpenTelemetry plugin, its variables, spans and metric
- [PHP Functions](../php/functions.md#oxphp_apm_route) -- `oxphp_apm_route()`
- [Configuration Reference](../operations/configuration.md) -- all environment variables
