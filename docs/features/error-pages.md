---
title: Custom Error Pages
description: Serve branded HTML error pages for 4xx and 5xx responses in OxPHP, loaded once at startup and served from memory.
---

# Custom Error Pages

OxPHP serves branded HTML error pages for 4xx and 5xx responses. Error pages are loaded from disk once at startup and served from memory, so no disk I/O occurs during request handling.

## How It Works

1. At startup, OxPHP reads the directory specified by `ERROR_PAGES_DIR` and loads every valid `{status}.html` file into memory.
2. Files must be named with a numeric HTTP status code in the 400–599 range (for example, `404.html`, `503.html`). Files with non-numeric names, status codes outside that range (including `200.html`), or non-`.html` extensions are silently ignored.
3. When OxPHP generates a 4xx or 5xx response, it checks for a matching pre-loaded error page. If one exists, OxPHP replaces only the body and the headers that describe it: `Content-Type` is set to `text/html; charset=utf-8`, `Content-Length` to the page size, and headers coupled to the original body (`Content-Encoding`, `ETag`, `Last-Modified`) are dropped so they cannot mislabel or revalidate the replacement (for example a PHP error body compressed by `ob_gzhandler` will not leave the HTML page tagged `Content-Encoding: gzip`). Headers that describe the response semantics rather than the body are preserved into the custom page — `Content-Range` on a `416 Range Not Satisfiable`, `Retry-After` on a `529 Site is overloaded`, and `Allow` on a `405 Method Not Allowed`.
4. If the directory does not exist or cannot be read at startup, OxPHP logs a warning and continues without custom error pages. Error responses fall back to plain-text bodies until the directory is fixed and the server is restarted.

## Configuration

| Variable | Default | Description |
|----------|---------|-------------|
| `ERROR_PAGES_DIR` | *(unset)* | Directory containing custom error page HTML files. Files must be named `{status}.html` for status codes 400–599. When unset, error responses use plain-text bodies |

## Example Pages

Every error page is a self-contained HTML file named `{status}.html`. Keep them inline-styled with no external assets — a secondary request that fails would otherwise break the error page itself.

### Reusable template

Copy this to each `{status}.html` and change the `<title>`, `<h1>`, and `<p>`:

```html
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <title>500 — Internal Server Error</title>
  <style>
    body { font-family: system-ui, sans-serif; text-align: center; padding: 4rem 1rem; color: #333; }
    h1 { font-size: 2rem; margin-bottom: 0.5rem; }
    p { color: #666; }
  </style>
</head>
<body>
  <h1>Something went wrong</h1>
  <p>Please try again in a moment.</p>
</body>
</html>
```

### Status codes worth providing

OxPHP swaps the body of every 4xx or 5xx that reaches the response pipeline. These are the codes it returns on its own, so provide a file for each:

