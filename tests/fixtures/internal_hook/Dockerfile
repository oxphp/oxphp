# Test image: OxPHP dev image + an extension that replaces zend_execute_internal.
#
# Requires the dev image to be built first:
#   docker build -f docker/dev/Dockerfile -t oxphp-oxphp:latest .
#
# BASE_IMAGE lets a run point at a privately tagged dev image instead.
ARG BASE_IMAGE=oxphp-oxphp:latest
FROM ${BASE_IMAGE}

USER root

COPY config.m4 oxphp_test_internal_hook.c /tmp/internal_hook/
RUN apk add --no-cache --virtual .hook-build $PHPIZE_DEPS \
    && cd /tmp/internal_hook && phpize && ./configure && make -j2 install \
    && docker-php-ext-enable oxphp_test_internal_hook \
    && apk del .hook-build && rm -rf /tmp/internal_hook \
    && php -m | grep -E '^oxphp_test_internal_hook$'

USER www-data
