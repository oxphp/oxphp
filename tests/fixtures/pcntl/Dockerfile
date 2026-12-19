# Test image: OxPHP dev image + pcntl, which the PHP base images leave out and the
# dev image does not install.
#
# Requires the dev image to be built first:
#   docker build -f docker/dev/Dockerfile -t oxphp-oxphp:latest .
#
# BASE_IMAGE lets a run point at a privately tagged dev image instead.
ARG BASE_IMAGE=oxphp-oxphp:latest
FROM ${BASE_IMAGE}

USER root

RUN docker-php-ext-install pcntl && php -m | grep -E '^pcntl$'

USER www-data