| File | Status | When OxPHP returns it |
|------|--------|-----------------------|
| `400.html` | Bad Request | A `QUERY` request (RFC 10008) sent without a `Content-Type` header; a request without an HTTP/2 `:authority` whose `Host` header is missing (an HTTP/1.0 request may leave it out), sent on more than one line or not a valid host and port (`Host: example.com:abc`); an HTTP/2 request whose `Host` header names a host or port other than the one its `:authority` names; a request whose absolute-form target or HTTP/2 `:authority` names an empty host (`http://:80/`) or one that is not valid (`http://example.com:abc/`); a request target in none of the forms HTTP gives it (`GET index.php`, an HTTP/2 `:path` without a leading `/`, an HTTP/2 request with neither a `:path` nor an `:authority`, `*` with a method other than `OPTIONS`) |
| `404.html` | Not Found | No matching file or route; a blocked dotfile (`.env`, `.git/`); a direct `.php` request in Framework mode; the default `PHP_DENY_PATHS` fallback |
| `413.html` | Payload Too Large | The request body exceeds the maximum size |
| `416.html` | Range Not Satisfiable | An unsatisfiable `Range` header on a static file (`Content-Range` is preserved) |
| `431.html` | Request Header Fields Too Large | An HTTP/2 request carrying so many distinct header names that there is no room left for the `Host` its `:authority` names. The HTTP/2 layer refuses a request with more names still on its own, with a `431` that has no body and gets no page |
| `500.html` | Internal Server Error | An uncaught or fatal PHP error |
| `501.html` | Not Implemented | A `CONNECT` request, which asks for a tunnel: OxPHP is not a proxy and opens none. One the `400` row above covers gets that `400` instead |
| `503.html` | Service Unavailable | Graceful draining during shutdown; a PHP response that has outgrown `RESPONSE_BUFFER_BYTES` (a stream, with what it wrote before its first flush) and could not be written to a spool file — `RESPONSE_SPOOL_MAX_BYTES` reached, `TMPDIR` not writable, or the disk full — see [Response Buffering](../operations/configuration.md#response-buffering) (`Retry-After` is preserved) |
| `504.html` | Gateway Timeout | PHP's `max_execution_time` (or a `set_time_limit()` limit) ran out — see [Timeouts](timeouts.md) |
| `529.html` | Site is overloaded | The request spent its wait budget — at most `QUEUE_WAIT_TIMEOUT_MS`, less where the server has shortened it — without reaching a worker — waiting for a queue slot, or waiting in the queue — or `QUEUE_MAX_WAITING` requests were already waiting, or their bodies already filled `QUEUE_MAX_WAITING_BYTES` (`Retry-After` is preserved) |

Any other 4xx or 5xx works the same way — add a `403.html`, `451.html`, and so on for codes your PHP application returns, or for a custom `PHP_DENY_FALLBACK` status. The one exception is the rate limiter's `429`, which is produced before this handler runs and always uses its default body (see **Notes** below).

### Ready-made examples

A minimal 404 page:

```html
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <title>404 - Page Not Found</title>
  <style>
    body { font-family: system-ui, sans-serif; text-align: center; padding: 4rem 1rem; color: #333; }
    h1 { font-size: 2rem; margin-bottom: 0.5rem; }
    p { color: #666; }
  </style>
</head>
<body>
  <h1>Page Not Found</h1>
  <p>The page you requested does not exist.</p>
</body>
</html>
```

A 503 maintenance page with auto-refresh:

```html
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta http-equiv="refresh" content="30">
  <title>503 - Service Unavailable</title>
  <style>
    body { font-family: system-ui, sans-serif; text-align: center; padding: 4rem 1rem; color: #333; }
    h1 { font-size: 2rem; margin-bottom: 0.5rem; }
    p { color: #666; }
  </style>
</head>
<body>
  <h1>Service Unavailable</h1>
  <p>We are performing maintenance. This page will refresh automatically.</p>
</body>
</html>
```

## Troubleshooting

### Custom error pages are not appearing

Verify that `ERROR_PAGES_DIR` is set and that files are named correctly.

**Check:** Confirm the active directory path and that OxPHP logged "Loaded custom error page" lines at startup:

```bash
docker logs my-app 2>&1 | grep "error page"
```

**Fix:** Ensure the directory path is correct, the files are named `{status}.html`, and the container has read access to the directory.

### Startup warning about missing error pages directory

OxPHP logs a warning and continues without custom error pages if the `ERROR_PAGES_DIR` directory does not exist or cannot be read. Error responses then use plain-text bodies. Check that the volume is mounted correctly in Docker:

```bash
docker run --rm -v ./errors:/var/www/errors:ro \
  -e ERROR_PAGES_DIR=/var/www/errors \
  ghcr.io/oxphp/oxphp:0.18.0
```

### A 429 response still shows the default body

Some responses generated before the response pipeline runs — such as rate-limit rejections — are not processed by the error page handler. The `429 Too Many Requests` response from the rate limiter uses its default body regardless of whether a `429.html` file is present.

## Docker Example

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.18.0
    ports:
      - "8080:8080"
    volumes:
      - ./src:/var/www/html:ro
      - ./errors:/var/www/errors:ro
    environment:
      ERROR_PAGES_DIR: "/var/www/errors"
      ENTRY_FILE: "index.php"
```

Directory structure:

```text
project/
  src/
    public/
      index.php
  errors/
    400.html
    403.html
    404.html
    500.html
    503.html
    504.html
    529.html
```

## Best Practices

- Keep error pages self-contained with inline CSS. Do not reference external stylesheets or scripts — those secondary requests may themselves fail.
- Include a `<meta http-equiv="refresh" content="30">` tag on `503.html` so users automatically retry after maintenance completes.
- Keep error pages small. Every loaded page is held in memory for the lifetime of the server process.

## Notes

Custom error pages apply to responses that flow through the normal request pipeline. The `429 Too Many Requests` response from the rate limiter is generated before the error page handler runs and uses its default plain-text body.

## See Also

- [Routing](routing.md) -- how 404 responses are generated for unmatched paths
- [Rate Limiting](rate-limiting.md) -- rate limit behavior and 429 responses
- [Configuration Reference](../operations/configuration.md) -- complete environment variable reference
