---
title: Routing
description: Configure OxPHP routing with three modes — traditional file mapping, framework front-controller, and SPA fallback. Each mode mirrors the equivalent nginx try_files directive.
---

# Routing

OxPHP routes incoming HTTP requests using one of three modes, controlled by a single environment variable. Each mode mirrors a familiar nginx `try_files` configuration so you can predict exactly what happens for any URL.

## How It Works

With a document root, every request runs through a shared pipeline before the mode-specific logic kicks in ([without one](#no-document-root), none of it runs):

1. **Dot-path filter** — paths containing hidden segments (`.git`, `.env`) are blocked, with an exception for `/.well-known/*` ([RFC 8615](https://www.rfc-editor.org/rfc/rfc8615))
2. **Route cache lookup** — recently resolved URIs are returned from an LRU cache (10 000 entries). If a file looked for on the way to a route did not exist, that route is reused for 3 seconds and then looked up again, so a file created after the first request for it is found without a restart. A route to a static file that turns out to be gone when it is opened is dropped, and the request is routed again as if the file had never been there. For the next 10 seconds routes chosen over that file are reused for 200 ms instead of 3 seconds, so a file that a deploy deletes and writes again is served almost at once
3. **Percent-decoding + sanitization** — encoded sequences like `%2e%2e` are decoded and traversal segments (`..`, `.`, empty) are stripped
4. **Path deny rules** — with a [`.oxphpdeny`](../security/oxphpdeny.md) file holding at least one deny or `>` rule, the sanitized path is matched before any disk access: a deny rule answers with `PHP_DENY_FALLBACK`, a `>` rule sends the request to the entry script, and a path past the file's depth and length limits gets 404
5. **Well-known PHP block** — defense-in-depth: `.php` scripts inside `/.well-known/` never execute
6. **URI classification** — the sanitized path is classified once into `NoExtension`, `Php`, or `OtherExtension`
7. **Mode dispatch** — each mode handles the three URI kinds with its own rules
8. **Symlink validation** — every resolved filesystem path must canonicalize inside the document root, and a static file or PHP script is checked again, on the file actually opened, when it is read or executed

A `CONNECT` request never reaches this pipeline: it asks for a tunnel, which OxPHP does not open. It is refused before routing with `501 Not Implemented`, and an HTTP/1.1 connection closes after that answer. A malformed one gets `400 Bad Request` instead (see [Error Pages](error-pages.md#status-codes-worth-providing)), after which an HTTP/1.1 connection closes as well; an HTTP/2 one with a non-zero `content-length` never reaches OxPHP: the connection it arrived on is closed, along with every other request in flight on it.

Neither does a request target in none of the forms HTTP gives it: a target with neither a leading `/` nor a `scheme://` in front, as in `GET index.php`, an HTTP/2 `:path` without a leading `/`, an HTTP/2 request with neither a `:path` nor an `:authority`, or `*` with a method other than `OPTIONS` is refused before routing with `400 Bad Request` (see [Server Variables](../php/server-variables.md#standard-variables)). An HTTP/2 request with an `:authority` and no `:path` never reaches OxPHP: the HTTP/2 layer resets its stream. An absolute-form target with an empty path, as in `GET http://example.com?page=2`, is routed as `/`.

The classification step is the key efficiency: the disk check for static assets (`/style.css`, `/logo.png`) is performed **once** in the shared layer for `OtherExtension` URIs, so all three modes pay the same cost.

## Configuration

| Variable | Default | Description |
|----------|---------|-------------|
| `DOCUMENT_ROOT` | `/var/www/html/public` | Root directory for serving files and PHP scripts. `false` (or `off`, `0`, `no`) switches it off, and every request goes to `ENTRY_FILE` — see [No Document Root](#no-document-root) |
| `ENTRY_FILE` | *(unset)* | Single canonical entry script. Unset, or a file name without an extension = Traditional. `*.php` = Framework. Any other extension = SPA. With `WORKER_MODE_ENABLED=true` = Worker. Accepts an absolute path or one relative to `DOCUMENT_ROOT` (`..` allowed; absolute only with `DOCUMENT_ROOT` switched off); the resolved path must exist |
| `WORKER_MODE_ENABLED` | `false` | Enable persistent worker mode. Requires `ENTRY_FILE` to point at a `.php` script |

## Traditional Mode

Active when `ENTRY_FILE` is **not set** (or empty) and `WORKER_MODE_ENABLED=false`. Equivalent nginx config:

```nginx
location / {
    try_files $uri $uri/ /index.php /index.html =404;
}
location ~ \.php$ {
    try_files $uri =404;          # PATH_INFO splitting enabled
}
```

**Resolution order:**

1. **`$uri`** — exact file on disk → serve (or execute if `.php`)
2. **`$uri/`** — directory → look for `index.php`, then `index.html` inside it
3. **PATH_INFO split** — when the URI contains `.php/`, the script prefix is matched on disk and the remainder becomes `PATH_INFO` (e.g. `/api.php/users/42` → script `api.php`, `PATH_INFO=/users/42`)
4. **`/index.php`** — root front-controller fallback
5. **`/index.html`** — root static index fallback
6. **404**

**Examples:**

| Request | Result |
|---|---|
| `/about.php` | Execute `about.php` |
| `/style.css` | Serve `style.css` |
| `/blog/` (with `blog/index.php`) | Execute `blog/index.php` |
| `/api.php/users/42` | Execute `api.php` with `PATH_INFO=/users/42` |
| `/missing.txt` | Falls back to `/index.php` |
| `/some/route` | Falls back to `/index.php` |

PATH_INFO splitting is **always on** in Traditional mode. There is no env switch — the previous `SPLIT_PATH_INFO_ENABLED` flag has been removed.

## Framework Mode

Active when `ENTRY_FILE=index.php` (or any value ending in `.php`) and `WORKER_MODE_ENABLED=false`. Equivalent nginx config:

```nginx
location ~ \.(?!php$)[a-zA-Z0-9]+$ {
    try_files $uri /index.php;    # static assets: fall back to front controller
}
location / {
    rewrite ^ /index.php last;    # everything else → front controller
}
location = /index.php {
    fastcgi_split_path_info ^(.+\.php)(/.*)$;
    fastcgi_param PATH_INFO $fastcgi_path_info;
    fastcgi_pass ...;
}
```

**Resolution rules:**

| URI kind | Behavior |
|---|---|
| `.css`, `.png`, `.js`, … (any non-php extension) | Serve the file if it exists, otherwise rewrite to `/index.php` |
| `.php` (any path) | Rewrite to `/index.php` |
| no extension (`/api/users`, `/`) | Rewrite to `/index.php` |

`PATH_INFO` is set only when the request explicitly names the entry file with a trailing segment (`/index.php/extra`); for application routes the original path is read from `REQUEST_URI`.

**Examples:**

| Request | Result | `$_SERVER['PATH_INFO']` |
|---|---|---|
| `/style.css` (exists) | Serve `style.css` | — |
| `/style.css` (missing) | Execute `index.php` | *(absent)* |
| `/api/users` | Execute `index.php` | *(absent)* |
| `/about.php` | Execute `index.php` | *(absent)* |
| `/index.php/news/local` | Execute `index.php` | `/news/local` |
| `/index.php` (direct) | Execute `index.php` | *(absent)* |
| `/` | Execute `index.php` | *(absent)* |

For application routes the original path is exposed via `REQUEST_URI`, so your router reads `$_SERVER['REQUEST_URI']` to dispatch. Direct access to `/index.php` is no longer blocked — the rewrite is idempotent, so hitting it directly produces the same result as hitting `/`.

A missing static asset falls back to the front controller rather than returning a fast 404 — the same `try_files $uri /index.php` behavior Laravel and Symfony ship by default, so your application renders its own 404 for missing assets. The trade-off is that every request to a non-existent asset now runs PHP; if the front controller still has nothing to serve (`/index.php` itself absent), the request returns a hard 404.

## SPA Mode

Active when `ENTRY_FILE=index.html` (or any non-`.php` value) and `WORKER_MODE_ENABLED=false`. Equivalent nginx config:

```nginx
location ~ \.php$ {
    try_files $uri =404;          # PHP: file must exist, no fallback
}
location ~ \. {
    try_files $uri =404;          # other extensions: hard 404 if missing
}
location / {
    try_files /index.html =404;   # no-extension paths: straight to index.html
}
```

**Resolution rules:**

| URI kind | Behavior |
|---|---|
| `.php` | Execute the file if it exists, otherwise **hard 404** |
| `.css`, `.png`, … (any other extension) | Serve the file if it exists, otherwise **hard 404** |
| no extension (`/dashboard`, `/api/users`, `/`) | Serve `/index.html` directly — **no disk probe of `$uri`** |

**Examples:**

| Request | Result |
|---|---|
| `/style.css` (exists) | Serve `style.css` |
| `/style.css` (missing) | **404** |
| `/dashboard` | Serve `/index.html` |
| `/users/42/edit` | Serve `/index.html` |
| `/api.php` (exists) | Execute `api.php` |
| `/api.php` (missing) | **404** |
| `/index.html` (direct) | Serve `index.html` |

Two semantics worth highlighting:

- **No-extension paths skip the disk** — the SPA mode never asks "does `/dashboard` exist on disk?" It always returns the index. This is correct for client-side routers and avoids unnecessary `stat()` calls.
- **Missing static files are hard 404, not fallthrough** — a missing `/style.css` does not silently serve `index.html`. This catches broken asset references early instead of returning HTML where JS expected CSS.

Because SPA mode executes existing `.php` files directly, [`PHP_DENY_PATHS`](../security/php-deny.md) applies — use it to block execution inside writable directories such as `/uploads`.

## Worker Mode

Worker mode activates when `WORKER_MODE_ENABLED=true` and `ENTRY_FILE` points at a `.php` script. The router serves static assets from disk and dispatches every other request to the worker `ENTRY_FILE` — the worker is the single front controller.

| URI kind | Behavior |
|---|---|
| Static assets (`.css`, `.png`, … — any non-`.php` extension) | Served directly from disk if present; a missing asset falls through to the worker `ENTRY_FILE` (not a hard 404) |
| Anything else (`.php` URIs, extensionless paths, `/`) | Dispatched to the worker `ENTRY_FILE` |

Arbitrary `.php` files in the document root are **never executed directly** in worker mode — a request to `/about.php` reaches the worker callback like any other route, even if `about.php` exists on disk. There is no directory-index lookup and no root `index.php` fallback either; the worker sees those requests itself.

The exceptions are server-level defenses that run before mode dispatch, and none of them reaches the worker — unless `DOCUMENT_ROOT` is [switched off](#no-document-root), which skips them all: dot-segment paths (`/.git/config`, `/.env`, bare `/.well-known`) are rejected by [dot-path blocking](../security/dot-path-blocking.md), and `.php` URIs under `/.well-known/` are refused as defense-in-depth, both with 404. With a [`.oxphpdeny`](../security/oxphpdeny.md) file holding at least one deny or `>` rule, a path a deny rule matches gets the `PHP_DENY_FALLBACK` status, and a path past the file's depth and length limits gets 404.

Startup-time validation rejects three combinations:

- `WORKER_MODE_ENABLED=true` with no `ENTRY_FILE` → `WORKER_MODE_ENABLED=true requires ENTRY_FILE to be set`.
- `WORKER_MODE_ENABLED=true` with a non-`.php` `ENTRY_FILE` → `WORKER_MODE_ENABLED=true requires a .php ENTRY_FILE`.
- A `.oxphpdeny` deny rule with a script `PHP_DENY_FALLBACK` → `PHP_DENY_FALLBACK is a script, but in worker mode every request runs the worker entry`. A worker thread runs nothing but the entry, so it cannot run a fallback script in a denied request's place; use a status code.

See [Worker Mode](worker-mode.md) for full configuration details.

## No Document Root

A service with no static files — an API, a microservice — has no use for a document root. Set `DOCUMENT_ROOT` to `false` (or `off`, `0`, `no`, in any case), and every request goes to `ENTRY_FILE`, which must then be an absolute path:

| `ENTRY_FILE` | `WORKER_MODE_ENABLED` | Every request |
|---|---|---|
| `*.php` | `false` | Runs the script, once per request |
| `*.php` | `true` | Goes to the worker |
| Any other file, with or without an extension | `false` | Gets that file, served as a [static file](static-files.md) with the MIME type of its extension (`application/octet-stream` without one) |

With nothing on disk to serve but the entry, the router does not look at the path. None of the pipeline steps above runs — no dot-path filter, no decoding, no `.oxphpdeny` (the file is not read), no `.well-known` block — so `/.env`, `/.git/config` and `/%FF` all reach the application, which reads the path from `$_SERVER['REQUEST_URI']`. `PATH_INFO` is never set. `PHP_DENY_PATHS`, `PHP_DENY_FALLBACK`, `SYMLINK_ALLOW_PATHS` and a `.oxphpdeny` left in the entry file's directory have no files to guard; each one present is named in a startup warning and ignored.

What runs before routing still runs: a `CONNECT` request and a malformed `Host` or request target are refused as in every mode, and the connection, request-size and rate limits apply.

`$_SERVER['DOCUMENT_ROOT']` is the entry file's directory, and `SCRIPT_NAME` and `PHP_SELF` are its name: `/app.php` for `ENTRY_FILE=/srv/app/app.php`.

`ENTRY_FILE` is resolved once, at startup, with any symlink in it followed, so `$_SERVER['DOCUMENT_ROOT']`, `SCRIPT_NAME` and `PHP_SELF` describe the file the link points to: `ENTRY_FILE=/srv/app/current.php` linked to `/srv/app/releases/v1/index.php` gives `/srv/app/releases/v1` and `/index.php`. A link re-pointed later — a Kubernetes ConfigMap update, a release switch — takes effect only after a restart, and nothing in the log says one is needed. Until then a `.php` entry run per request keeps running the old target and fails once it is removed; workers already running keep the code they loaded, and only a worker started after the removal fails; a non-`.php` entry is served from the in-memory cache, without a check on disk, while `STATIC_REVALIDATE` is off (the default).

The server refuses to start when `ENTRY_FILE` is unset, relative, or not a regular file. An empty `DOCUMENT_ROOT=` does not switch the root off: it means the default `/var/www/html/public`.

```yaml
services:
  api:
    image: ghcr.io/oxphp/oxphp:0.17.0
    ports:
      - "8080:80"
    volumes:
      - ./src:/srv/app
    environment:
      - DOCUMENT_ROOT=false
      - WORKER_MODE_ENABLED=true
      - ENTRY_FILE=/srv/app/worker.php
```

## PATH_INFO Behavior

`$_SERVER['PATH_INFO']` is populated differently depending on mode:

| Mode | When set | Value |
|---|---|---|
| Traditional | Only when the URI contains `.php/` (PATH_INFO split) | Tail after the script segment, e.g. `/users/42` |
| Framework | Only for an explicit `/index.php/extra` request | Tail after the entry file, e.g. `/news` |
| SPA | Never | (PHP is only invoked for exact `.php` files; no PATH_INFO) |

`PATH_INFO` follows CGI semantics: it is present only when `SCRIPT_NAME` (the executed script) is a literal prefix of the request path. A front-controller rewrite that the URL does not name — an application route, a directory index, a static-miss fallback — carries no `PATH_INFO`; read `REQUEST_URI` instead. In Traditional mode the previous `SPLIT_PATH_INFO_ENABLED` env variable has been removed.

## Path Security

OxPHP applies multiple layers of protection to prevent directory traversal, hidden file disclosure, and symlink escape attacks. They guard the files under a document root: with `DOCUMENT_ROOT` [switched off](#no-document-root), none of them runs and every path reaches `ENTRY_FILE`.

- **Percent-decoding** runs before sanitization, so encoded traversal attempts like `/%2e%2e/etc/passwd` are caught
- **Segment filtering** removes `..`, `.`, and empty segments from the resolved path
- **Symlink validation** canonicalizes every resolved path and verifies it remains within the document root. Symlinks that point outside the served directory are blocked, including ones repointed after the path was first served: static files and PHP scripts are checked again on the file actually opened (see [Symlink Allow Paths](../security/symlink-allow-paths.md))
- **Dot-path blocking** blocks any path segment starting with `.` (e.g. `/.git/config`, `/.env`), with an exception for `/.well-known/*` per RFC 8615
- **Well-known PHP block** — even with the dot-path exception, `.php` scripts under `/.well-known/` are never executed (defense-in-depth)
- **PHP execution deny-list** — in the direct-mapping modes (Traditional and SPA), `PHP_DENY_PATHS` blocks `.php` execution at configured glob patterns (e.g. `/uploads/**`, or a single file like `/admin/legacy.php`) before any disk I/O. See [PHP Execution Deny-List](../security/php-deny.md)
- **Path deny rules** — a [`.oxphpdeny`](../security/oxphpdeny.md) file at the top of `DOCUMENT_ROOT` lists, in gitignore syntax, paths that are never served — static files and scripts alike — or, with a `>` prefix, are handed to the entry script. It applies in every routing mode that has a document root, right after the path is decoded and normalized and before any disk access

> **Note:** If the document root directory does not exist at startup, the server exits with a fatal error. Symlink escape protection requires a valid, resolvable document root path.

## Troubleshooting

### All requests return 404 in Traditional mode

Check that `index.php` or `index.html` exists at the document root. The Traditional mode's `try_files` chain only falls back to these — if both are missing and no file matches the URL, you get 404.

```bash
docker exec <container> ls /var/www/html/public
```

### Missing static asset returns 404 instead of the SPA shell

This is intentional in SPA mode: a missing `/style.css` is a hard 404, not a silent fallback to `index.html`, which catches broken asset references early. In Framework and Traditional modes a missing static file falls back to the front controller (`/index.php`), so your application router renders the 404. Use SPA mode if you want hard 404s on missing assets.

### Direct `/index.php` no longer returns 404

In Framework mode, direct access to the front controller is now allowed (the rewrite to `/index.php` is idempotent). If you previously relied on the 404 to detect direct hits, switch to checking `REQUEST_URI` from inside the controller.

### `PATH_INFO` is empty in Framework mode

This is expected for application routes. Framework mode follows CGI semantics: `PATH_INFO` is set only when the request explicitly names the entry file with a trailing segment (`/index.php/news` → `/news`). For a normal app route like `/users/42`, the front controller is reached by an internal rewrite it does not name, so `PATH_INFO` is absent — read the path from `$_SERVER['REQUEST_URI']`. (If `ENTRY_FILE` does not end in `.php`, OxPHP is not in Framework mode: another extension picks SPA mode, which never populates `PATH_INFO`, and a file name without one picks Traditional.)

### Symlink inside document root returns 404

Symlinks that point outside the document root are blocked by design. Move the target content inside the document root, or mount it as a directory at the correct path.

### The whole server stalls when a network document root stops answering

A path missing from the server's caches is looked up on disk before it is routed: in Traditional mode any path, in SPA mode one with a file extension, `.php` included, and in Framework and Worker modes one with an extension other than `.php`. If some file was not found, the lookup is repeated for that path once its 3 seconds in the route cache are over. The lookup runs on one of the `TOKIO_WORKERS` threads, because on a local disk it takes a few microseconds and handing it to another thread costs several times more. With `DOCUMENT_ROOT` on NFS, sshfs or another network file system, a mount that stops answering holds that thread until it answers. Once every such thread is held, no request is served, and neither are the [internal server](internal-server.md)'s health endpoints. A mount that is only slow costs throughput the same way: with one runtime thread and 5 ms per lookup, the whole server makes at most about 200 lookups per second, and the health endpoints wait in the same queue.

Copy the application onto a local disk or into the image. If only uploads or generated files live on the network mount, serve them from another server or from object storage.

## Docker Example

```yaml
services:
  app:
    image: ghcr.io/oxphp/oxphp:0.17.0
    ports:
      - "8080:80"
    volumes:
      - ./src:/var/www/html
    environment:
      - DOCUMENT_ROOT=/var/www/html/public
      - ENTRY_FILE=index.php
```

## See Also

- [Static Files](static-files.md) — MIME detection, caching, and streaming for served files
- [Worker Mode](worker-mode.md) — persistent PHP workers and worker mode routing
- [Configuration Reference](../operations/configuration.md) — full list of environment variables
