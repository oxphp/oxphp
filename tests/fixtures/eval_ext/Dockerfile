# Test image: OxPHP dev image + an extension that evaluates PHP code from C and
# observes the calls of an internal function.
#
# Requires the dev image to be built first:
#   docker build -f docker/dev/Dockerfile -t oxphp-oxphp:latest .
#
# BASE_IMAGE lets a run point at a privately tagged dev image instead.
ARG BASE_IMAGE=oxphp-oxphp:latest
FROM ${BASE_IMAGE}

USER root

# The worker gives back the result of an observed call only where the JIT can never run.
RUN echo 'opcache.jit=disable' > "$PHP_INI_DIR/conf.d/zz-no-jit.ini"

COPY config.m4 oxphp_test_eval.c /tmp/eval_ext/
RUN apk add --no-cache --virtual .eval-build $PHPIZE_DEPS \
    && cd /tmp/eval_ext && phpize && ./configure && make -j2 install \
    && docker-php-ext-enable oxphp_test_eval \
    && apk del .eval-build && rm -rf /tmp/eval_ext \
    && php -m | grep -E '^oxphp_test_eval$'

USER www-data
