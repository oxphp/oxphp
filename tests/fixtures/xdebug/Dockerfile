# Test image: OxPHP dev image + Xdebug, for what a worker does with another
# extension running PHP code in the engine's place.
#
# Requires the dev image to be built first:
#   docker build -f docker/dev/Dockerfile -t oxphp-oxphp:latest .
#
# BASE_IMAGE lets a run point at a privately tagged dev image instead. One on
# PHP 8.6 has no pecl to install Xdebug with.
ARG BASE_IMAGE=oxphp-oxphp:latest
FROM ${BASE_IMAGE}

USER root

RUN apk add --no-cache --virtual .xdebug-build $PHPIZE_DEPS linux-headers \
    && pecl install xdebug \
    && docker-php-ext-enable xdebug \
    && apk del .xdebug-build \
    && php -m | grep -E '^xdebug$'

USER www-data
