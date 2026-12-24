---
title: Distributed Tracing & APM
description: W3C Trace Context propagation, OpenTelemetry integration, automatic instrumentation, PHP tracing SDK, and end-to-end observability with OxPHP.
---

# Distributed Tracing & APM

OxPHP supports W3C Trace Context propagation, OpenTelemetry (OTel) export, and built-in Application Performance Monitoring (APM). Incoming `traceparent` headers are parsed and continued, trace IDs are available in PHP via `$_SERVER`, access logs include trace fields, and spans can be exported to Jaeger, Grafana Tempo, Zipkin, or any OTLP-compatible backend.

The APM plugin adds three layers of tracing on top of the OTel foundation:

- **Automatic instrumentation** — internal PHP functions (PDO, mysqli, cURL, Redis, Memcached, file I/O) are hooked at the engine level; every call becomes a span with zero code changes
- **Attribute-based tracing** — annotate any PHP function or method with `#[OxPHP\Apm\Trace]` to create spans automatically
- **PHP SDK** — 11 `oxphp_apm_*()` functions for manual span creation, attributes, events, error recording, and the request's route

## How It Works

1. **Incoming request** — OxPHP reads the `traceparent` and `tracestate` headers per the W3C Trace Context specification. A `tracestate` sent on several header lines is read as one list, the lines joined with `,` in the order they came
2. **New span** — a new span ID is generated for this hop. The incoming span ID becomes the parent
3. **Sampling decision** — with the OTel plugin enabled, the configured sampler (`OTEL_TRACES_SAMPLER`) decides now, from the incoming parent, whether the request is sampled. The decision is the sampled flag of the `traceparent` this hop hands on: in `$_SERVER`, in `oxphp_apm_header()` and in the response
4. **Propagation to PHP** — trace IDs are injected into `$_SERVER['OXPHP_TRACE_ID']`, `$_SERVER['OXPHP_SPAN_ID']`, and `$_SERVER['OXPHP_PARENT_SPAN_ID']`, and the `traceparent` to send downstream into `$_SERVER['OXPHP_TRACEPARENT']`
5. **Access log** — structured JSON logs include `trace_id` and `span_id` fields for log correlation
6. **Response headers** — the updated `traceparent` header (with OxPHP's span ID) is added to the response, so downstream services can continue the trace
7. **OTel export** (optional) — when the OTel plugin is enabled, each sampled request becomes a span exported via OTLP with HTTP semantic convention attributes. A request the sampler did not sample exports no span: neither its own nor the APM spans recorded inside it. With `OTEL_METRICS_EXPORTER=otlp` it is still counted in the [request duration metric](#request-duration-metric). With `OTEL_LOGS_EXPORTER=otlp` what PHP logs while it runs is exported as [log records](#php-logs) in its trace, sampled or not

If no `traceparent` header is present, OxPHP generates a new trace ID and span ID, starting a fresh trace.

## Configuration

### W3C Trace Context (Built-in)

| Variable | Default | Description |
|----------|---------|-------------|
| `TRACE_CONTEXT` | `false` | Enable W3C Trace Context propagation. Set to `true` or `1` |

### OpenTelemetry Plugin

The OTel plugin is a compile-time feature (`plugin-otel`). When enabled, it automatically turns on trace-context propagation (the same effect as setting `TRACE_CONTEXT=true`).

| Variable | Default | Description |
|----------|---------|-------------|
| `OTEL_ENABLED` | `false` | Enable the OpenTelemetry plugin. Boolean — see [Boolean values](../operations/configuration.md#boolean-values) |
| `OTEL_EXPORTER_OTLP_PROTOCOL` | `grpc` | Export protocol: `grpc` or `http/protobuf`, in any letter case. `http/json` is not supported: it is logged at warn level and exported as `http/protobuf`, to the same endpoint |
| `OTEL_EXPORTER_OTLP_ENDPOINT` | `http://localhost:4317` (gRPC) or `http://localhost:4318` (HTTP) | OTLP collector endpoint. With `http/protobuf` this is the collector's base URL, and spans are sent to `/v1/traces` under it, the [request duration metric](#request-duration-metric) to `/v1/metrics` and [PHP's log records](#php-logs) to `/v1/logs`, as the OTLP specification prescribes: `http://collector:4318` sends to `http://collector:4318/v1/traces`, and `https://collector/otlp?token=t` to `https://collector/otlp/v1/traces?token=t`. An `https://` URL is exported over TLS on both transports, verified against the system trust store (the runtime image must ship a CA bundle such as `ca-certificates` — the official image installs it; an `http://` endpoint needs none); custom CA bundles and mTLS are not yet supported. `/config` shows the URL spans are sent to, as `metrics_endpoint` the one the metric is, and as `logs_endpoint` the one log records are. It and OxPHP's log lines show the URL's user name and password, query and fragment as `***`; the OpenTelemetry library's own debug-level lines name the URL as set |
| `OTEL_EXPORTER_OTLP_TIMEOUT` | `10000` | Export timeout in milliseconds. Over gRPC it also bounds connecting to the collector, TLS handshake included, so keep it above the time that takes; an attempt that has to connect first can take up to twice the timeout. Over gRPC an export the collector does not answer within it has the next one go out on a new connection, and on Linux it also sets how soon a connection that stopped taking data is closed — see [Span export errors in the log](#span-export-errors-in-the-log). `0` means no limit, which stands for 2147483647 ms (about 24.8 days), and over gRPC on Linux leaves closing a dead connection to the system's TCP settings: a collector that takes the request and never answers then holds up every export after it, and spans that arrive meanwhile wait in the batch queue and are dropped when it is full. A value that is not a whole number from 0 to 2147483647, such as `10s` or `-1`, is logged at warn level and ignored |
| `OTEL_EXPORTER_OTLP_HEADERS` | *(unset)* | Headers sent with every export, such as an API key: `key=value,key2=value2`. Values are percent-decoded: `%20` is a space, `%2C` a comma |
| `OTEL_EXPORTER_OTLP_INSECURE` | `false` | Over gRPC, for an endpoint without a scheme, such as `collector:4317`: `true`, in any letter case, reaches it without TLS, as `http://collector:4317`; otherwise it is reached over TLS, as `https://collector:4317`. An endpoint that names its scheme is not affected. A value other than `true` or `false` is logged at warn level and read as `false` |
| `OTEL_EXPORTER_OTLP_TRACES_PROTOCOL`, `OTEL_EXPORTER_OTLP_TRACES_ENDPOINT`, `OTEL_EXPORTER_OTLP_TRACES_TIMEOUT`, `OTEL_EXPORTER_OTLP_TRACES_HEADERS`, `OTEL_EXPORTER_OTLP_TRACES_INSECURE` | *(unset)* | The same settings, for spans only. Each is read before its general variable, which these pages name wherever they mean whichever of the two is in effect. `OTEL_EXPORTER_OTLP_TRACES_ENDPOINT` is the full URL spans are sent to, with no path added: `https://collector/otlp/v1/traces`. The headers of `OTEL_EXPORTER_OTLP_TRACES_HEADERS` replace those of `OTEL_EXPORTER_OTLP_HEADERS` rather than adding to them |
| `OTEL_EXPORTER_OTLP_COMPRESSION` | *(unset)* | Compression of the export requests: `gzip`, `zstd`, or `none`, in any letter case. Unset, empty or `none` sends them uncompressed. Over gRPC the message is compressed and named in `grpc-encoding`, over `http/protobuf` the body is, with `Content-Encoding`. Any other value is logged at warn level and ignored |
| `OTEL_EXPORTER_OTLP_TRACES_COMPRESSION` | *(unset)* | The same, for spans only. When set and not empty it is read first: `none` there sends uncompressed whatever `OTEL_EXPORTER_OTLP_COMPRESSION` says, and a value it ignores leaves the choice to `OTEL_EXPORTER_OTLP_COMPRESSION` |
| `OTEL_SERVICE_NAME` | `oxphp` | The `service.name` resource attribute. When set and not empty it wins over a `service.name` in `OTEL_RESOURCE_ATTRIBUTES` |
| `OTEL_SERVICE_VERSION` | *(unset)* | The `service.version` resource attribute. When set and not empty it wins over a `service.version` in `OTEL_RESOURCE_ATTRIBUTES`. OxPHP's own variable: the OpenTelemetry specification has none for it |
| `OTEL_RESOURCE_ATTRIBUTES` | *(unset)* | More resource attributes: `deployment.environment=prod,cloud.region=us-east-1`. Keys and values are trimmed and percent-decoded: write a comma in either as `%2C`, an `=` in a key as `%3D`, a space as `%20`. A list with an error in it — a pair without `=` or without a key, a `%` not followed by two hex digits, a key or value that does not decode to UTF-8 — is logged at error level and ignored whole. See [Resource](#resource) |
| `OTEL_BSP_MAX_QUEUE_SIZE` | `2048` | Spans the export queue holds while they wait for their batch to go out. A span that finds it full is dropped and counted in `oxphp_otel_export_queue_dropped_spans_total`, and the first one is logged at warn level. Spaces around the value are ignored; a value that is not a whole number is logged at warn level and ignored |
| `OTEL_BSP_MAX_EXPORT_BATCH_SIZE` | `512` | The most spans one export carries, cut to `OTEL_BSP_MAX_QUEUE_SIZE`; read the same way. A batch whose spans come to more than about 900 kB, such as one of failed requests each with a stack trace, goes out as several exports, each retried and counted on its own: New Relic refuses a request over 10^6 bytes, and a gRPC collector one over 4 MiB unless configured otherwise. The other `OTEL_BSP_*` variables are read by the OpenTelemetry library |
| `OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT` | *(unset: no limit)* | Characters a string attribute value of a span, span event or log record may have, each string of a string array counted alone. A longer one is cut to that many. Resource attributes and a log record's body are never cut by it |
| `OTEL_SPAN_ATTRIBUTE_VALUE_LENGTH_LIMIT` | *(unset)* | The same, for spans and span events, read before `OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT` |
| `OTEL_LOGRECORD_ATTRIBUTE_VALUE_LENGTH_LIMIT` | *(unset)* | The same, for log records, read before `OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT` |
| `OTEL_ATTRIBUTE_COUNT_LIMIT` | `128` | Attributes a span, span event or log record may carry. The first ones are kept, and a span or event counts the rest as dropped |
| `OTEL_SPAN_ATTRIBUTE_COUNT_LIMIT`, `OTEL_EVENT_ATTRIBUTE_COUNT_LIMIT` | *(unset)* | The same, for spans and for span events, each read before `OTEL_ATTRIBUTE_COUNT_LIMIT` |
| `OTEL_LOGRECORD_ATTRIBUTE_COUNT_LIMIT` | *(unset)* | Attributes a log record may carry, read before `OTEL_ATTRIBUTE_COUNT_LIMIT`. A record has at most five; under a lower limit the first ones, in the order [PHP Logs](#php-logs) lists them, are kept and the rest left out |
| `OTEL_SPAN_EVENT_COUNT_LIMIT` | `128` | Events a span may carry. The first ones are kept, and the span counts the rest as dropped |
| `OTEL_TRACES_SAMPLER` | `parentbased_traceidratio` | Sampling strategy: `always_on`, `always_off`, `traceidratio`, `parentbased_always_on`, `parentbased_always_off`, `parentbased_traceidratio` |
| `OTEL_TRACES_SAMPLER_ARG` | `1.0` | Sampling ratio (0.0–1.0) for ratio-based samplers |
| `OTEL_INSTRUMENTATION_HTTP_KNOWN_METHODS` | *(unset)* | The HTTP methods a request's span names as they are, comma-separated and case-sensitive: `GET,POST,PROPFIND`. The list replaces the default — the methods of RFC 9110, `PATCH` and `QUERY` — whole; any other method is `_OTHER` (see [Span Name](#span-name)). Each name is trimmed; an empty or spaces-only value is the same as unset. `/config` shows the list in force as `http_known_methods` |
| `OTEL_METRICS_EXPORTER` | *(unset)* | `otlp` exports the [request duration metric](#request-duration-metric). Read in any letter case, alone or in a comma-separated list; unset, `none`, or a list without `otlp` exports no metric, and a name other than `otlp` or `none` is logged at warn level and ignored. The OpenTelemetry specification makes `otlp` the default: OxPHP departs from it and exports the metric only when asked to, because the collector or backend it is sent to has to accept metrics, which a tracing-only setup may not |
| `OTEL_METRIC_EXPORT_INTERVAL` | `60000` | Milliseconds from the start of one metric export to the start of the next. Spaces around the value are ignored; a value that is not a whole number from 1 to 2147483647 is logged at warn level and ignored. `OTEL_METRIC_EXPORT_TIMEOUT` is not read: a metric export is bounded by the export timeout, as a span export is |
| `OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE` | `cumulative` | `cumulative`: each export of the metric carries the requests counted since the server started; `delta`: those counted since the export before. `lowmemory` is the same as `delta` for this metric. In any letter case, spaces around it ignored; another value is logged at warn level and ignored |
| `OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION` | `explicit_bucket_histogram` | The metric's buckets. `explicit_bucket_histogram`: the bounds the HTTP semantic conventions advise, from 5 ms to 10 s. `base2_exponential_bucket_histogram`: base-2 exponential buckets, at most 160, that follow the values recorded. In any letter case, spaces around it ignored; another value is logged at warn level and ignored |
| `OTEL_EXPORTER_OTLP_METRICS_PROTOCOL`, `OTEL_EXPORTER_OTLP_METRICS_ENDPOINT`, `OTEL_EXPORTER_OTLP_METRICS_TIMEOUT`, `OTEL_EXPORTER_OTLP_METRICS_HEADERS`, `OTEL_EXPORTER_OTLP_METRICS_INSECURE`, `OTEL_EXPORTER_OTLP_METRICS_COMPRESSION` | *(unset)* | The export settings, for the metric only, each read before its general variable as the `TRACES` ones are for spans; the `TRACES` ones do not apply to the metric. `OTEL_EXPORTER_OTLP_METRICS_ENDPOINT` is the full URL the metric is sent to, with no path added: `https://collector/otlp/v1/metrics` |
| `OTEL_LOGS_EXPORTER` | *(unset)* | `otlp` exports [PHP's log records](#php-logs). Read as `OTEL_METRICS_EXPORTER` is: in any letter case, alone or in a comma-separated list; anything else exports none. The OpenTelemetry specification makes `otlp` the default: OxPHP exports log records only when asked to, as it does the metric |
| `OTEL_BLRP_MAX_QUEUE_SIZE` | `2048` | Log records the export queue holds while they wait for their batch to go out. A record that finds it full is dropped and counted in `oxphp_otel_log_queue_dropped_records_total`, and the first one is logged at warn level. Read as `OTEL_BSP_MAX_QUEUE_SIZE` is |
| `OTEL_BLRP_MAX_EXPORT_BATCH_SIZE` | `512` | The most log records one export carries, cut to `OTEL_BLRP_MAX_QUEUE_SIZE`; read the same way, and a batch too large for a collector is sent in several exports, as a batch of spans is |
| `OTEL_BLRP_SCHEDULE_DELAY` | `1000` | Milliseconds a log record may wait for a batch that is not full. Read by the OpenTelemetry library. `OTEL_BLRP_EXPORT_TIMEOUT` is not read: a log export is bounded by the export timeout, as a span export is |
| `OTEL_EXPORTER_OTLP_LOGS_PROTOCOL`, `OTEL_EXPORTER_OTLP_LOGS_ENDPOINT`, `OTEL_EXPORTER_OTLP_LOGS_TIMEOUT`, `OTEL_EXPORTER_OTLP_LOGS_HEADERS`, `OTEL_EXPORTER_OTLP_LOGS_INSECURE`, `OTEL_EXPORTER_OTLP_LOGS_COMPRESSION` | *(unset)* | The export settings, for log records only, each read before its general variable as the `METRICS` ones are for the metric; neither the `TRACES` nor the `METRICS` ones apply to log records. `OTEL_EXPORTER_OTLP_LOGS_ENDPOINT` is the full URL log records are sent to, with no path added: `https://collector/otlp/v1/logs` |

> **Note:** Invalid or out-of-range `OTEL_TRACES_SAMPLER_ARG` values are clamped to `[0.0, 1.0]` and logged at warn level. Unknown `OTEL_TRACES_SAMPLER` values fall back to `parentbased_traceidratio` and are logged.

> **Note:** A limit variable whose value is empty or spaces only is the same as unset; one that is not a whole number from 0 to 4294967295 is logged at warn level and ignored. No span is exported with links, so the link limits of the specification are not read. `/config` shows the limits in force.

> **Note:** An empty value, or one of spaces only, of a protocol, endpoint, timeout, headers or insecure variable is the same as unset. A protocol or timeout value that OxPHP cannot use is logged at warn level, with the variable's name, and ignored: the general variable is read next, then the default. An endpoint is not checked ahead: one that is not a valid URL is logged at error level at startup, and no spans are exported, and the `traceparent` OxPHP hands on carries the incoming parent's sampled flag, as with `TRACE_CONTEXT=true` alone; one that is valid but leads nowhere fails each export.

### APM Plugin

The APM plugin is a compile-time feature (`plugin-apm`) that depends on the OTel plugin. It adds automatic instrumentation, the `#[OxPHP\Apm\Trace]` decorator, and the PHP tracing SDK.

| Variable | Default | Description |
|----------|---------|-------------|
| `OTEL_APM_ENABLED` | `false` | Enable APM: auto-instrumentation, error capture, the PHP SDK's span functions (`oxphp_apm_route()` works without it). Requires `OTEL_ENABLED=true`. Boolean — see [Boolean values](../operations/configuration.md#boolean-values) |
| `OTEL_APM_SLOW_QUERY_MS` | `100` | Slow query threshold in milliseconds. Queries above this get `oxphp.db.slow=true` on their spans |
| `OTEL_APM_DB_CAPTURE_PARAMS_ENABLED` | `false` | Record bind parameters in the `db.params` span attribute. **Values are recorded raw — unlike `db.statement`, they are not obfuscated, so this can place PII (emails, tokens, etc.) in your traces. Enable only where that is acceptable.** Boolean — see [Boolean values](../operations/configuration.md#boolean-values) |
| `OTEL_APM_STACKTRACE_MAX_BYTES` | `8192` | Maximum size in bytes of the `exception.stacktrace` attribute. Over the cap the stacktrace is truncated from the tail (the root frame is kept) with a `…(truncated)` marker. `0` disables truncation |
| `OTEL_APM_MESSAGE_MAX_BYTES` | `4096` | Maximum size in bytes of the `exception.message` attribute. Over the cap the message is truncated from the tail with a `…(truncated)` marker. `0` disables truncation |

## Trace Context in PHP

When trace context is on (`TRACE_CONTEXT=true` or `OTEL_ENABLED=true`), four `$_SERVER` variables are available in your PHP scripts:

| Variable | Description | Example |
|----------|-------------|---------|
| `OXPHP_TRACE_ID` | W3C trace ID (32 hex chars) | `4bf92f3577b34da6a3ce929d0e0e4736` |
| `OXPHP_SPAN_ID` | OxPHP's span ID for this request (16 hex chars) | `00f067aa0ba902b7` |
| `OXPHP_PARENT_SPAN_ID` | Incoming parent span ID (16 hex chars, empty if new trace) | `a3ce929d0e0e4736` |
| `OXPHP_TRACEPARENT` | The `traceparent` to send on a call made from this request: trace ID, OxPHP's span ID, and flags. With the OTel plugin enabled, the flags end in `1` when the sampler sampled the request and `0` when it did not; with `TRACE_CONTEXT=true` alone they carry the incoming parent's sampled flag, and are `00` for a new trace | `00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01` |

The same values are on the request object, with `SUPERGLOBALS_ENABLED=false` too: `oxphp_http_request()->traceContext()` returns them as `traceId()`, `spanId()`, `parentSpanId()` and `traceparent()`, the parent `null` rather than empty for a new trace, and returns `null` itself when trace context is off. See [Trace Context](../php/request-api.md#trace-context).

Send `OXPHP_TRACEPARENT` to downstream services, rather than a header built from the ids: with the OTel plugin enabled it carries the sampling decision, so a service that samples by its parent keeps or drops the trace as OxPHP did.

```php
<?php
$traceparent = $_SERVER['OXPHP_TRACEPARENT'] ?? '';

if ($traceparent !== '') {
    $response = file_get_contents('https://api.example.com/data', false,
        stream_context_create([
            'http' => [
                'header' => "traceparent: {$traceparent}\r\n",
            ],
        ])
    );
}
```

### With Guzzle

```php
<?php
$client = new \GuzzleHttp\Client();
$response = $client->get('https://api.example.com/users', [
    'headers' => [
        'traceparent' => $_SERVER['OXPHP_TRACEPARENT'] ?? '',
    ],
]);
```

## Access Log Correlation

When trace context is enabled, structured JSON access logs include `trace_id` and `span_id` fields:

```json
{
  "timestamp": "2026-03-23T10:15:30.123Z",
  "level": "INFO",
  "fields": {
    "request_id": "4bf92f3577b34da6-00f067aa",
    "trace_id": "4bf92f3577b34da6a3ce929d0e0e4736",
    "span_id": "00f067aa0ba902b7",
    "method": "GET",
    "path": "/api/users",
    "status": 200,
    "duration_us": 1523,
    "remote_ip": "10.0.0.1",
    "user_agent": "Mozilla/5.0 (X11; Linux x86_64; rv:131.0) Gecko/20100101 Firefox/131.0",
    "message": "request completed"
  }
}
```

This enables searching logs by trace ID in log aggregation systems (Loki, Elasticsearch, Splunk, CloudWatch) to find all log entries for a distributed trace.

## Response Headers

OxPHP adds the `traceparent` header to every response, with OxPHP's own span ID and the same flags as `OXPHP_TRACEPARENT`:

```http
traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01
```

If the incoming request included a `tracestate` header, it is forwarded in the response as well, as one line when it came on several. A list of more than 32 members or longer than 512 characters is cut first, as the W3C specification allows: its empty members and those longer than 128 characters go, then every member after the 32nd, then members from the right until it fits; a list with nothing left is not forwarded.

## OpenTelemetry Integration

When the OTel plugin is enabled, each HTTP request becomes a span exported to your tracing backend via OTLP.

### Span Name

A request's span is named `{method} {route}` once the application has set its route with [`oxphp_apm_route()`](../php/functions.md#oxphp_apm_route), such as `GET /users/{id}`, and `{method} {path}` without one, such as `GET /users/42`. The route is cut to 512 bytes there, as in `http.route`, and the path to 2048 bytes, as in `url.path`. The route has to be set before the response leaves; one set after `oxphp_finish_request()`, or once a stream has started, is not used.

Naming a span by its path departs from the HTTP semantic conventions, which name a span without a route by its method alone, such as `GET`. The path keeps a list of traces readable, but a backend that groups spans by name gets one group per distinct path. New Relic's transactions do not come from the span name: it names a transaction `WebTransaction/server/{method} {route}` from the `http.request.method` and `http.route` attributes of the [request duration metric](#request-duration-metric), and its documentation shows `unknown` where the route is missing. Set the route to give each of the application's routes a transaction of its own — see [New Relic](new-relic.md).

`{method}` is the request method when the span knows it: by default the methods of RFC 9110 (`GET`, `HEAD`, `POST`, `PUT`, `DELETE`, `CONNECT`, `OPTIONS`, `TRACE`), `PATCH` and `QUERY`, compared case-sensitively, or those `OTEL_INSTRUMENTATION_HTTP_KNOWN_METHODS` lists. For any other method it is `HTTP`, `http.request.method` is `_OTHER` and `http.request.method_original` keeps what the client sent, as the HTTP semantic conventions require: a client can send any token as a method, and each one would otherwise become a span name of its own. A request whose method was `get` is named `HTTP …`. To keep a method such as WebDAV's `PROPFIND` in the name, list it in the variable together with every default method you still want: the list replaces the default.

### Span Attributes

Exported spans include standard HTTP semantic convention attributes and OxPHP's own `oxphp.*` attributes:

| Attribute | Description |
|-----------|-------------|
| `http.request.method` | HTTP method (GET, POST, etc.) when the span knows it, `_OTHER` otherwise — see [Span Name](#span-name) |
| `http.request.method_original` | The method the client sent, on a request whose `http.request.method` is `_OTHER` — unless the client sent `_OTHER` itself; cut to 512 bytes, a `…(truncated)` marker included, when longer. Absent otherwise |
| `http.route` | The route the application set with [`oxphp_apm_route()`](../php/functions.md#oxphp_apm_route), cut to 512 bytes, a `…(truncated)` marker included, when longer. Absent when it set none |
| `url.path` | Request path, cut to 2048 bytes, a `…(truncated)` marker included, when longer |
| `http.response.status_code` | Response status code |
| `client.address` | Client IP address |
| `user_agent.original` | The request's `User-Agent` header, cut to 512 bytes, a `…(truncated)` marker included, when longer. Absent when the request carried none. Bytes that are not valid UTF-8 are replaced with U+FFFD |
| `url.scheme` | `https` or `http`, as `$_SERVER['REQUEST_SCHEME']` has it: the scheme a [trusted proxy](../security/trusted-proxies.md) forwards, else whether the connection is TLS |
| `server.address` | The host the client addressed, as `$_SERVER['SERVER_NAME']` has it, but an IPv6 address without its brackets: a trusted proxy's forwarded host, else the HTTP/2 `:authority` or the host of an absolute-form request target, else `Host`; cut to 512 bytes, a `…(truncated)` marker included, when longer. Absent when the request named no host (`SERVER_NAME` is then `localhost`) or an empty one |
| `server.port` | The port the client addressed, as `$_SERVER['SERVER_PORT']` has it: `X-Forwarded-Port` from a trusted proxy, else the port of the host above, else `443` for `https` and `80` for `http`. Absent when `server.address` is |
| `network.protocol.version` | The HTTP version: `1.0`, `1.1` or `2` |
| `oxphp.request_id` | OxPHP request ID |
| `http.request.body.size` | Request body size in bytes (if non-zero) |
| `http.response.body.size` | Response body size in bytes (if non-zero) |
| `error.type` | The response status code as a string, on a `5xx` response. Absent otherwise |
| `oxphp.queue_wait_us` | Microseconds the request waited for a PHP worker — for admission and in the queue — until one took it, the figure `oxphp_queue_wait_us` records. Present only when a worker took the request within its queue budget: absent on a request admission refused and on one PHP did not handle, such as a static file |
| `oxphp.php_exec_us` | Microseconds of PHP execution. Present on every request the PHP pool or its admission answered, and `0` where no script ran — a refused request, or one whose client left before a worker ran it — so there it is not an execution time. Absent on a `500 PHP Worker Error`, where the request's answer was lost, and on a request PHP did not handle |
| `oxphp.shed_reason` | Why admission refused the request, on a request it refused: `queue_full`, `wait_timeout`, `waiting_full` or `waiting_bytes` on a `529`, `shutting_down` on a `503`, `pool_unavailable` on a `500` — the values of the `reason` label on `oxphp_admission_refused_total`. Absent otherwise, including on a `529` the application returned itself |

A `5xx` response marks the span as an error, without a status message: the status code gives it. Below `500`, `4xx` included, the span's status is left unset, as the HTTP semantic conventions require for a server span.

The query string is not exported. The semantic conventions call for `url.query` whenever a request has one, but a query routinely carries session tokens, password-reset links and API keys, and the keys whose values the conventions redact by default are only the signing parameters of cloud signed URLs, such as `X-Amz-Signature` and `sig`.

### Resource

Every span carries the same resource, built once at startup. Each layer below goes over the ones before it:

1. `telemetry.sdk.name` (`opentelemetry`), `telemetry.sdk.language` (`rust`, the language of the OpenTelemetry library that exports the spans) and `telemetry.sdk.version`.
2. `service.name` `oxphp`; `service.instance.id`, a random UUID v4 drawn when the process starts, which `/config` shows; `process.runtime.name` `php` and `process.runtime.version`, the `PHP_VERSION` of the PHP the server runs.
3. `OTEL_RESOURCE_ATTRIBUTES`, which can set any of the values above, such as `service.instance.id=pod-1` for an ID that outlives a restart.
4. `OTEL_SERVICE_NAME` and `OTEL_SERVICE_VERSION`, when set and not empty.

The [request duration metric](#request-duration-metric) carries the same resource, `service.instance.id` included.

### Request Duration Metric

With `OTEL_METRICS_EXPORTER=otlp`, OxPHP also exports `http.server.request.duration`, the request duration histogram of the HTTP semantic conventions: in seconds, under the instrumentation scope `oxphp`. It is sent as the general `OTEL_EXPORTER_OTLP_*` variables say, or the `OTEL_EXPORTER_OTLP_METRICS_*` ones where set; the `OTEL_EXPORTER_OTLP_TRACES_*` variables do not apply to it. Spans routed only by those, such as an endpoint or an API key in `OTEL_EXPORTER_OTLP_TRACES_ENDPOINT` or `OTEL_EXPORTER_OTLP_TRACES_HEADERS`, need the same set for the metric: the headers in the general or the `METRICS` variable; over gRPC the same endpoint, in either; over `http/protobuf` the collector's base URL in `OTEL_EXPORTER_OTLP_ENDPOINT`, or the metric's own full URL, ending in `/v1/metrics`, in `OTEL_EXPORTER_OTLP_METRICS_ENDPOINT`.

Every request the server handles is counted, whether the sampler kept its trace or not, so the metric gives the rate, latency and error rate of all the traffic at any `OTEL_TRACES_SAMPLER_ARG`. A request gets neither a count nor a span when the HTTP library answers it before it reaches the server — a malformed request line or header, a URI or headers too large — and may get neither when its client closes the connection before the response is ready. A request's value is its root span's duration, as the conventions ask: from when the request arrived to when OxPHP handed its response to the connection. The time spent sending the body is not in it: for a streamed response, or a script that goes on after `oxphp_finish_request()`, it is the time to the response's headers.

Each request is counted under these attributes, valued as on its span:

| Attribute | Description |
|-----------|-------------|
| `http.request.method` | The method, or `_OTHER` for one the span does not know — see [Span Name](#span-name). The method the client sent is not on the metric |
| `http.response.status_code` | Response status code |
| `http.route` | The route the application set with [`oxphp_apm_route()`](../php/functions.md#oxphp_apm_route), cut as on the span. Absent when it set none: the path never stands in for it |
| `url.scheme` | `https` or `http` |
| `network.protocol.version` | `1.0`, `1.1` or `2` |
| `error.type` | The response status code as a string, on a `5xx` response. Absent otherwise |

The span's other attributes, such as the path, the client or the host, are not on the metric: each distinct combination of attribute values is a series of its own. For the same reason a route has to be a template, such as `/users/{id}`, never a path with the ID in it. The OpenTelemetry library keeps at most 2000 combinations; the requests of any more are counted under one that carries only `otel.metric.overflow=true`.

The metric is exported every `OTEL_METRIC_EXPORT_INTERVAL`, a minute by default, and once more when the server stops; the stop waits up to five seconds for that last export, while the last spans are exported. A failed export is retried and its exporter replaced on the same terms as a span export's, logged on lines of its own — see [Span export errors in the log](#span-export-errors-in-the-log) — and counted in `oxphp_otel_metric_export_failures_total` and `oxphp_otel_metric_export_retries_total` ([OpenTelemetry Export Metrics](../operations/metrics.md#opentelemetry-export-metrics)). Its counts are not sent again: with `cumulative` temporality the next export carries them in its totals, with `delta` they are lost.

`/config` shows the metric's settings under `metrics_exporter`, `metrics_endpoint`, `metrics_protocol`, `metric_export_interval_ms`, `metrics_temporality` and `metrics_histogram_aggregation`. When the metric's exporter cannot be built, the error is logged, spans are still exported, and the plugin reports `"degraded"` on `/health`.

### PHP Logs

With `OTEL_LOGS_EXPORTER=otlp`, OxPHP also exports what PHP logs as OpenTelemetry log records, under the instrumentation scope `oxphp`, each in the trace of the request that logged it: a backend can show a request's errors beside its trace. The records are sent as the general `OTEL_EXPORTER_OTLP_*` variables say, or the `OTEL_EXPORTER_OTLP_LOGS_*` ones where set; the `TRACES` and `METRICS` variables do not apply to them. Exported are:

- **The errors PHP raises**, or a script with `trigger_error()` — fatal errors, warnings, notices and deprecations — that `error_reporting` lets through. They are exported whether `log_errors` is on or off and wherever `error_log` sends PHP's own line for them. An exception no code catches is reported by PHP as a fatal error, and exported as one with its class in `exception.type`.
- **`error_log()` messages that go to the server's log**: with no `error_log` directive set, the default, or sent with message type 4. Monolog's `ErrorLogHandler`, which Laravel's `errorlog` channel uses, writes through `error_log()`.
- **In worker mode, an exception the handler lets out**, which OxPHP catches to answer the request with a `500`. Its body reads as PHP's line for an uncaught exception, without the exceptions chained to it as its previous ones, which PHP's line puts first, and without what a `__toString()` of the class's own would write.

Not exported:

- An error that a handler set with `set_error_handler()` handles, by returning anything but `false`: PHP does not log it either. What the handler passes to `error_log()` is exported.
- A repeat that `ignore_repeated_errors` silences: the same message as the error before it, from the same file and line or, with `ignore_repeated_source`, from anywhere. PHP does not log it either.
- A warning that the function raising it turns into an exception, as `new SplFileObject()` does for a file it cannot open.
- `error_log()` messages that go elsewhere: with `error_log` set to a file or to `syslog`, or sent with message type 1 (mail) or 3 (a file). Loggers that write to a stream or file of their own, such as Monolog's `StreamHandler` to `php://stderr`, are not seen at all.
- PHP's own log line for an error that was exported, which would bring the error twice, and OxPHP's own log lines.
- What PHP logs while it starts, before any script runs, such as a warning about an extension it cannot load.

A record's body is the message, cut to 8 KiB with a `…(truncated)` marker; its timestamp is when PHP raised or logged it. Its severity follows PHP's level:

| PHP's level | `severity_text` | `severity_number` |
|-------------|-----------------|-------------------|
| Fatal error (`E_ERROR`, `E_CORE_ERROR`, `E_COMPILE_ERROR`, `E_USER_ERROR`), an uncaught exception | `Fatal error` | 17 (`ERROR`) |
| `E_RECOVERABLE_ERROR` | `Recoverable fatal error` | 17 (`ERROR`) |
| `E_PARSE` | `Parse error` | 17 (`ERROR`) |
| Warning (`E_WARNING`, `E_CORE_WARNING`, `E_COMPILE_WARNING`, `E_USER_WARNING`) | `Warning` | 13 (`WARN`) |
| Notice (`E_NOTICE`, `E_USER_NOTICE`) | `Notice` | 10 (`INFO2`) |
| Deprecation (`E_DEPRECATED`, `E_USER_DEPRECATED`) | `Deprecated` | 9 (`INFO`) |
| An `error_log()` message | *(none)* | 10 (`INFO2`) |

The record carries the trace and span IDs of the request, and its sampled flag. With the APM plugin on, the span is the one [`oxphp_apm_span_id()`](../php/functions.md#oxphp_apm_span_id) would have answered when PHP logged, else the request's own; with it off, always the request's own. A record logged in an [`oxphp_async()`](../php/functions.md#oxphp_async) task carries those of the request that dispatched the task. A record logged outside any request — while a worker boots, or once it has answered its last request — carries none. Its attributes:

| Attribute | Description |
|-----------|-------------|
| `code.file.path`, `code.line.number` | Where the error was raised, or the exception thrown. Absent for an `error_log()` message |
| `php.error.type` | The name of PHP's constant for the error's level, such as `E_USER_WARNING`. Only on an error PHP raised |
| `exception.type` | The class of an uncaught exception |
| `exception.stacktrace` | The stack trace of an exception a worker's handler let out |
| `code.stacktrace` | The stack trace of a fatal error, as PHP 8.5 and later keep it (`fatal_error_backtraces`, on by default). Absent on PHP 8.4 |

Records wait in a queue of their own, `OTEL_BLRP_MAX_QUEUE_SIZE` of them, and go out in batches. What PHP logs before the server is ready, such as while a worker boots, waits in a buffer of the same size until the queue is there, and is exported with the time it was logged. A script that logs faster than the collector takes the records in is not slowed down: a record that finds the queue full is dropped and counted in `oxphp_otel_log_queue_dropped_records_total`. A failed log export is retried and its exporter replaced on the same terms as a span export's — see [Span export errors in the log](#span-export-errors-in-the-log) — and counted in the `oxphp_otel_log_export_*` counters of [OpenTelemetry Export Metrics](../operations/metrics.md#opentelemetry-export-metrics). The records still queued are exported when the server stops, while the last spans are. What PHP logs after that is not exported, such as a worker's code after `oxphp_worker()` returns as the server stops; the first such record is logged at warn level.

`/config` shows the settings under `logs_exporter` (`otlp` or `none`), and when it is `otlp`, under `logs_endpoint`, `logs_protocol` and `blrp_max_queue_size`. When the log exporter cannot be built, the error is logged, spans are still exported, and the plugin reports `"degraded"` on `/health`.

### Span Events

Child spans also carry **span events** — timestamped annotations exported as
OpenTelemetry events and rendered natively by Jaeger, Grafana Tempo, and other
OTLP backends. A `oxphp.event.kind` attribute on each event identifies its type:

| `oxphp.event.kind` | Source | Event attributes |
|--------------------|--------|------------------|
| `exception` | A `#[OxPHP\Apm\Trace]` function that threw, `oxphp_apm_error()`, or an unhandled exception / fatal on the request's root span (see [Automatic root-span exception capture](#automatic-root-span-exception-capture)) | `exception.type`, `exception.message`, `exception.stacktrace` |
| `custom` | `oxphp_apm_event()` | user-supplied |
| `mark` | profiler `#[Mark]` annotation | user-supplied |
| `slow` | profiler `#[SlowThreshold]` breach | `threshold_ms`, `elapsed_ms` |
| `memory_spike` | profiler `#[MemoryThreshold]` breach | `threshold_kb`, `delta_bytes` |

The `oxphp.event.kind` attribute may additionally carry `sql`, `http`, or `alloc` on events generated by APM instrumentation.

### Automatic root-span exception capture

When a request fails with an **unhandled exception** or a **fatal error** and returns a 5xx, OxPHP attaches an `exception` event to the request's **root span** automatically — no `#[OxPHP\Apm\Trace]` attribute and no `oxphp_apm_error()` call required. This makes a 500 self-describing in the trace and populates backends that group errors by the exception event (e.g. New Relic Errors Inbox).

The event carries the standard `exception.type`, `exception.message`, and `exception.stacktrace`, plus two OxPHP extensions, `exception.file` and `exception.line`, pointing at the throw site (or the fatal's location). For a **classless fatal** — a `trigger_error(…, E_USER_ERROR)`, an out-of-memory abort, or an execution-timeout — `exception.type` is a synthetic name (the PHP error constant, e.g. `E_USER_ERROR`) and no stacktrace is present. (Calling an undefined function is *not* a classless fatal on PHP 8: it throws a normal `Error`, which carries a full stacktrace like any other exception.) Message and stacktrace obey the same `OTEL_APM_MESSAGE_MAX_BYTES` / `OTEL_APM_STACKTRACE_MAX_BYTES` caps as the other exception events.

This works for raw PHP, applications without a custom exception handler, and worker-mode handlers.

**Boundary — frameworks that swallow exceptions (traditional request path).** In Traditional / Framework / SPA modes, if your application installs `set_exception_handler()` and renders its own error page (Laravel, Symfony, WordPress, …), the exception is *handled* from the engine's point of view — it never propagates uncaught, so OxPHP sees only the 500 status and cannot recover the Throwable. Automatic capture does not fire for those requests; record the exception explicitly from your framework's error reporter with `oxphp_apm_error($e)` instead.

**Worker mode does not route through `set_exception_handler()`.** The worker runtime catches an exception that escapes your `oxphp_worker()` closure directly — it does not invoke the engine's user exception handler. So for worker handlers, automatic capture fires whenever an exception leaves the closure, even if the code registered its own `set_exception_handler()` (which then applies only to exceptions the closure itself catches, not to ones that escape it).

**Streaming responses.** For a streamed response (SSE, or any `oxphp_stream_flush()` loop), the HTTP status is fixed once the headers are on the wire, and for tracing the request is treated as complete at that point; the child spans the script records afterwards are exported when the script ends, under the root span, so they can end after it. Its client still sees a streamed response cut short if the request then fails (see [When a stream fails](sse.md#when-a-stream-fails)). A fatal thrown *after* the status has been committed — on a streaming response, or on one that called `finish_request()` — is logged only; it is **not** added to the root span (the trace still shows the span, without the `exception` event). This is a documented boundary and holds equally for a committed **5xx** and a committed **2xx**.

### Request ID with OTel

When the OTel plugin is active, request IDs are derived from the trace context: the first 16 characters of the trace ID and first 8 characters of the span ID, separated by a dash. This appears in logs, the `X-Request-ID` response header, and `oxphp_request_id()` in PHP.

## APM: Automatic Instrumentation

When the APM plugin is enabled, OxPHP automatically hooks 34 internal PHP functions at the engine level. Every call to a hooked function creates a child span under the current request's root span — with zero code changes required.

### Hooked Functions

| Category | Functions |
|----------|-----------|
| **PDO** | `PDO::__construct`, `PDO::query`, `PDO::exec`, `PDO::prepare`, `PDOStatement::execute` |
| **mysqli** | `mysqli::__construct`, `mysqli::query`, `mysqli::prepare`, `mysqli_stmt::prepare`, `mysqli_stmt::execute` |
| **cURL** | `curl_init`, `curl_setopt`, `curl_exec`, `curl_multi_exec` |
| **Redis** | `Redis::connect`, `Redis::get`, `Redis::set`, `Redis::del`, `Redis::mget`, `Redis::mset`, `Redis::hGet`, `Redis::hSet`, `Redis::lPush`, `Redis::rPush` |
| **Memcached** | `Memcached::get`, `Memcached::set`, `Memcached::delete`, `Memcached::getMulti`, `Memcached::setMulti` |
| **File I/O** | `fopen`, `fread`, `fwrite`, `file_get_contents`, `file_put_contents` |

A span is named after the class and method as the extension declares them, which is how this table writes them: phpredis's `hGet` gives a `Redis::hGet` span, however the call spells it.

Hooks are only installed for extensions that are actually loaded. If your build does not include the Redis extension, the Redis hooks are silently skipped.

### Database Span Attributes

Database hooks (PDO, mysqli) decorate their spans with OpenTelemetry semantic-convention attributes:

| Attribute | Source | Example |
|-----------|--------|---------|
| `db.statement` | Query text with literal values replaced by `?`, so PII (emails, tokens) never reaches the tracing backend | `SELECT * FROM users WHERE email = ?` |
| `db.operation` | Leading SQL keyword | `SELECT` |
| `db.system` | Parsed from the PDO DSN / mysqli constructor | `mysql`, `postgresql`, `sqlite` |
| `server.address`, `server.port` | Connection host/port (omitted for a unix socket or SQLite file) | `db.internal`, `5432` |
| `db.name` | Database name, or the file path for SQLite | `shop` |
| `oxphp.db.slow` | `true` when the call's wall-time meets or exceeds `OTEL_APM_SLOW_QUERY_MS` | `true` |
| `db.params` | Bound parameters, recorded **raw (not obfuscated)** — so they can contain PII; **only** when `OTEL_APM_DB_CAPTURE_PARAMS_ENABLED=true` | `[1, active]` |

`db.system`, `server.address`, `server.port` and `db.name` are read from the arguments of the `PDO` or `mysqli` constructor, and stay with the object. A query on a connection the constructor never saw — opened by `mysqli_connect()`, or by `mysqli_init()` and `real_connect()` — carries none of them. One opened by `real_connect()` after `new mysqli()` with no arguments carries only `db.system` and the default port `3306`, and a later `connect()`, `real_connect()` or `select_db()` changes none of them.

`db.statement` is read from each `query` / `exec` / `prepare` call's own arguments, so it appears on that span. On a `PDOStatement::execute` span it is *also* present, read from the statement object's own `queryString` property (so it can never be another statement's SQL). A `mysqli_stmt::execute` span has no `db.statement` — mysqli exposes no such property — but the SQL is on the preceding `mysqli::prepare` span. Every `execute` span carries the timing (and thus the slow-query flag) and, for PDO, `db.params`. Cache (Redis, Memcached), HTTP-client (cURL), and file-I/O hooks emit a bare timing span.

### How It Works

Hook installation uses a two-phase design for thread safety under PHP ZTS:

1. **Phase 1 (MINIT)** — during module initialization, OxPHP validates each target function against the loaded extensions and captures the handler pointer each target has at that point into a read-only approved list. This runs after OxPHP's own handler replacements, so with `RUNTIME_HOOKS` enabling `streams`, the handler captured for a PDO, mysqli or Redis method that category also hooks is OxPHP's guarded one: for a query or command it claims the connection for the calling fiber, and for `PDO::__construct` it serialises persistent constructors to the same data source (see [Shared Connections Under Runtime Hooks](runtime-hooks-shared-state.md)). The span then wraps that guard. Inside worker-mode request fibers and async task fibers, where the guard can wait, the span's duration, and for a query the slow-query flag, includes any wait for a connection another request or task is using
2. **Phase 2 (RINIT)** — on the first request per worker thread, the approved hooks are installed into that thread's function tables

This ensures each ZTS worker thread has consistent function table modifications and thread-local state.

## APM: Attribute-Based Tracing

The `#[OxPHP\Apm\Trace]` attribute creates spans automatically around decorated functions and methods. Unlike the auto-instrumentation hooks (which target internal C functions), this works on user-defined PHP code.

```php
<?php
use OxPHP\Apm\Trace;

#[Trace]
function processOrder(int $orderId): void
{
    // A span named "processOrder" is created on entry and closed on exit.
    // If an exception is thrown, the span is marked as error and an
    // "exception" span event records exception.type, exception.message
    // and exception.stacktrace.
}

class PaymentService
{
    #[Trace]
    public function charge(float $amount): bool
    {
        // Span named "PaymentService::charge"
        return true;
    }

    #[Trace(name: 'payment.refund')]
    public function refund(float $amount): bool
    {
        // Span named "payment.refund"
        return true;
    }
}
```

The `#[Trace]` attribute targets both functions and methods. No registration call is needed — the APM plugin registers the decorator automatically during initialization.

If the decorated function throws an exception, the span's status is set to error and an `exception` event is recorded with the full OpenTelemetry semantic-convention data: `exception.type` (the class), `exception.message` (the message), and `exception.stacktrace` (the call stack from `getTraceAsString()`). The message is truncated to `OTEL_APM_MESSAGE_MAX_BYTES` bytes (default 4096) and the stacktrace to `OTEL_APM_STACKTRACE_MAX_BYTES` bytes (default 8192); `0` disables either cap. Argument capture inside frames follows PHP's own `zend.exception_ignore_args` setting.

A call ended by `exit()` or `die()`, or by the destruction of a `Fiber` suspended inside it, is not an error: the span closes without an error status or an `exception` event. A call that a fatal error ends, running past `memory_limit` among them, a call that a stream's flush ends when the stream's client has gone, and one ended in one of those ways while that overrun is still unwinding the request, close their spans with an error status and without an `exception` event, as there is no exception to describe. Outside worker mode, so does a call that a fatal error leaves suspended in a `Fiber`, as the request ends. In worker mode, the span of such a call closes when the request ends, marked with the `oxphp.span.leaked` attribute and without an error status: a `Fiber` the request kept in a static property could still be resumed by a later request.

## APM: PHP Tracing SDK

The APM plugin registers 11 `oxphp_apm_*()` functions for manual span management. They are all registered whether or not APM is enabled, so your code works without modification in any environment. With APM disabled the span functions become no-ops returning sentinel values (`0` for IDs, `""` for strings); the one exception is `oxphp_apm_trace()`, which still runs the callback it was given and still returns its value — a tracing helper that swallowed business logic when tracing happens to be off would be worse than no helper at all. `oxphp_apm_route()` is not a span function: it names the request's own span, which the OTel plugin exports with APM on or off, so it records the route either way. A call with a wrong argument throws either way: see [Argument errors](#argument-errors).

### Creating Spans

```php
<?php
// Start a span and get its local ID
$spanId = oxphp_apm_start('cache.warm', ['cache.size' => '1024']);

// ... do work ...

// Close the span
oxphp_apm_end($spanId);
```

### Adding Attributes and Events

```php
<?php
$spanId = oxphp_apm_start('order.process');

// Add attributes to the current span (or a specific one)
oxphp_apm_attribute('order.id', $orderId);
oxphp_apm_attribute('order.total', $total, $spanId);

// Record an event on the span
oxphp_apm_event('payment.authorized', [
    'provider' => 'stripe',
    'amount' => (string) $amount,
]);

oxphp_apm_end($spanId);
```

### Error Recording

```php
<?php
$spanId = oxphp_apm_start('external.api');

try {
    $result = callExternalApi();
} catch (\Throwable $e) {
    // Mark the span as error
    oxphp_apm_error($e, $spanId);
    throw $e;
} finally {
    oxphp_apm_end($spanId);
}
```

### Propagating Trace Context

```php
<?php
// Get the current trace ID and span ID
$traceId = oxphp_apm_trace_id();
$currentSpanId = oxphp_apm_span_id();

// Or get a ready-to-use traceparent header value, its flags saying
// whether the request was sampled
$traceparent = oxphp_apm_header();
// "00-{trace_id}-{span_id}-01", or "-00" for a request not sampled

// Propagate to downstream services
$response = file_get_contents('https://api.example.com/data', false,
    stream_context_create([
        'http' => [
            'header' => "traceparent: {$traceparent}\r\n",
        ],
    ])
);
```

### Naming the Request's Route

```php
<?php
// Once the router has matched, before the handler runs
oxphp_apm_route('/users/{id}');
// The request's span is now "GET /users/{id}", with http.route "/users/{id}"
```

See [Span Name](#span-name) for when the route is used.

### Argument errors

Each `oxphp_apm_*()` function checks its arguments as PHP's own functions do, with APM on or off: a wrong number of them raises an `ArgumentCountError`, and an argument of another type than its parameter's a `TypeError`. Nothing is converted, with or without `declare(strict_types=1)`: `oxphp_apm_start(null)`, `oxphp_apm_end('3')` and `oxphp_apm_end(3.0)` are refused. A `mixed` parameter, the value of `oxphp_apm_attribute()` and the exception of `oxphp_apm_error()`, takes any value. Two calls that are easy to miss throw too: an `oxphp_apm_*()` function passed as a callback to one that adds arguments, as `array_walk()` adds each key, and an array key passed as a name or key, which PHP stores as an `int` when it is a decimal integer such as `'404'`. A refused call does nothing: `oxphp_apm_trace()` does not run its callback, and a span is neither opened nor changed.

### Function Reference

The `oxphp_apm_*` functions — signatures, parameters and return values — are documented in [PHP Functions](../php/functions.md#oxphp_apm_trace).

## Docker Example

### Trace Context Only

Enable W3C trace propagation without an external backend:

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "80:80"
    environment:
      - TRACE_CONTEXT=true
      - INTERNAL_ADDR=0.0.0.0:9090
```

### With Jaeger

Full observability stack with Jaeger as the tracing backend:

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "80:80"
    environment:
      - OTEL_ENABLED=true
      - OTEL_EXPORTER_OTLP_ENDPOINT=http://jaeger:4317
      - OTEL_SERVICE_NAME=my-app
      - OTEL_SERVICE_VERSION=1.0.0
      - OTEL_RESOURCE_ATTRIBUTES=env=production
      - INTERNAL_ADDR=0.0.0.0:9090

  jaeger:
    image: jaegertracing/all-in-one:latest
    ports:
      - "16686:16686"   # Jaeger UI
      - "4317:4317"     # OTLP gRPC
```

### With Grafana Tempo

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "80:80"
    environment:
      - OTEL_ENABLED=true
      - OTEL_EXPORTER_OTLP_ENDPOINT=http://tempo:4317
      - OTEL_SERVICE_NAME=my-app

  tempo:
    image: grafana/tempo:latest
    ports:
      - "4317:4317"

  grafana:
    image: grafana/grafana:latest
    ports:
      - "3000:3000"
```

### With Jaeger and APM

Full observability with automatic instrumentation of database queries, HTTP calls, cache operations, and file I/O:

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "80:80"
    environment:
      - OTEL_ENABLED=true
      - OTEL_EXPORTER_OTLP_ENDPOINT=http://jaeger:4317
      - OTEL_SERVICE_NAME=my-app
      - OTEL_APM_ENABLED=true
      - OTEL_APM_SLOW_QUERY_MS=50
      - INTERNAL_ADDR=0.0.0.0:9090

  jaeger:
    image: jaegertracing/all-in-one:latest
    ports:
      - "16686:16686"   # Jaeger UI
      - "4317:4317"     # OTLP gRPC
    environment:
      - COLLECTOR_OTLP_ENABLED=true
```

> **Note:** The `plugin-apm` Cargo feature must be enabled at build time. The official OxPHP image includes it by default.

## The Observability Stack

OxPHP provides three observability pillars that work together:

| Pillar | Feature | Correlation |
|--------|---------|-------------|
| **Metrics** | Prometheus counters and histograms at `/metrics` | Aggregate performance data |
| **Logging** | Structured JSON access logs with `ACCESS_LOG` | Per-request detail, searchable by `trace_id` |
| **Tracing** | W3C Trace Context + OTLP export | End-to-end distributed request flow |

All three share the same `trace_id` and `request_id`, enabling seamless drill-down from a Grafana dashboard alert → Tempo trace → Loki log lines for a single request.

## Troubleshooting

### Trace headers not appearing in responses

`TRACE_CONTEXT` is not enabled.

**Fix:** Set `TRACE_CONTEXT=true` or enable the OTel plugin with `OTEL_ENABLED=true` (which enables trace context automatically).

### $_SERVER trace variables are empty

Trace context is disabled, or the variables are being checked outside of OxPHP.

**Check:** The `OXPHP_TRACE_ID`, `OXPHP_SPAN_ID`, `OXPHP_PARENT_SPAN_ID` and `OXPHP_TRACEPARENT` variables only exist when trace context is on (`TRACE_CONTEXT=true` or `OTEL_ENABLED=true`) and the request is served by OxPHP. Test with:

```php
<?php
echo $_SERVER['OXPHP_TRACE_ID'] ?? 'trace context not enabled';
```

### Spans not appearing in Jaeger/Tempo

**Check:** Verify the OTLP endpoint is reachable from the OxPHP container:

```bash
docker compose exec app curl -v http://jaeger:4317
```

**Check:** Verify the plugin is enabled:

```bash
curl -s http://localhost:9090/config | jq '.plugins'
```

**Fix:** Ensure `OTEL_ENABLED=true` and the `OTEL_EXPORTER_OTLP_ENDPOINT` points to the correct collector address.

### Span export errors in the log

OxPHP sends spans to the collector in batches, a batch in one export or, when too large, in several (see `OTEL_BSP_MAX_EXPORT_BATCH_SIZE`). It logs a failed export on its own lines, with `plugin` set to `otel`:

- `WARN` `OTLP span export failed, retrying once` — the first attempt failed fast, without an answer from the collector, and is being retried. Fields: `spans` (the spans of the export), `error`.
- `ERROR` `OTLP span export failed, the batch is dropped` — the export failed for good, and its spans are not sent again. Fields: `spans`, `retried`, `error`.
- `WARN` `OTLP HTTP request got no response` — over `http/protobuf` only, once for each attempt that got no answer from the collector. `error` says why: the connection was refused or reset, the name did not resolve, the TLS handshake failed, the request ran into `OTEL_EXPORTER_OTLP_TIMEOUT`. The two lines above say no more than `HTTP export failed: network error` for any of these.
- `WARN` `OTLP span export got no answer within the timeout; the next export opens a new connection` — over gRPC only, after an export whose `error` reads `transport error: Timeout expired`: connected, the collector did not answer within `OTEL_EXPORTER_OTLP_TIMEOUT`.
- `ERROR` `OTLP span exporter could not be built anew; the next export goes over the connection that got no answer` — over gRPC only, when the exporter that would open the new connection could not be built, such as an `https://` endpoint whose trust store can no longer be read. Field: `error`.
- `WARN` `OTel export queue is full, spans are dropped; …` — the first span that found the export queue full, logged once; `oxphp_otel_export_queue_dropped_spans_total` counts them all. Field: `queue_size`.
- `WARN` `OTLP HTTP response broke off after its status line` — over `http/protobuf` only: the collector answered, but its connection closed or failed before the rest of the answer arrived. Fields: `status`, `error`. The export ends as that status says, and is not retried.

An export of [PHP's log records](#php-logs) fails the same ways, on lines of its own: `WARN` `OTLP log export failed, retrying once` and `ERROR` `OTLP log export failed, the batch is dropped`, with `records` in place of `spans`, and over gRPC `WARN` `OTLP log export got no answer within the timeout; the next export opens a new connection` and `ERROR` `OTLP log exporter could not be built anew; the next export goes over the connection that got no answer`. A full log queue is logged once, as `WARN` `OTel log export queue is full, PHP log records are dropped; …`. The OpenTelemetry library's own line for a failed log export is named `BatchLogProcessor.ExportError`.

An export of the [request duration metric](#request-duration-metric) fails the same ways, and the two `OTLP HTTP` lines above come for it too. Its own lines are `WARN` `OTLP metric export failed, retrying once`, `ERROR` `OTLP metric export failed and is not sent again` (fields `retried`, `error`), and over gRPC `WARN` `OTLP metric export got no answer within the timeout; the next export opens a new connection` and `ERROR` `OTLP metric exporter could not be built anew; the next export goes over the connection that got no answer`. The OpenTelemetry library's own line for a failed metric export is named `PeriodicReader.ExportError`.

Every `ERROR` `OTLP span export failed, the batch is dropped` line comes with a second one, written by the OpenTelemetry library, for the same failed export. Its `message` is empty, and the cause is in `error` — over gRPC:

```json
{"level":"ERROR","fields":{"message":"","name":"BatchSpanProcessor.ExportError","error":"Operation failed: TonicTracesClient export failed with gRPC code: Unknown: transport error: connection error: connection reset"}}
```

and over `http/protobuf`:

```json
{"level":"ERROR","fields":{"message":"","name":"BatchSpanProcessor.ExportError","error":"Operation failed: HTTP export failed: network error"}}
```

The library also writes a `WARN` line of its own for every attempt that fails, with a `name` that starts with `Export.Failed.` and a message saying that the data will be lost. It comes before OxPHP decides on its retry, so it is there for a batch the retry then delivers too: a `WARN` `retrying once` line with no `ERROR` line after it means the retry delivered the batch. The collector's own error answers are not retried: they come as a single `ERROR` line with `retried` set to `false`. They name the status, not the collector's message: a rejected API key reads `gRPC code: Unauthenticated` over gRPC and `status code: 401` over `http/protobuf`. `connection reset` in `error` over gRPC, or `Connection reset by peer` in the `OTLP HTTP request got no response` line over `http/protobuf`, points at a connection that something between OxPHP and the collector, such as a load balancer or NAT, dropped while it sat idle. Over gRPC, `transport error: deadline has elapsed` means the export had to connect first and connecting — name lookup, TCP, and the TLS handshake of an `https://` endpoint — did not finish within `OTEL_EXPORTER_OTLP_TIMEOUT`. When the name resolves to several addresses, the timeout is shared out between them, so it can also mean that one address did not answer within its share. An export over a connection whose far side is gone without a reset, such as one a NAT or load balancer dropped silently, runs into `OTEL_EXPORTER_OTLP_TIMEOUT` like any export the collector does not answer in time: over gRPC that reads `transport error: Timeout expired`. The next export goes out on a new connection: over gRPC OxPHP opens one after every export that failed this way, and over `http/protobuf` the HTTP client does not reuse the connection of a request it gave up on. Behind a TCP load balancer, which keeps each connection on one collector, a new connection can reach another collector, so one that hangs while its system still acknowledges the data does not get every export after it. A single collector that hangs fails the exports until it recovers, whatever the connection. Over gRPC on Linux the old connection is also closed, once what was sent on it has gone unacknowledged for that long. [OpenTelemetry Export Metrics](../operations/metrics.md#opentelemetry-export-metrics) counts the failed exports, their spans, and the retries, and explains when an export is retried.

### High sampling volume in production

Exporting every span is expensive at high traffic volumes.

**Fix:** Reduce the sampling ratio:

```bash
OTEL_TRACES_SAMPLER=parentbased_traceidratio
OTEL_TRACES_SAMPLER_ARG=0.1   # Sample 10% of traces
```

Parent-based sampling means that if an incoming request carries a sampled trace, it will always be sampled regardless of the ratio. New traces started at OxPHP are sampled at the configured rate. If `OTEL_TRACES_SAMPLER` is set to an unknown value, OxPHP logs a warning and falls back to `parentbased_traceidratio`.

The sampler decides once per request, when the request arrives. A request it does not sample exports no spans at all, APM spans included, and the `traceparent` it hands on (`OXPHP_TRACEPARENT`, `oxphp_apm_header()`, the response header) ends in `-00`, so the services it calls can drop the trace too.

## See Also

- [PHP Functions](../php/functions.md#oxphp_apm_start) -- `oxphp_apm_*()` function reference
- [New Relic](new-relic.md) -- sending traces, the request duration metric and PHP's log records to New Relic's OTLP endpoint
- [Decorators](decorators.md) -- attribute-based function interception including `#[Trace]`
- [Access Logging](access-logging.md) -- structured JSON logs with trace fields
- [Request IDs](request-ids.md) -- how request IDs interact with trace context
- [Metrics](../operations/metrics.md) -- Prometheus metrics reference
- [Health Checks](../operations/health-checks.md) -- `/config` endpoint showing trace context status
- [Configuration Reference](../operations/configuration.md) -- all environment variables
