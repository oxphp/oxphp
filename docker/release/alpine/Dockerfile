# ══════════════════════════════════════════════════════════════
# Build arguments
# ══════════════════════════════════════════════════════════════
ARG PHP_VERSION=8.4
ARG ALPINE_VERSION=3.24
ARG BASE_IMAGE=php:${PHP_VERSION}-zts-alpine${ALPINE_VERSION}

# Toggles -DOXPHP_WITH_PROFILER=1 in both C build stages. Production
# feature set includes plugin-profiler, so the default is 1. Kept as an
# ARG for local smoke-tests of a profiler-less binary (paired with a
# matching edit to the --features list below).
ARG OXPHP_WITH_PROFILER=1

# Version injected from CI. Tag v1.2.3 → OXPHP_VERSION=1.2.3.
# Default "0.0.0-dev" is only used for local test builds of this file
# outside of CI (useful when manually smoke-testing the prod Dockerfile).
ARG OXPHP_VERSION="0.0.0-dev"

# ══════════════════════════════════════════════════════════════
# Stage 1: Build bridge library
# ══════════════════════════════════════════════════════════════
FROM ${BASE_IMAGE} AS bridge-builder

ARG OXPHP_WITH_PROFILER

RUN apk add --no-cache gcc musl-dev make

WORKDIR /build
COPY ext/bridge/ ./

RUN export EXTRA_CFLAGS="$([ "${OXPHP_WITH_PROFILER}" = "1" ] && echo '-DOXPHP_WITH_PROFILER=1')" && \
    make && make install

# ══════════════════════════════════════════════════════════════
# Stage 2: Build PHP extension (oxphp_sapi.so)
# ══════════════════════════════════════════════════════════════
FROM ${BASE_IMAGE} AS ext-builder

ARG OXPHP_WITH_PROFILER

RUN apk add --no-cache gcc musl-dev make autoconf

# mysqli's struct headers, which the extension's mirror of those structs is
# checked against at build time. mysqli installs them only when it is built,
# and the base image does not build it.
RUN docker-php-source extract && \
    mkdir -p /usr/local/include/php/ext/mysqli && \
    cp /usr/src/php/ext/mysqli/php_mysqli_structs.h /usr/src/php/ext/mysqli/mysqli_mysqlnd.h \
        /usr/local/include/php/ext/mysqli/ && \
    docker-php-source delete

COPY --from=bridge-builder /usr/local/lib/liboxphp_bridge.so /usr/local/lib/
COPY --from=bridge-builder /usr/local/include/oxphp_bridge.h /usr/local/include/

WORKDIR /build/ext
COPY ext/config.m4 ext/php_oxphp_sapi.h ext/oxphp_sapi.c ext/oxphp_fiber.h ext/oxphp_fiber.c ./
COPY ext/bridge/oxphp_bridge.h ./bridge/

# The extension reports this version, the same one the binary is built with.
ARG OXPHP_VERSION

RUN phpize && \
    CPPFLAGS="$([ "${OXPHP_WITH_PROFILER}" = "1" ] && echo '-DOXPHP_WITH_PROFILER=1')" \
        ./configure --enable-oxphp-sapi OXPHP_VERSION="${OXPHP_VERSION}" && \
    make && \
    make install

# ══════════════════════════════════════════════════════════════
# Stage 3: Build Rust binary with the fixed production feature set.
# Production builds always include plugin-apm, plugin-async,
# plugin-profiler, and plugin-shared — this is the distinguishing
# trait of Dockerfile.alpine-release vs Dockerfile. To change the
# production feature set, edit this file directly (and the matching
# OXPHP_WITH_PROFILER build-arg if the profiler is involved).
# ══════════════════════════════════════════════════════════════
FROM ${BASE_IMAGE} AS builder

RUN apk add --no-cache \
    rust \
    cargo \
    gcc \
    musl-dev \
    pkgconfig \
    readline-dev \
    ncurses-dev \
    curl-dev \
    oniguruma-dev \
    sqlite-dev \
    argon2-dev \
    libxml2-dev \
    zlib-dev \
    openssl-dev \
    gnu-libiconv-dev

COPY --from=bridge-builder /usr/local/lib/liboxphp_bridge.so /usr/local/lib/
COPY --from=bridge-builder /usr/local/include/oxphp_bridge.h /usr/local/include/

WORKDIR /build

COPY Cargo.toml Cargo.lock ./
COPY .cargo ./.cargo
COPY build.rs ./

# Cache dependency compilation with production feature set baked in.
RUN mkdir src && \
    echo "fn main() {}" > src/main.rs && \
    touch src/lib.rs && \
    cargo build --release --features plugin-apm,plugin-async,plugin-profiler,plugin-shared && \
    rm -rf src target/release/oxphp target/release/deps/oxphp-* target/release/.fingerprint/oxphp-*

COPY src ./src

# Declared after the dependency build: an ARG in scope is part of the cache
# key of every RUN below it, so each new version would recompile the deps.
ARG OXPHP_VERSION

# Patch Cargo.toml version from the build arg (always applied in prod builds)
RUN sed -i "s/^version = \".*\"/version = \"${OXPHP_VERSION}\"/" Cargo.toml

# Production build — hardcoded feature set, no ARG override.
RUN cargo build --release --features plugin-apm,plugin-async,plugin-profiler,plugin-shared

