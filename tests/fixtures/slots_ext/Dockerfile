# Test image: OxPHP dev image + an extension that takes every slot PHP gives extensions.
#
# Requires the dev image to be built first:
#   docker build -f docker/dev/Dockerfile -t oxphp-oxphp:latest .
#
# BASE_IMAGE lets a run point at a privately tagged dev image instead.
ARG BASE_IMAGE=oxphp-oxphp:latest
FROM ${BASE_IMAGE}

USER root

COPY config.m4 oxphp_test_slots.c /tmp/slots_ext/
RUN apk add --no-cache --virtual .slots-build $PHPIZE_DEPS \
    && cd /tmp/slots_ext && phpize && ./configure && make -j2 install \
    && docker-php-ext-enable oxphp_test_slots \
    && apk del .slots-build && rm -rf /tmp/slots_ext \
    && php -m | grep -E '^oxphp_test_slots$'

USER www-data
