# Host-side test environment: builds the installer core and the UI natively,
# runs them against synthetic packages served over HTTP, and renders UI frames.
FROM debian:bookworm-slim
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \
      gcc make libc6-dev libcurl4-openssl-dev libzstd-dev libssl-dev \
      libfreetype-dev libjpeg-dev fonts-dejavu-core pkg-config \
      python3 python3-zstandard python3-cryptography python3-pil valgrind && \
    rm -rf /var/lib/apt/lists/*
WORKDIR /src