# ══════════════════════════════════════════════════════════════
# Stage 4: Runtime — minimal production image.
# Ships only the welcome page so users can verify the server boots.
# Users are expected to mount their own webroot and PHP config.
# libgcc must be added explicitly: the Rust-compiled oxphp binary
# dynamically links libgcc_s.so.1, which the PHP base image does not
# ship (it's a gcc runtime dep, not a PHP dep).
# ca-certificates: OxPHP's OTLP exporter verifies the collector's TLS
# certificate against the system trust store, so an https:// endpoint needs a
# CA bundle. The php:*-alpine base already ships it, but pinning it here keeps
# the dependency explicit and survives other bases (e.g. distroless).
# ══════════════════════════════════════════════════════════════
FROM ${BASE_IMAGE}

RUN apk add --no-cache libgcc ca-certificates

# From PHP 8.6 the official images ship without mbstring, which every earlier
# minor has built in and which frameworks require (Laravel's composer.json
# does). zip comes with it, so Composer can unpack dist archives without the
# unzip binary. Up to 8.5 the image stays as upstream ships it.
RUN set -eux; \
    if [ "$(php-config --vernum)" -ge 80600 ]; then \
        apk add --no-cache --virtual .ext-build $PHPIZE_DEPS oniguruma-dev libzip-dev; \
        docker-php-ext-install -j"$(nproc)" mbstring zip; \
        runDeps="$(scanelf --needed --nobanner --format '%n#p' --recursive /usr/local/lib/php/extensions \
            | tr ',' '\n' | sort -u \
            | awk 'system("[ -e /usr/local/lib/" $1 " ]") == 0 { next } { print "so:" $1 }')"; \
        apk add --no-cache --virtual .ext-run $runDeps; \
        apk del .ext-build; \
        php -m | grep -cxE 'mbstring|zip' | grep -qx 2; \
    fi

# Copy bridge library from bridge-builder
COPY --from=bridge-builder /usr/local/lib/liboxphp_bridge.so /usr/local/lib/

# Copy oxphp SAPI extension from ext-builder (merges into existing
# extensions dir provided by the PHP base image)
COPY --from=ext-builder /usr/local/lib/php/extensions/ /usr/local/lib/php/extensions/

# Enable the SAPI extension. Application settings are the user's, in their own
# conf.d/ file or php.ini; the image's php.ini holds only server-wide defaults
# that such a file overrides.
RUN echo "extension=oxphp_sapi.so" > /usr/local/etc/php/conf.d/extension.ini
COPY docker/release/php.ini /usr/local/etc/php/php.ini

# Build-time assert: bare `php` CLI must dlopen the extension successfully.
# Without this guard, a stale buildx layer cache or an upstream PHP patch
# bump that bumps ZEND_MODULE_API_NO can ship an image whose extension
# silently fails to load — `oxphp` (the Rust binary) keeps working because
# it embeds libphp directly, but `php -m` no longer reports oxphp_sapi.
# The CI smoke test catches this, but only after the image is built; this
# RUN turns a smoke-test failure into a build failure, plus prints the
# load warnings to the build log so the cause is obvious.
# `-n` skips all ini scanning (no surprise from ini-loaded extensions or
# preload paths in conf.d) and `-d extension=` loads only the extension we
# want to verify. Dlopen errors land on stderr unconditionally, so `2>&1`
# is enough to surface them.
ENV LD_LIBRARY_PATH=/usr/local/lib
RUN out=$(php -n -d extension=oxphp_sapi.so -m 2>&1) && \
    echo "$out" | grep -qx oxphp_sapi || { \
        echo "FATAL: oxphp_sapi failed to load. php -m output:"; \
        echo "$out"; \
        exit 1; \
    }

# Build-time assert: PHP reads the php.ini copied above. A base image whose PHP
# looks for php.ini in another directory would ship without the setting, and
# nothing after the build notices a setting that only saves time.
RUN v=$(php -r 'echo ini_get("opcache.enable_file_override");') && [ "$v" = 1 ] || { \
        echo "FATAL: opcache.enable_file_override is '$v', not 1. php --ini:"; \
        php --ini; \
        exit 1; \
    }

# Copy oxphp binary from builder
COPY --from=builder /build/target/release/oxphp /usr/local/bin/oxphp

# Web root (www-data already exists in the PHP base image)
RUN mkdir -p /var/www/html/public && chown -R www-data:www-data /var/www/html

# Welcome page as default index.php — nginx-style landing page so users
# can verify the server responds after first deploy. Production users
# replace this with their own webroot via bind-mount or a downstream FROM.
COPY --chown=www-data:www-data www/public/welcome.php /var/www/html/public/index.php

# Bundle license texts so the image is self-documenting and satisfies the
# attribution requirements of bundled crates (MIT, Apache-2.0, BSD, etc.).
# THIRD_PARTY_LICENSES.html is generated from Cargo.lock by cargo-about; CI
# enforces that it stays in sync.
COPY LICENSE THIRD_PARTY_LICENSES.html /usr/share/licenses/oxphp/

# LD_LIBRARY_PATH is set above before the build-time extension load assert
# so `php -m` finds liboxphp_bridge.so during that check; persist it for
# runtime too so `oxphp` and any downstream `php` invocations resolve it.

# OCI image annotations. `image.licenses` declares the image-as-distribution
# license (AGPL-3.0). `image.source` points consumers at the source tree
# (also satisfies AGPL §6's offer-of-source for the binary-only image).
LABEL org.opencontainers.image.title="OxPHP" \
      org.opencontainers.image.licenses="AGPL-3.0-only" \
      org.opencontainers.image.source="https://github.com/oxphp/oxphp" \
      org.opencontainers.image.documentation="https://github.com/oxphp/oxphp#readme"

EXPOSE 80 443

CMD ["oxphp"]
