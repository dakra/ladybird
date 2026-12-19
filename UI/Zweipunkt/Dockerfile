# The system that builds zweipunkt for Linux. What it builds runs with the glibc of Ubuntu 24.04 or a later one.

FROM ubuntu:24.04

ENV RUSTUP_HOME=/opt/rustup CARGO_HOME=/tmp/cargo PATH=/opt/cargo/bin:$PATH CC=clang CXX=clang++

COPY rust-toolchain.toml /src/
COPY Meta/Docker/ci /src/Meta/Docker/ci
RUN /src/Meta/Docker/ci/install-build-dependencies.sh

# Meta/package-zweipunkt.py --sources fetches the source code of the libraries from Ubuntu, which has only that of the
# latest versions.
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources \
    && apt-get update \
    && apt-get upgrade -y
