# An OxPHP image plus the tools that count what it does. Never published.
ARG IMAGE
FROM ${IMAGE}
# callgrind_control is in valgrind-scripts, not in valgrind.
RUN apk add --no-cache valgrind valgrind-scripts strace curl
