FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    build-essential cmake ninja-build liblz4-dev libsdl2-dev lz4 python3 unzip \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /workspace
