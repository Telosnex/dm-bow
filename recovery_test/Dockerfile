# SPDX-License-Identifier: Apache-2.0
# Host recovery tests (R01). Same pins as ../Dockerfile: the base image by
# digest and Debian packages from one fixed snapshot date. Nothing is fetched
# at run time: run.sh passes --network=none.
FROM debian:13.5-slim@sha256:28de0877c2189802884ccd20f15ee41c203573bd87bb6b883f5f46362d24c5c2
ARG SNAPSHOT=20261120T000000Z
RUN set -eu; test "$(dpkg --print-architecture)" = arm64; \
    rm /etc/apt/sources.list.d/debian.sources; \
    echo "deb [check-valid-until=no] http://snapshot.debian.org/archive/debian/${SNAPSHOT}/ trixie main" >/etc/apt/sources.list; \
    apt-get -qq -o Acquire::Retries=3 update; \
    apt-get -qq -o Acquire::Retries=3 install -y --no-install-recommends g++ libc6-dev >/dev/null; \
    dpkg-query -W -f '${Package} ${Version} ${Architecture}\n' | LC_ALL=C sort > /packages.txt; \
    rm -rf /var/lib/apt/lists/*
