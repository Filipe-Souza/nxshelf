# Build environment for the HOME Menu forwarder (forwarder/build.sh): the
# devkitPro toolchain the app itself is built with, plus the two things the
# forwarder is made from. Both are fetched at a fixed commit, so the same
# sources are used every time.
FROM devkitpro/devkita64@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282

RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends python3-pil && \
    rm -rf /var/lib/apt/lists/*

# hacBrewPack 3.05 (GPL-2.0) packs the loader, the icon and the title record
# into an installable NSP. Its author's repository is gone; this is a mirror
# of it, and the commit is the author's last one.
RUN git clone -q https://github.com/rlaphoenix/hacBrewPack.git /opt/hacbrewpack && \
    cd /opt/hacbrewpack && \
    git -c advice.detachedHead=false checkout -q 745b16ecfc9ce055743067d200572204cb2aac6c && \
    cp config.mk.template config.mk && \
    make -s -j"$(nproc)" >/dev/null 2>&1 && \
    install -m 755 hacbrewpack /usr/local/bin/hacbrewpack && \
    make -s clean_full >/dev/null 2>&1

# nx-hbloader 2.4.5 (ISC), the Homebrew Menu's own loader. The forwarder is
# this loader with forwarder/nx-hbloader.patch applied.
RUN git clone -q https://github.com/switchbrew/nx-hbloader.git /opt/nx-hbloader && \
    cd /opt/nx-hbloader && \
    git -c advice.detachedHead=false checkout -q 82b95122c5ae8dc059bf23893ba7623c72c86773 && \
    rm -rf .git

WORKDIR /src
