---
title: HTTP Request API
description: Object-oriented API for accessing HTTP request data in OxPHP, replacing PHP superglobals with a type-safe, lazy-loading interface.
---

# HTTP Request API

OxPHP provides an object-oriented API for accessing HTTP request data. Instead of reading `$_GET`, `$_POST`, `$_COOKIE`, `$_FILES`, and `$_SERVER`, you call methods on a `Request` object that returns exactly what you ask for — no more, no less.

## Table of Contents

- [Overview](#overview)
- [Getting the Request Object](#getting-the-request-object)
- [RequestInterface Methods](#requestinterface-methods)
  - [URI and Method](#uri-and-method)
  - [Protocol](#protocol)
  - [Query Parameters](#query-parameters)
  - [Parsed Body](#parsed-body)
  - [Headers](#headers)
  - [Cookies](#cookies)
  - [Raw Body](#raw-body)
  - [File Uploads](#file-uploads)
  - [Client](#client)
  - [Script](#script)
  - [Trace Context](#trace-context)
  - [Timing](#timing)
  - [Attributes](#attributes)
  - [Session](#session)
- [SessionInterface](#sessioninterface)
- [UploadedFileInterface](#uploadedfileinterface)
- [AttributesInterface](#attributesinterface)
- [Exceptions](#exceptions)
- [SUPERGLOBALS_ENABLED](#superglobals_enabled)
- [Worker Mode](#worker-mode)
- [IDE Support](#ide-support)
- [Examples](#examples)

---

## Overview

`oxphp_http_request()` returns a read-only proxy to the HTTP request data stored in the current worker thread. Data is fetched lazily — a single method call like `$request->header('Accept')` goes directly to the Rust-side data structure and returns just that value. Of the full-array calls, `query()` and `payload()` keep their parsed result on the object they were called on; `headers()`, `cookies()` and `files()` build theirs afresh every time. Nothing is kept for the request: each call to `oxphp_http_request()` returns a new object, with a new set of those caches.

**Why use it instead of superglobals?**

- **JSON body parsing is built in.** `$request->payload()` hands back a decoded `application/json` body and the fields of an `application/x-www-form-urlencoded` body on any method that carries one, and the text fields of a `POST` `multipart/form-data` body, without extra code. The exact returns are in [Parsed Body](#parsed-body).
- **No array key typos.** `$request->method()` is harder to mistype than `$_SERVER['REQUEST_METHOD']`.
- **Type-detected file uploads.** `$request->file('avatar')->type()` returns the MIME type determined from the file's actual contents, not the client-supplied value.
- **Testable.** Because behavior is defined by interfaces, you can inject mock implementations in unit tests.
- **Superglobals stay available.** Setting `SUPERGLOBALS_ENABLED=false` is optional. The object API works regardless.

---

## Getting the Request Object

```php
<?php
$request = oxphp_http_request();
```

Call `oxphp_http_request()` anywhere in a script executing inside an active HTTP request, including inside the `oxphp_worker()` callback:

```php
<?php
oxphp_worker(function () {
    $request = oxphp_http_request();
    $method = $request->method();
    // ...
});
```

---

## RequestInterface Methods

### URI and Method

```php
$request->method(): string
```

Returns the HTTP method in uppercase: `"GET"`, `"POST"`, `"PUT"`, `"PATCH"`, `"DELETE"`, etc.

```php
$request->isMethod(string $method): bool
```

Case-insensitive method check.

```php
$request->path(): string
```

The URI path without the query string: `"/users/42"`.

```php
$request->fullUri(): string
```

The complete URI including scheme, host, optional non-standard port, path, and query string: `"https://example.com:8080/users/42?page=2"`. Standard ports (80 for HTTP, 443 for HTTPS) are omitted.

```php
$request->scheme(): string
```

`"https"` or `"http"`.

```php
$request->isSecure(): bool
```

`true` when the scheme is `"https"`.

```php
$request->host(): string
```

Hostname from the `Host` header. Returns an empty string when the header is absent (an HTTP/1.0 request in origin form, `GET /path`, sent without a `Host` header). Over HTTP/2 the `Host` header is the request's `:authority`, and over HTTP/1.1 and HTTP/1.0 the host of a request target in absolute form (`GET http://example.com/path`), as described in [Server Variables](server-variables.md#standard-variables).

```php
$request->port(): int
```

Port from the `Host` header. When not explicitly present, returns the default for the scheme: `80` for HTTP, `443` for HTTPS. A port left empty, as in `Host: example.com:`, counts as not present. `$_SERVER['SERVER_PORT']` holds the same number.

> **Behind a reverse proxy:** `scheme()`, `isSecure()`, `host()`, and `port()` honor `X-Forwarded-Proto` and `X-Forwarded-Host` when `TRUSTED_PROXIES` includes the peer. Without trusted proxies they reflect the direct connection.

```php
$request->queryString(): ?string
```

The raw query string without the leading `?`. Returns `null` when there is no query string.

---

### Protocol

```php
$request->httpProtocol(): string
```

The full protocol string: `"HTTP/1.1"` or `"HTTP/2"`.

```php
$request->httpProtocolVersion(): string
```

The version number only: `"1.1"` or `"2"`.

---

### Query Parameters

```php
$request->query(?string $key = null, mixed $default = null): mixed
```

Access query string parameters. `query()` parses the query string as PHP parses it for `$_GET`, with the parser `parse_str()` uses, whether or not `SUPERGLOBALS_ENABLED` or `variables_order` has PHP fill `$_GET`.

| Call | Returns |
|------|---------|
| `$request->query()` | All parameters, as PHP files them in `$_GET` |
| `$request->query('page')` | The value of `page` (a string, or an array for `page[]=` or `page[x]=`), or `null` if absent |
| `$request->query('page', 1)` | The value of `page`, or `1` if absent |

```php
// Request: GET /search?q=oxphp&tags[]=php&tags[]=async&filter[status]=open
$request->query('q');       // "oxphp"
$request->query('tags');    // ["php", "async"]
$request->query('filter');  // ["status" => "open"]
$request->query('tags[]');  // null — the parameter is named "tags"
```

A repeated name holds its last value: `?a=1&a=2` reads as `'2'`, and `?k=1&k[]=2` reads `k` as `['2']`. `$default` is returned as-is when the key is absent. A parameter sent without a value (`?flag`) and one sent empty (`?flag=`) both read as `''`, not `null`. A pair with no name (`?=x`) is left out.

A call that finds no array kept on its `Request` object parses the string and keeps the array as it returns; a second `oxphp_http_request()` parses again.

#### Decoding

Names and values are percent-decoded, and `+` is read as a space:

```php
// Request: GET /search?q=%D0%9F%D1%80%D0%B8%D0%B2%D0%B5%D1%82&tag=a+b
$request->query('q');    // "Привет"
$request->query('tag');  // "a b"
```

Values are byte strings, so an escape encoding something that is not valid UTF-8 survives intact — a signed token or a binary id can still be verified against the bytes as sent. `queryString()` remains the way to read the query string exactly as it arrived, undecoded.

Names are filed the way PHP files every superglobal name. Leading spaces are dropped, `' '` and `'.'` become `'_'`, a `'['` with no closing `']'` becomes `'_'`, and a name ends at a `NUL` byte (`%00`). So `?a.b=1` is read as `query('a_b')`:

```php
// Request: GET /?a.b=1&sp+ace=1
$request->query('a_b');     // "1"
$request->query('a.b');     // null
$request->query('sp_ace');  // "1"
```

#### Limits

`max_input_vars`, `max_input_nesting_level` and `arg_separator.input` apply as they do to `$_GET`, and so does the `filter` extension's `filter.default`. Every pair counts toward `max_input_vars`, a repeat of a name and a pair with no name included.

When PHP fills `$_GET` (`SUPERGLOBALS_ENABLED` on and a `G` in `variables_order`, both the default), `query()` returns the array PHP built for it when the request started, as it was then. A write to `$_GET` does not reach `query()`, and `query()` parses nothing and raises nothing: whatever the parse had to warn about, PHP warned about once, while building `$_GET`.

Otherwise `query()` parses the string itself, and the parse raises the warnings `parse_str()` raises, through the script's error handler:

- `Input variables exceeded N`, past `max_input_vars`, where the parse stops;
- `Input variable nesting level exceeded N`, past `max_input_nesting_level` and only while `display_errors` is off. The parse drops that parameter and whatever was already filed under its name, and goes on.

If the handler throws, as framework handlers that turn warnings into `ErrorException` do, `query()` and `query($key)` throw and keep nothing, so the next call to find no array kept parses the string again and warns again. Without such a handler the warning is reported like any other, and `query()` holds what the parse kept.

The client decides whether a limit is passed: a query string of a few hundred bytes nests past the default level of 64. Code that calls `query()` under a throwing handler can make the first call under one that returns `false`, which has the warning reported as with no handler installed:

```php
set_error_handler(static fn (): bool => false);
try {
    $params = $request->query();
} finally {
    restore_error_handler();
}
```

---

### Parsed Body

```php
$request->payload(?string $key = null, mixed $default = null): mixed
```

Returns the parsed request body. The body is parsed according to the `Content-Type` header:

| Content-Type | Returns |
|---|---|
| `application/x-www-form-urlencoded` | Associative array of field values, on any method that carries a body |
| `multipart/form-data` | Associative array of text field values, on a POST request; an empty array on any other method |
| `application/json` | The decoded value — an array for an object or an array, otherwise the scalar itself (`string`, `int`, `float`, `bool`); `null` for invalid JSON and for a literal `null` body |
| Any other value | `null`. The JSON row matches by prefix, so anything beginning `application/json` — `application/json-patch+json`, for one — takes it, while `text/json` and `application/vnd.api+json` land here. The two form rows match the type the way PHP does when it picks a parser for a `POST` body: the name up to the first `;`, `,` or space, compared whole and ignoring case. So `application/x-www-form-urlencoded; charset=UTF-8` is a form, and `application/x-www-form-urlencoded-x` lands here |

On `POST`, the two form rows return what PHP parsed the body into. PHP parses a form body for `POST` alone, so on `PUT`, `PATCH`, `DELETE` and `QUERY`, the other methods the server reads a body for, `payload()` runs an urlencoded body through the parser `parse_str()` uses and `$_POST` stays empty, as it does under PHP. That parser splits fields on `arg_separator.input` (`&` by default), stops at a raw NUL byte, and raises the `max_input_vars` warning from the `payload()` call that reaches the limit. `post_max_size` does not limit this parsing, or a JSON body on any method: by then the server has read the body into memory, so what bounds it is the server's own limit of 10 MiB, or `MAX_QUERY_BODY` on `QUERY`.

A `multipart/form-data` body on a method other than `POST` is not parsed: `payload()` returns an empty array, `file()` returns `null`, and the body is left for [`request_parse_body()`](https://www.php.net/manual/en/function.request-parse-body.php) to read.

Form fields come back as the body arrived rather than as your code left it: writing to `$_POST` separates a copy for the script, and `payload()` goes on reading the array PHP parsed out of the body.

Reading a body leaves `json_last_error()` as it was. A JSON body that does not parse does not set it, and one that does parse does not clear an earlier failure.

The parsed result is cached on the first call and reused by later calls on the same object. A second `oxphp_http_request()` is a second object, with a cache of its own — it builds the result again.

| Call | Returns |
|------|---------|
| `$request->payload()` | The entire parsed body |
| `$request->payload(null, [])` | The entire parsed body, or `[]` when there is none — an empty body, a `Content-Type` from the last row above, invalid JSON, or a literal JSON `null` |
| `$request->payload('email')` | A single field value, or `null` if absent |
| `$request->payload('email', '')` | A single field value, or `''` if absent |

A key lookup only reaches into an array payload. On a JSON body that decoded to a scalar there are no keys, so `payload('anything')` returns the default. A body of `false` or `0` is a value the default does not stand in for.

```php
<?php
// JSON request: POST /api/users
// Content-Type: application/json
// Body: {"name": "Alice", "role": "admin"}

$name = $request->payload('name');  // "Alice"
$role = $request->payload('role');  // "admin"
$data = $request->payload();        // ["name" => "Alice", "role" => "admin"]
```

---

### Headers

```php
$request->header(string $name, ?string $default = null): ?string
```

Returns the raw header value. Header names are case-insensitive. A list such as `Accept` or `X-Forwarded-For` comes back as one string — parsing it is your responsibility — and a header sent as several lines with the same name comes back as one string too, its lines joined the way [`$_SERVER` joins them](server-variables.md#http-request-headers). A header sent with an empty value (`X-Foo:`) reads as `''`, not `$default`.

The name is matched as sent, without the `HTTP_` mapping of `$_SERVER`: `header('X_Api_Key')` does not return an `X-Api-Key` header. This is also how to read a header whose name contains `_` or `.`, which [`$_SERVER` leaves out](server-variables.md#http-request-headers); `headers()` lists those too.

```php
$request->hasHeader(string $name): bool
```

Returns `true` if the named header is present.

```php
$request->headers(): array
```

Returns all headers as an associative array. Each key is the header name in lowercase — a client's `Content-Type` is listed as `content-type`, over HTTP/1.1 and HTTP/2 alike — so look a key up in lowercase, or use `header()`, which ignores case. Each value is the header's value, its lines joined as `header()` joins them when it was sent as several.

```php
<?php
$accept = $request->header('Accept');
// "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"

if ($request->hasHeader('Authorization')) {
    $token = $request->header('Authorization');
}

$all = $request->headers();
// ["content-type" => "application/json", "accept" => "...", ...]
```

---

### Cookies

```php
$request->cookie(string $name, ?string $default = null): ?string
```

Returns the value of a single cookie, or `$default` if the cookie is not present. A cookie sent empty (`Cookie: a=`) reads as `''`, not `$default`.

```php
$request->cookies(): array
```

Returns all cookies as an associative array of name-value pairs.

The `Cookie` header is split the way PHP splits it for `$_COOKIE`. A pair with no name (`=x`) is ignored, a name with no `=` is a cookie with an empty value, and whitespace is trimmed only from the start of a name, so `Cookie: a=1 ; b=2` gives `a` the value `'1 '`. Of two cookies with one name the first is kept, in `cookie()` and `cookies()` alike. Browsers list the cookie with the longer path first, and `$_COOKIE` keeps the first as well for a name without brackets. At most `max_input_vars` cookies are parsed, the limit PHP applies to `$_COOKIE`, and a pair with no name does not count toward it.

#### Decoding

Cookies decode differently from query parameters, following what PHP does when building `$_COOKIE`: values are percent-decoded, but `+` stays a literal `+`, and names are not decoded at all.

```php
// Cookie: token=a%20b; sep=a+b; %D0%BA=1
$request->cookie('token');  // "a b"   — percent-escapes decoded
$request->cookie('sep');    // "a+b"   — unlike query(), "+" is not a space
$request->cookie('%D0%BA'); // "1"     — look up by the name as sent
```

Cookie names are reported as sent, unlike query parameter names. PHP rewrites `' '`, `'.'` and `'['` in every superglobal name, cookies included, so `Cookie: a.b=1` lands in `$_COOKIE` as `a_b` while `cookie('a.b')` and `cookies()['a.b']` use the name the client sent.

That rewrite can also land one cookie on another's key. With `Cookie: a.b=1; a_b=2` both names become `a_b` in `$_COOKIE`, which keeps the first, while the object API keeps them apart:

```php
// Cookie: a.b=1; a_b=2
$_COOKIE['a_b'];           // "1" — a.b, rewritten, came first
$request->cookie('a_b');   // "2"
$request->cookie('a.b');   // "1"
```

So do not validate a cookie through one API and read it through the other: the two can disagree on the value, not only on the name.

Values are byte strings, so a signed cookie or `setcookie('sid', random_bytes(16))` round-trips as the exact bytes it was set with.

```php
<?php
$theme   = $request->cookie('theme', 'light');   // "dark" or "light"
$session = $request->cookie('session');           // null if absent
$all     = $request->cookies();                   // ["theme" => "dark", ...]
```

---

### Raw Body

```php
$request->body(): string
```

Returns the raw request body bytes. This is the OxPHP equivalent of `file_get_contents('php://input')`. Unlike `payload()`, `body()` is not cached — each call goes to the underlying data structure.

```php
$request->contentType(): ?string
```

Returns the value of the `Content-Type` header, or `null` if absent.

```php
<?php
// Read raw body for signature verification
$raw       = $request->body();
$signature = $request->header('X-Hub-Signature-256');
$valid     = hash_hmac('sha256', $raw, $secret) === $signature;
```

`body()` and `payload()` are independent. You can call both in the same request.

---

### File Uploads

```php
$request->file(string $name): ?UploadedFileInterface
```

Returns the uploaded file for the given field name, or `null` if the field is not present. For array fields (`name="photos[]"`), returns the first file.

```php
$request->files(?string $name = null): array
```

| Call | Returns |
|------|---------|
| `$request->files()` | All uploaded files as a flat array of `UploadedFileInterface` |
| `$request->files('photos')` | All files for the `photos` field (supports `name="photos[]"`) |

Both build new `UploadedFileInterface` objects on every call. Two `file('avatar')` calls return two objects for the same uploaded file, and a type one of them has detected with `type()` is not known to the other. Keep the object you got if you need it more than once, as the example below does.

```php
<?php
$avatar = $request->file('avatar');

if ($avatar && $avatar->isValid()) {
    $mime = $avatar->type();    // Detected from file contents, not the client claim
    $name = $avatar->name();    // Original filename
    $avatar->moveTo('/var/uploads/' . basename($name));
}

// Multiple files
$photos = $request->files('photos');  // UploadedFileInterface[]
foreach ($photos as $photo) {
    if ($photo->isValid()) {
        $photo->moveTo('/var/uploads/' . basename($photo->name()));
    }
}
```

---

### Client

```php
$request->ip(): string
$request->remotePort(): int
```

Returns the client IP address. When `TRUSTED_PROXIES` is configured and the request peer is in the trusted set, this is the rightmost untrusted address from `X-Forwarded-For` or RFC 7239 `Forwarded` — or, when `TRUSTED_PROXIES` names `cloudflare` and the forwarding chain shows the request arrived from a Cloudflare edge, the `CF-Connecting-IP` address. Otherwise it is the direct peer IP — typically your load balancer, not the end client.

The raw `X-Forwarded-For` header remains available via `$request->header('X-Forwarded-For')` for advanced cases, but parsing it manually is rarely correct (leftmost vs rightmost, no CIDR trust check). Configure `TRUSTED_PROXIES` instead — see [Trusted Proxies](../security/trusted-proxies.md).

`remotePort()` returns the client's port, the value of `$_SERVER['REMOTE_PORT']`. It follows the address: when `TRUSTED_PROXIES` takes the address from a forwarding header, the port comes from the same entry, and is `0` when that entry carries none.

---

### Script

```php
$request->scriptName(): string
$request->scriptFilename(): string
$request->pathInfo(): ?string
$request->deniedPattern(): ?string
```

These return the script keys of `$_SERVER`, with or without `SUPERGLOBALS_ENABLED`:

| Method | `$_SERVER` key | Example for `GET /index.php/news` |
|--------|----------------|-----------------------------------|
| `scriptName()` | `SCRIPT_NAME`, `DOCUMENT_URI` | `"/index.php"` |
| `scriptFilename()` | `SCRIPT_FILENAME` | `"/var/www/html/public/index.php"` |
| `pathInfo()` | `PATH_INFO` | `"/news"` |
| `deniedPattern()` | `OXPHP_DENIED_PATTERN` | `null` |

`scriptName()` is the script's path under the document root. A worker entry outside the document root is named by its file name alone, `"/worker.php"`. `PHP_SELF` is `scriptName() . ($request->pathInfo() ?? '')`.

`pathInfo()` is the percent-decoded rest of the path after the script name, and `null` when there is none: on `/index.php`, and on an app route that framework mode rewrites to the entry. See [PATH_INFO Behavior](../features/routing.md#path_info-behavior) for when a request has one.

On a request that `PHP_DENY_PATHS` or `.oxphpdeny` sends to the `PHP_DENY_FALLBACK` script, `scriptName()` and `scriptFilename()` name the fallback script, `pathInfo()` is the denied path, which `$_SERVER` also carries as `OXPHP_DENIED_PATH`, and `deniedPattern()` is the pattern that matched. On every other request `deniedPattern()` is `null`. See [PHP Deny](../security/php-deny.md#php-script).

The document root is not a request value; read it from [`oxphp_server_info()['document_root']`](functions.md#oxphp_server_info).

---

### Trace Context

```php
$request->traceContext(): ?TraceContextInterface
```

Returns the request's W3C trace context, or `null` when trace context is off. It is on with `TRACE_CONTEXT=true` or `OTEL_ENABLED=true` — see [Distributed Tracing](../features/distributed-tracing.md).

| Method | `$_SERVER` key | Value |
|--------|----------------|-------|
| `traceId()` | `OXPHP_TRACE_ID` | 32 lowercase hex chars: the incoming trace id, or a new one when no valid `traceparent` came in |
| `spanId()` | `OXPHP_SPAN_ID` | 16 lowercase hex chars: the span this server opened for the request |
| `parentSpanId()` | `OXPHP_PARENT_SPAN_ID` | 16 lowercase hex chars from the incoming `traceparent`, or `null` when no valid one came in (`$_SERVER` carries `""`) |
| `traceparent()` | `OXPHP_TRACEPARENT` | The `traceparent` to send on a call made from this request: `00-{traceId}-{spanId}-{flags}`; with `OTEL_ENABLED=true` the flags say whether the server sampled the request — see [Trace Context in PHP](../features/distributed-tracing.md#trace-context-in-php) |

```php
<?php
$ctx = oxphp_http_request()->traceContext();
if ($ctx !== null) {
    error_log(sprintf('[trace=%s span=%s] order created', $ctx->traceId(), $ctx->spanId()));
}
```

The object holds the ids themselves rather than reading the request, so it can be kept and read after the request has ended. Each call builds a new one.

---

### Timing

```php
$request->startTime(bool $asFloat = false): int|float
```

Returns the Unix timestamp of when a PHP worker took this request — the same moment as `$_SERVER['REQUEST_TIME_FLOAT']`. The time the request spent waiting for a free worker is not included; the `oxphp_queue_wait_us` [metric](../operations/metrics.md) reports that wait.

| Call | Returns |
|------|---------|
| `$request->startTime()` | Integer seconds: `1711234567` |
| `$request->startTime(true)` | Float with sub-second precision: `1711234567.3412` |

```php
<?php
$elapsed = microtime(true) - $request->startTime(true);
error_log(sprintf("PHP has been handling this request for %.3fs", $elapsed));
```

---

### Attributes

```php
$request->attributes(): AttributesInterface
```

Returns the mutable attributes container held by this `Request` object. Use attributes to hand data from middleware to route handlers and to whatever else receives the same object, instead of reaching for a global variable.

```php
<?php
// In authentication middleware
$request->attributes()->set('user', $authenticatedUser);

// In the route handler
$user = $request->attributes()->get('user');
```

A name is a key of the array `all()` returns, so a name PHP reads as an integer, such as `'7'`, is the integer key `7` there, as in any PHP array.

The container belongs to the object, not to the request. `oxphp_http_request()` returns a new `Request` on every call, and the container you take from it is a new, empty one, so a write made through one call is not readable through another — the default comes back instead, with no warning and no log line:

```php
<?php
oxphp_http_request()->attributes()->set('tenant_id', $id);
oxphp_http_request()->attributes()->get('tenant_id');   // null — a second Request, a second container
```

Pass the object along, as `$request` is in the first of the two examples above, and everything that holds it reads and writes the one container — including a Fiber you hand it to. A Fiber that calls `oxphp_http_request()` for itself gets a container of its own, like any other caller. Because PHP Fibers are cooperative, no two of them are ever inside a container at the same moment.

Nothing is reset between requests, because there is nothing to reset: the container goes when the object holding it does, and the next request's handler calls `oxphp_http_request()` and gets one of its own. An object kept into a later request throws from `attributes()` rather than handing its container over — see [Worker Mode](#worker-mode).

---

### Session

```php
$request->session(): ?SessionInterface
```

Returns a read-only view of `$_SESSION`. Returns `null` if `session_start()` has not been called. Session management (starting, saving, destroying, writing values) uses the standard PHP session functions.

```php
<?php
session_start();
$session = $request->session();

$userId  = $session->get('user_id');
$isAdmin = $session->get('is_admin', false);

// Write session data using standard PHP functions
$_SESSION['last_seen'] = time();
```

---

## SessionInterface

`SessionInterface` is a read-only view of the active session.

```php
namespace OxPHP\Http;

interface SessionInterface
{
    public function id(): string;
    public function name(): string;
    public function get(string $key, mixed $default = null): mixed;
    public function has(string $key): bool;
    public function all(): array;
}
```

| Method | Description |
|--------|-------------|
| `id()` | The session ID, as `session_id()` returns it. If `session_id` is listed in `disable_functions`, returns `""` with a warning — that warning throws instead under an error handler that turns warnings into exceptions. A function the application declares under that name is not called. |
| `name()` | The session name (default: `"PHPSESSID"`), as `session_name()` returns it. If `session_name` is listed in `disable_functions`, returns `""` with a warning — that warning throws instead under an error handler that turns warnings into exceptions. A function the application declares under that name is not called. |
| `get(key, default)` | A single session value, or `$default` if the key is absent |
| `has(key)` | `true` if the key exists in `$_SESSION` |
| `all()` | All session data as an array |

Session values reflect the current state of `$_SESSION` at the time of the call, not the state when `session()` was first called.

---

## UploadedFileInterface

`UploadedFileInterface` represents a single uploaded file.

```php
namespace OxPHP\Http;

interface UploadedFileInterface
{
    public function name(): string;
    public function clientType(): string;
    public function type(): string;
    public function size(): int;
    public function tmpPath(): string;
    public function error(): int;
    public function isValid(): bool;
    public function moveTo(string $destination): bool;
}
```

| Method | Description |
|--------|-------------|
| `name()` | Original filename sent by the client |
| `clientType()` | MIME type declared by the client — do not trust this value for security decisions |
| `type()` | MIME type determined from the file's actual contents using magic byte detection (`mime_content_type()`, from ext/fileinfo). Returns `"application/octet-stream"` when the type cannot be determined. The first call reads the file and keeps the result on this object; later calls on it return that result without reading the file again. That includes `"application/octet-stream"` after a failed detection: later calls return it without a warning. A call that throws instead, under an error handler that turns warnings into exceptions, keeps nothing, and the next call reads the file again. An object from another `file()` or `files()` call reads the file again on its own first call. Once a `moveTo()` on this object has succeeded, a call that reads the file reads it at the destination. Without `mime_content_type()` — ext/fileinfo not loaded, or the function listed in `disable_functions` — every call that would read the file raises a warning and returns `"application/octet-stream"` without keeping it, or throws under an error handler that turns warnings into exceptions; OxPHP also logs one line about it per process at `warn` level, in the server log, and the warnings themselves are logged like any other PHP warning. |
| `size()` | File size in bytes |
| `tmpPath()` | Path to the temporary file on disk |
| `error()` | One of the `UPLOAD_ERR_*` constants |
| `isValid()` | `true` when `error()` is `UPLOAD_ERR_OK` |
| `moveTo(destination)` | Moves the file to `$destination` with `move_uploaded_file()`, without detecting its type. Unless this object keeps a type from before the move — a `type()` call that threw keeps none — `type()` reads the file at the destination afterwards. For a local path that is the moved file, found by the absolute path the move put it at, so a later change of working directory does not matter — including the one PHP makes itself before shutdown functions and destructors run. A stream-wrapper URL is opened again through its wrapper, and the type is detected from what that returns: `"application/octet-stream"` where the wrapper cannot open the URL for reading (with a warning) or cannot `stat` it (`compress.zlib://`, for one; with a warning on PHP 8.4), and under an error handler that turns warnings into exceptions such a call throws instead. For such destinations, call `type()` before `moveTo()`. A `data:` URL is never decoded: `move_uploaded_file()` renames to it as a local file name, which `type()` reads, or, where that fails, copies to the URL, which takes no writes — only an empty upload gets through, with nothing written, and `type()` finds no file. Another object for the same upload that keeps no type from before the move — one fetched again with `file()`, for instance — finds no file: `mime_content_type()` raises a warning for the missing file, and its `type()` returns `"application/octet-stream"` — or throws, under an error handler that turns warnings into exceptions. Returns `false` if the file is invalid or the move fails. A valid file is also not moved, with `false` and a warning, if `move_uploaded_file` is listed in `disable_functions` — that warning throws instead under an error handler that turns warnings into exceptions. A function the application declares under that name is not called. |

Always check `isValid()` before using an uploaded file. Use `type()` rather than `clientType()` when making security-sensitive decisions:

```php
<?php
$file = $request->file('document');

if (!$file || !$file->isValid()) {
    http_response_code(400);
    echo json_encode(['error' => 'Upload failed or missing']);
    return;
}

$detectedMime = $file->type();
// The keys are the allow-list; the extension comes from here, never from the client
$allowed = ['application/pdf' => 'pdf', 'image/jpeg' => 'jpg', 'image/png' => 'png'];

if (!isset($allowed[$detectedMime])) {
    http_response_code(415);
    echo json_encode(['error' => "File type not allowed: $detectedMime"]);
    return;
}

$file->moveTo('/var/uploads/' . bin2hex(random_bytes(8)) . '.' . $allowed[$detectedMime]);
```

---

## AttributesInterface

`AttributesInterface` is the only mutable part of the request object. It is intended for metadata your own code derives — authenticated user, resolved route parameters, locale, feature flags — and reads again further along the same call chain. How far it reaches is how far the `Request` object holding it is passed; see [Attributes](#attributes).

```php
namespace OxPHP\Http;

interface AttributesInterface
{
    public function get(string $key, mixed $default = null): mixed;
    public function set(string $key, mixed $value): void;
    public function has(string $key): bool;
    public function remove(string $key): void;
    public function all(): array;
}
```

| Method | Description |
|--------|-------------|
| `get(key, default)` | Returns the value for `$key`, or `$default` if absent |
| `set(key, value)` | Stores a value |
| `has(key)` | `true` if the key has been set |
| `remove(key)` | Removes the key |
| `all()` | All attributes as an associative array |

---

## Exceptions

Calling `oxphp_http_request()` outside an active request context throws an exception from the `OxPHP\Http\Exception` namespace. So does every method of a `Request` object called where that function would throw, or while a request other than the object's own is being served.

```php
namespace OxPHP\Http\Exception;

class NoActiveRequestException extends \RuntimeException {}
class AsyncContextException extends NoActiveRequestException {}
class WorkerIdleException extends NoActiveRequestException {}
```

| Exception | When thrown |
|-----------|-------------|
| `NoActiveRequestException` | No active HTTP request: CLI, MINIT, after shutdown, or a Fiber that outlives its request. Also a method of a `Request` object called while another request is being served, with the message `Cannot access HTTP request: this Request object belongs to another request` — see [Worker Mode](#worker-mode) |
| `AsyncContextException` | Inside an `oxphp_async()` callback — async workers run on separate threads with no request context |
| `WorkerIdleException` | Worker mode, between requests — the worker is waiting for the next request |

`AsyncContextException` and `WorkerIdleException` both extend `NoActiveRequestException`, so catching the base class handles all cases.

```php
<?php
try {
    $request = oxphp_http_request();
} catch (\OxPHP\Http\Exception\AsyncContextException $e) {
    // Inside oxphp_async() — no request context here
} catch (\OxPHP\Http\Exception\WorkerIdleException $e) {
    // Worker is between requests — do not call oxphp_http_request() here
} catch (\OxPHP\Http\Exception\NoActiveRequestException $e) {
    // Any other case with no active request
}
```

In normal request-handling code, you do not need this try/catch. The exception guard is useful in bootstrap code that might run outside a request context.

---

## SUPERGLOBALS_ENABLED

```bash
SUPERGLOBALS_ENABLED=true    # default — full backward compatibility
SUPERGLOBALS_ENABLED=false   # the $_SERVER request keys and $_GET are not built
```

By default, OxPHP populates `$_GET`, `$_POST`, `$_COOKIE`, `$_FILES`, and `$_SERVER` as usual. The HTTP Object API is available alongside superglobals in this mode.

Setting `SUPERGLOBALS_ENABLED=false` skips the work of describing the request to PHP: the CGI and `HTTP_*` variables are not registered, and the query string is not handed over for PHP to parse. What that leaves is narrower than the name suggests — the request body and the `Cookie` header reach PHP either way, and PHP builds the arrays it makes out of them regardless of this setting:

| Feature | Behavior with `SUPERGLOBALS_ENABLED=false` |
|---------|-------------------------------------------|
| `oxphp_http_request()` | Available — every method answers, including `query()` and `payload()` |
| `php://input` | Available (it is a stream, not a superglobal) |
| `$_SESSION` | Available (managed by PHP's session module) |
| `header()`, `headers_list()` | Available (SAPI output functions) |
| `session_start()`, `session_*()` | Available (native PHP functions) |
| `$_POST`, `$_FILES`, `$_COOKIE` | **Populated as usual** — they are built from the body and the `Cookie` header, which this setting does not touch |
| `$_REQUEST` | Populated — PHP merges it as always (see [Superglobals](superglobals.md#_request)); only what `$_GET` would have contributed is missing |
| `$_GET` | Empty |
| `$_SERVER` | During a request, four keys and no more: `REQUEST_TIME`, `REQUEST_TIME_FLOAT`, `argc` and `argv`, every one of them registered by PHP itself rather than by the server. No `REQUEST_METHOD`, no `REQUEST_URI`, no `HTTP_*`, no process environment. **Worker mode bootstraps differently:** the code above `oxphp_worker()` runs before any request and sees a `$_SERVER` built as though the setting were on — the whole process environment included, plus a placeholder `REQUEST_URI` of `/` |

So this setting is not a way to keep request data out of PHP's globals, and it is not a way to stop a form body being parsed. The work it skips is the per-request `$_SERVER` fold — the CGI and `HTTP_*` variables plus the process environment — and PHP's parse of the query string into `$_GET`.

Code that routes on `$_SERVER['REQUEST_URI']` finds nothing there under this setting and has to read `oxphp_http_request()->path()` instead. In a worker entry script that applies to the handler; the bootstrap above it sees the placeholder `/` described in the table, which is not a route either.

What `$_GET` would have held is `query()`. The script and connection keys have methods of their own: `scriptName()`, `scriptFilename()`, `pathInfo()` and `deniedPattern()` under [Script](#script), `remotePort()` under [Client](#client), and the `OXPHP_TRACE_*` ids under [Trace Context](#trace-context). `DOCUMENT_ROOT` is `oxphp_server_info()['document_root']`, which does not depend on a request.

Use `oxphp_superglobals_enabled()` to check the current setting at runtime:

```php
<?php
if (!oxphp_superglobals_enabled()) {
    $method = oxphp_http_request()->method();
} else {
    $method = $_SERVER['REQUEST_METHOD'];
}
```

---

## Worker Mode

In worker mode, `oxphp_http_request()` builds a new `Request` every time it is called — once per call, not once per request. Call it inside the handler and pass the object where it is needed, as the example below does.

```php
<?php
// worker.php

require __DIR__ . '/vendor/autoload.php';
$app = new MyApp\Application();

oxphp_worker(function () use ($app) {
    $request = oxphp_http_request();
    $app->handle($request);
});
```

Do not keep an object past the handler that built it. A `Request` belongs to the request it was created in. Kept in a static, a container or a closure and called while the worker serves a later request, every one of its methods throws `NoActiveRequestException` with the message `Cannot access HTTP request: this Request object belongs to another request`, so neither that request's data nor what the object cached in its own request — the `query()` array, the parsed `payload()`, the attributes container — reaches the code serving it. That includes an object built in the worker script before `oxphp_worker()` is called: it belongs to the boot, not to any request. It includes one read by a destructor, too: when the cycle collector runs that destructor while a later request is being served, the exception is raised in that request, at whichever statement the collector ran from. Nothing on a `Request` is cleared when the next request begins — what the soft reset between requests does cover is listed under [What Gets Reset Between Requests](../features/worker-state.md#what-gets-reset-between-requests).

---

## IDE Support

Install the stub package to get autocompletion and type checking in PhpStorm, VS Code, or any LSP-aware editor, and to let PHPStan or Psalm check calls to OxPHP functions:

```bash
composer require --dev oxphp/stubs
```

The package is one file, `vendor/oxphp/stubs/oxphp.stub.php`, declaring every function, class, interface and enum the server registers. Each release of the package has the same version number as the server release it was cut from.

- **PhpStorm, VS Code (Intelephense):** they index `vendor/`, so installing the package is enough.
- **PHPStan:** with `phpstan/extension-installer` the package configures itself. Without it, add the file to `phpstan.neon`:

  ```neon
  parameters:
      scanFiles:
          - vendor/oxphp/stubs/oxphp.stub.php
  ```

- **Psalm:** add `<stubs><file name="vendor/oxphp/stubs/oxphp.stub.php" /></stubs>` to `psalm.xml`.

The stub file is never autoloaded: under OxPHP its declarations would collide with the ones the server makes. No runtime dependency is added; the package is `require-dev` only.

---

## Examples

### Traditional Mode

```php
<?php
$request = oxphp_http_request();

$method = $request->method();         // "GET"
$path   = $request->path();           // "/api/articles"
$page   = $request->query('page', 1); // "2" or 1 (default)

// Authorization header
if (!$request->hasHeader('Authorization')) {
    http_response_code(401);
    echo json_encode(['error' => 'Unauthorized']);
    exit;
}

$token = $request->header('Authorization');

// Structured logging with request metadata
error_log(sprintf(
    '[%s] %s %s from %s',
    oxphp_request_id(),
    $method,
    $path,
    $request->ip()
));
```

### POST with JSON Body

```php
<?php
$request = oxphp_http_request();

if (!$request->isMethod('POST')) {
    http_response_code(405);
    exit;
}

$email    = $request->payload('email');
$password = $request->payload('password');

if (!$email || !$password) {
    http_response_code(400);
    echo json_encode(['error' => 'email and password are required']);
    exit;
}

// payload() handles JSON, form-urlencoded, and multipart
// No manual json_decode() or $_POST check needed
$user = authenticate($email, $password);

header('Content-Type: application/json');
echo json_encode(['token' => $user->generateToken()]);
```

### Middleware Attributes

```php
<?php
// auth-middleware.php
function authenticate_request(\OxPHP\Http\RequestInterface $request): void
{
    $token = $request->header('Authorization');
    if (!$token) {
        http_response_code(401);
        exit;
    }

    $user = verify_token(str_replace('Bearer ', '', $token));
    if (!$user) {
        http_response_code(403);
        exit;
    }

    $request->attributes()->set('user', $user);
}

// route-handler.php
$request = oxphp_http_request();
authenticate_request($request);

$user = $request->attributes()->get('user');
echo json_encode(['id' => $user->id, 'name' => $user->name]);
```

### Worker Mode with Session

```php
<?php
// worker.php
require __DIR__ . '/vendor/autoload.php';

oxphp_worker(function () {
    $request = oxphp_http_request();

    if ($request->path() === '/login' && $request->isMethod('POST')) {
        $username = $request->payload('username');
        $password = $request->payload('password');

        if (verify_credentials($username, $password)) {
            session_start();
            $_SESSION['user'] = $username;
            $_SESSION['authenticated'] = true;
            session_write_close();
            header('Location: /dashboard');
        } else {
            http_response_code(401);
            echo 'Invalid credentials';
        }
        return;
    }

    if ($request->path() === '/dashboard') {
        session_start();
        $session = $request->session();

        if (!$session || !$session->get('authenticated')) {
            session_write_close();
            header('Location: /login');
            return;
        }

        echo 'Welcome, ' . htmlspecialchars($session->get('user'));
        session_write_close();
    }
});
```

`session_write_close()` on every path out puts the write, and the release of whatever the save handler locked, where your application puts them. A session left open is written and closed when its request ends. A session, open or closed, travels with its request: it is taken off the worker while the request is paused and put back when it resumes, so a request run in between never sees it. A worker keeps one session open at a time, though, so while a request is paused with its session open the worker takes no new request, and `session_start()` in the other requests it is running waits until that session is closed. Close it once its data is final — before an `oxphp_async_await()`, an `oxphp_sleep()` or a socket wait under `RUNTIME_HOOKS` in particular; the closed session's id and `$_SESSION` stay with the request that closed it. See [Worker State Between Requests](../features/worker-state.md#sessions).

---

## See Also

- [Superglobals](superglobals.md) — how OxPHP populates `$_SERVER`, `$_GET`, `$_POST`, `$_COOKIE`, and `$_FILES`
- [PHP Functions](functions.md) — full reference for `oxphp_http_request()`, `oxphp_superglobals_enabled()`, and all other built-in functions
- [Worker Mode](../features/worker-mode.md) — persistent PHP workers and the request lifecycle
- [Configuration Reference](../operations/configuration.md) — `SUPERGLOBALS_ENABLED` and other environment variables
