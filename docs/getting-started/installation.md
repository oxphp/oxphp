---
title: Installation
description: Install OxPHP via Docker image or build from source. Covers prerequisites, verification, and platform notes.
---

# Installation

OxPHP is distributed as a Docker image — the fastest and recommended way to start serving PHP applications. The image bundles the server binary, PHP 8.4, 8.5 or 8.6 ZTS, the OxPHP extension, and all runtime dependencies on Alpine Linux. The default `:0.18.0` and `:latest` tags ship PHP 8.5; pull PHP 8.4 with the `:0.18.0-php8.4`, `:php8.4`, or any `*-php8.4*` tag variant, and, from 0.16.0 on, PHP 8.6 with `:php8.6` or any `*-php8.6*` tag variant. The latest release's tags that name no Alpine version (`:latest`, `:0.18.0`, `:php8.4`, `:0.18-php8.5`) are built on Alpine 3.24. Releases up to 0.17.0 were also published on Alpine 3.23; their `-alpine3.23` tags stay available but are no longer rebuilt, as the official PHP images have left Alpine 3.23, so they stay on PHP 8.4.28, 8.5.13 and 8.6.0 without the security fixes made since.

## Docker (Recommended)

Pull the official image from the GitHub Container Registry:

```bash
docker pull ghcr.io/oxphp/oxphp:0.18.0
```

The image includes:

- **OxPHP server binary** — the async HTTP server
- **PHP ZTS runtime** — 8.4, 8.5 or 8.6, depending on the tag pulled; thread-safe PHP for multi-worker execution. The official PHP 8.6 images ship without `mbstring`; the `*-php8.6*` tags add it back, together with `zip`
- **OxPHP PHP extension** (`oxphp_sapi.so`) — provides `oxphp_request_id()`, `oxphp_server_info()`, `oxphp_worker()`, and other built-in functions
- **Bridge library** (`liboxphp_bridge.so`) — connects the Rust server to the PHP runtime
- **Alpine Linux** base — minimal runtime footprint (releases are also published on Debian, see [Debian (glibc) Image](#debian-glibc-image))
- **No `USER` directive** — the image **starts** as **root** (matching `nginx:alpine` / `php-fpm:alpine` / `frankenphp:alpine`) so it can bind privileged ports, but `oxphp serve`/`run` then drop to **`www-data`** by default before serving, so traffic is not handled as root out of the box (unless the kernel refuses the drop, as with `cap_drop: ALL`; see [When the drop is refused](docker.md#when-the-drop-is-refused)). The `www-data` user (UID 82, GID 82; 33 in the Debian image) is pre-created and `/var/www/html` is chowned to it at build time. Pin the runtime identity explicitly at the orchestrator level for a specific uid or extra defense-in-depth:
  - `docker run --user www-data ghcr.io/oxphp/oxphp:0.18.0`
  - Compose: `services.app.user: www-data`
  - Kubernetes: `securityContext.runAsUser: 82`

### Debian (glibc) Image

From 0.13.0 on, every release is also published as the same server built on Debian trixie instead of Alpine, for `linux/amd64` and `linux/arm64`. The tags are the release's Alpine tags with `-trixie` added at the end (in place of `-alpine<X.Y>` where a tag has it), and `:trixie` stands in for `:latest`: `ghcr.io/oxphp/oxphp:trixie` and `:0.18.0-trixie` (PHP 8.5), `:php8.4-trixie`, `:php8.5-trixie`, `:php8.6-trixie` (from 0.16.0 on), `:0.18-php8.5-trixie`, `:0.18.0-php8.5-trixie`, and `:0.18.0-php8.5.<patch>-trixie` pinned to a PHP patch release. They are signed with cosign like the Alpine tags, and the weekly job that rebuilds recent releases on the current PHP patch release rebuilds them too. Releases before 0.13.0 are Alpine only.

The nightly pipeline publishes the Debian build as well: `:nightly-trixie` (PHP 8.4), `:php8.4-nightly-trixie`, `:php8.5-nightly-trixie` and `:php8.6-nightly-trixie`. Nightly tags are built from `main` on nights when it has moved since the last fully successful run, and carry no stability promise. A night on which the Debian build fails leaves `:nightly-trixie` and `:php<minor>-nightly-trixie` at the last build that succeeded, so they can trail `:nightly`.

The Debian image spends less CPU per request. One reason is thread-local storage: thread-safe PHP reaches the engine's per-thread state through a thread-local pointer. Built against musl, PHP leaves that pointer on the global-dynamic TLS model, so code in `libphp.so` reaches it through a call into the TLS runtime; against glibc it uses initial-exec, a load relative to the thread pointer.

On Alpine the server's own allocator, mimalloc, serves PHP's extensions and C libraries such as libpq as well, so an allocator preloaded into the container with `LD_PRELOAD` has no effect on the server, and code using the FFI extension has to take `free()` from `FFI::cdef()` without a library name: a handle opened on `libc.so.6` has musl's own `free()`, which crashes on memory that mimalloc allocated. The server also runs with transparent huge pages off, since mimalloc would hold several times the memory with them on, and programs started from PHP inherit that setting. `MIMALLOC_ALLOW_THP=1` in the server's environment turns them back on, for example for PHP's own `USE_ZEND_ALLOC_HUGE_PAGES=1`.

CPU time of the OxPHP container per response, Debian image against Alpine image: same OxPHP revision and PHP 8.5 patch, a Yii3 application at a fixed request rate, both containers running at the same time on separate CPUs of a 16-vCPU cloud VM (AMD EPYC 9575F), median of twenty paired runs. Postgres' own CPU is not included.

| | Yii3 page | Page reading Postgres |
|---|---|---|
| x86-64, classic mode | −12% | −11% |
| x86-64, worker mode | −9% | −8% |

What changes for a Dockerfile built on it:

- Packages come from `apt-get update && apt-get install -y --no-install-recommends`, not `apk`, and under Debian names: for example `libicu-dev` and `libpq-dev` to build `intl` and `pdo_pgsql`, `libicu76` and `libpq5` at runtime.
- Build extensions in a `php:<minor>-zts-trixie` stage (`php:8.6-trixie` for 8.6): a `.so` built against musl in a `-zts-alpine` stage is not compatible with this image, nor the reverse.
- `www-data` is UID/GID 33, not 82: `securityContext.runAsUser: 33`, and anything chowned by number has to use 33.
- There is no `wget`; `curl` is there. A health check written for the Alpine image as `wget --spider http://localhost:9090/health` becomes `curl -fsS -o /dev/null http://localhost:9090/health`.
- The image is larger: the PHP base is about 170–180 MiB compressed, against about 45–50 MiB for Alpine.

### Image Structure

File layout of the runtime image:

```
/usr/local/
├── bin/
│   └── oxphp                                        # server binary
├── lib/
│   ├── libphp.so                                    # PHP ZTS runtime (8.4, 8.5 or 8.6, matches the image tag)
│   ├── liboxphp_bridge.so                           # C bridge library
│   └── php/extensions/no-debug-zts-<ABI>/
│       ├── oxphp_sapi.so                            # OxPHP PHP extension
│       └── sodium.so, ...                           # from the PHP base image; the set depends on the tag
└── etc/php/
    ├── php.ini                                      # opcache.enable_file_override=1
    └── conf.d/
        ├── docker-php-ext-*.ini                     # from the PHP base image; the set depends on the tag
        └── extension.ini                            # extension=oxphp_sapi.so
```

> **The `<ABI>` value depends on the PHP minor.** PHP 8.4 uses `20240924`, PHP 8.5 uses a different date stamp. The examples below pin `20240924` because their `FROM` line targets `php:8.4-zts-alpine3.24` — switch the FROM and you must switch the date too. To derive it portably inside the build:
>
> ```bash
> php -r 'echo ini_get("extension_dir");'
> # /usr/local/lib/php/extensions/no-debug-zts-20240924
> ```
>
> Use `$(php -r 'echo ini_get("extension_dir");')` in shell commands to avoid hardcoding.

The image's `php.ini` holds one setting, [`opcache.enable_file_override=1`](../php/opcache.md#file-checks-answered-from-the-cache), and no application settings; the upstream `php.ini-development` and `php.ini-production` samples beside it are not loaded. Supply your settings as a `.ini` file under `conf.d`, mounted or copied in; see the [Docker Guide](docker.md). PHP reads `conf.d` after `php.ini`, so a file there overrides the image's setting too, and a `php.ini` of your own put in its place replaces it. PHP parses every `.ini` file in that directory in alphabetical order and skips any other name without a word, so what you call the file decides both whether it is read at all and where it lands relative to the image's own. For an ordinary setting the last value read is the one that applies, so a file that overrides one has to sort after the file that sets it; `extension=` and `zend_extension=` are collected from every file instead and all loaded, so a later `extension=` never replaces an earlier one.

The three OxPHP components and their purpose, with the sizes measured in the `0.11.0` image — they differ between `linux/amd64` and `linux/arm64` and move from release to release:

| Component | Size | Purpose |
|-----------|------|---------|
| `oxphp` | ~12–15 MB | HTTP server, routing, plugins, metrics |
| `liboxphp_bridge.so` | ~150–170 KB | Shared bridge library that links the server to the PHP runtime |
| `oxphp_sapi.so` | ~700 KB | PHP functions (`oxphp_request_id()`, `OxPHP\Http\Request`, etc.) |

Dependency chain:

```
oxphp ──► libphp.so ──► libxml2, libcurl, libsqlite3, libonig, ...
  │
  └──► liboxphp_bridge.so ◄── oxphp_sapi.so
```

The `oxphp` binary links to `libphp.so` and `liboxphp_bridge.so`. The PHP extension `oxphp_sapi.so` also links to the bridge library so that per-request state is available to your PHP code.

### Minimal Dockerfile

The base image `php:8.4-zts-alpine3.24` (or `php:8.5-zts-alpine3.24`) already contains `libphp.so` and all its dependencies. Match the PHP minor in your `FROM` to the OxPHP tag you copy from, and the C library too: artifacts from a `-trixie` tag go onto `php:<minor>-zts-trixie`, not onto an Alpine base, and artifacts from a tag of the latest release that names no Alpine version, such as `:0.18.0-php8.4`, go onto Alpine 3.24, the ones from an `-alpine3.23` tag (0.17.0 and earlier) onto `php:<minor>-zts-alpine3.23`. For PHP 8.6 drop `-zts` from these names: every official 8.6 image is ZTS (`php:8.6-alpine3.24`, `php:8.6-trixie`). You only need to copy the three OxPHP artifacts:

```dockerfile
FROM php:8.4-zts-alpine3.24

# The oxphp binary links libgcc_s.so.1, which the PHP base image does not ship
RUN apk add --no-cache libgcc

COPY --from=ghcr.io/oxphp/oxphp:0.18.0-php8.4 /usr/local/bin/oxphp /usr/local/bin/oxphp
COPY --from=ghcr.io/oxphp/oxphp:0.18.0-php8.4 /usr/local/lib/liboxphp_bridge.so /usr/local/lib/
COPY --from=ghcr.io/oxphp/oxphp:0.18.0-php8.4 /usr/local/lib/php/extensions/no-debug-zts-20240924/oxphp_sapi.so /usr/local/lib/php/extensions/no-debug-zts-20240924/

RUN echo "extension=oxphp_sapi.so" > /usr/local/etc/php/conf.d/oxphp.ini

COPY --chown=www-data:www-data . /var/www/html/public

EXPOSE 80 443

CMD ["oxphp"]
```

This approach is convenient for development — PHP CLI, `composer`, `docker-php-ext-install`, and `xdebug` are all available. See the [Docker Guide](docker.md) for details.

### Production Dockerfile

The official OxPHP image keeps PHP's own tooling — `php`, `docker-php-ext-install` and `phpize` — so an extension can be installed into it directly, as [Installing PHP Extensions in Production](docker.md#installing-php-extensions-in-production) shows. The `-dev` packages an extension is compiled against then stay in the final image, though. To keep them out when your application needs additional extensions (pdo_mysql, intl, etc.), build them in a separate stage and copy them into the final image:

```dockerfile
# Extension build stage
FROM php:8.4-zts-alpine3.24 AS extensions

RUN apk add --no-cache icu-dev postgresql-dev \
    && docker-php-ext-install pdo pdo_mysql pdo_pgsql intl

# Production
FROM ghcr.io/oxphp/oxphp:0.18.0-php8.4

# Runtime dependencies for extensions
USER root
RUN apk add --no-cache icu-libs libpq

# Copy compiled extensions
COPY --from=extensions /usr/local/lib/php/extensions/no-debug-zts-20240924/*.so /usr/local/lib/php/extensions/no-debug-zts-20240924/

# Enable extensions
RUN { \
        echo "extension=pdo.so"; \
        echo "extension=pdo_mysql.so"; \
        echo "extension=pdo_pgsql.so"; \
        echo "extension=intl.so"; \
    } > /usr/local/etc/php/conf.d/app-extensions.ini

USER www-data

COPY --chown=www-data:www-data . /var/www/html/public
```

If your application does not need additional extensions, this is sufficient:

```dockerfile
FROM ghcr.io/oxphp/oxphp:0.18.0

COPY --chown=www-data:www-data . /var/www/html/public
```

Build and run:

```bash
docker build -t my-app .
docker run -p 80:80 my-app
```

The server listens on port `80` by default. The document root is `/var/www/html/public` — the snippets above copy the project directly into it. For Laravel, Symfony, or other frameworks that already ship a `public/` subdirectory, use `COPY --chown=www-data:www-data . /var/www/html` instead so the framework's own `public/` lines up with the default. If your structure differs further, override the document root with the `DOCUMENT_ROOT` environment variable.

## Source Build (Without PHP)

Build OxPHP from source with the PHP feature disabled to serve static files only:

```bash
cargo build --release --no-default-features
```

The binary is at `target/release/oxphp`. It uses a stub executor that returns a placeholder response for PHP requests while serving static files normally. This mode is useful for testing the server without a PHP runtime present.

## Source Build (With PHP)

Building OxPHP with full PHP support requires the bridge library and PHP extension to be compiled and installed first.

### Prerequisites

- Rust toolchain (1.91.1 or later)
- PHP 8.4, 8.5 or 8.6 with ZTS (Zend Thread Safety) enabled
- C compiler (gcc or clang)
- `phpize` and PHP development headers

### Build Steps

```bash
# 1. Build and install the bridge library
cd ext/bridge
make && sudo make install

# 2. Build and install the PHP extension
cd ../
phpize && ./configure --enable-oxphp-sapi && make && sudo make install

# 3. Build OxPHP (default features include php)
cargo build --release
```

The binary requires the shared libraries in the library search path at runtime:

```bash
export LD_LIBRARY_PATH=/usr/local/lib
./target/release/oxphp
```

> **Note:** When deploying to Alpine Linux, build inside the same `php:{8.4,8.5}-zts-alpine` or `php:8.6-alpine` image used for the PHP runtime — match the minor of the OxPHP image you ship. Mixing glibc and musl builds causes runtime errors. The official Docker image handles this correctly.

## Verifying Installation

After starting OxPHP, structured JSON log output confirms the server is running:

```text
{"timestamp":"...","level":"INFO","fields":{"message":"OxPHP HTTP server starting","version":"...","listen_addr":"0.0.0.0:80",...}}
{"timestamp":"...","level":"INFO","fields":{"message":"Server listening","addr":"0.0.0.0:80"}}
```

Test that the server responds:

```bash
curl http://localhost/
```

If you enabled the internal server with `INTERNAL_ADDR`, verify the health endpoint:

```bash
curl http://localhost:9090/health
```

A healthy server returns `200` with JSON status. A degraded server returns `503`.

## What's Next

- [Quick Start](quick-start.md) — create a project, run OxPHP with Docker Compose, and make your first request
- [Docker Guide](docker.md) — Dockerfiles for development and production, Compose configuration, and volume mounts
- [Configuration](../operations/configuration.md) — full environment variable reference
