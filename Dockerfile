# SPDX-License-Identifier: GPL-3.0-or-later
# The base of Carryseed's Linux VM (vm/build-rootfs.sh builds vm/Dockerfile.vm on top): ikernel,
# fwprep and the service (docker/entrypoint.sh, started by vm/init). Contains no Apple firmware: on
# first start entrypoint.sh downloads the required IPSW members into /data.

FROM gcc:14 AS compiler
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends cmake ninja-build && rm -rf /var/lib/apt/lists/*
FROM compiler AS ikernel-builder
WORKDIR /src
COPY CMakeLists.txt ./
COPY kernel ./kernel
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
 && cmake --build /build \
 && strip /build/ikernel
# The debugger's server for lldb (tools/gdbserve).
COPY tools/gdbserve /src/tools/gdbserve
RUN g++ -std=c++20 -O2 -Wall -Wextra -static -Ikernel tools/gdbserve/gdbserve.cpp -o /build/carryseed-gdb && strip /build/carryseed-gdb

FROM golang:1.26 AS fwprep-builder
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends patch zlib1g-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src/tools/fwprep
COPY tools/fwprep/go.mod tools/fwprep/go.sum ./
RUN go mod download
COPY tools/fwprep ./
RUN CGO_ENABLED=1 ./with-apfs.sh build -trimpath -ldflags="-s -w" -o /build/fwprep . \
 && MODS="$(go env GOMODCACHE)" \
 && { \
      echo "== Go $(go env GOVERSION)"; cat "$(go env GOROOT)/LICENSE"; echo; \
      if [ -f aea/LICENSE ]; then echo "== tools/fwprep/aea"; cat aea/LICENSE; echo; fi; \
      go version -m /build/fwprep | awk '$1 == "dep" { print $2, $3 }' | while read -r mod ver; do \
        dir="$MODS/$(echo "$mod" | sed 's/[A-Z]/!&/g' | tr 'A-Z' 'a-z')@$ver"; \
        lic="$(ls "$dir"/LICENSE* "$dir"/LICENCE* "$dir"/COPYING* "$dir"/UNLICENSE* 2>/dev/null | head -n 1)"; \
        echo "== $mod $ver"; \
        if [ -n "$lic" ]; then cat "$lic"; else echo "(no license file: https://pkg.go.dev/$mod@$ver)"; fi; \
        echo; \
      done; \
    } > /build/NOTICES.txt

FROM debian:bookworm-slim
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \
      ca-certificates \
      zlib1g \
      python3 \
      python3-pil \
      tini \
    && rm -rf /var/lib/apt/lists/*

COPY --from=ikernel-builder /build/ikernel /usr/local/bin/ikernel
COPY --from=ikernel-builder /build/carryseed-gdb /usr/local/bin/carryseed-gdb
COPY --from=fwprep-builder /build/fwprep /usr/local/bin/fwprep
COPY --from=fwprep-builder /build/NOTICES.txt /usr/share/doc/idroid/NOTICES.txt
COPY LICENSE /usr/share/doc/idroid/LICENSE
COPY tools/panel.py /opt/idroid/tools/panel.py
COPY docker/ /opt/idroid/docker/
# The model table, for docker/devices.py (fwprep has its own copy, embedded).
COPY tools/fwprep/devices.json /opt/idroid/devices.json
RUN chmod +x /opt/idroid/docker/entrypoint.sh /opt/idroid/docker/fetch-firmware.py /opt/idroid/docker/web-panel.py /opt/idroid/tools/panel.py

ENV IDROID_DATA=/data \
    IDROID_DEVICE=iPhone14,7 \
    IDROID_PANEL_BIND=0.0.0.0 \
    IDROID_PANEL_PORT=27042 \
    IDROID_WEB_PORT=8080 \
    IDROID_REFRESH=60

VOLUME ["/data"]
EXPOSE 8080 27042 27043 27046

ENTRYPOINT ["/usr/bin/tini", "-g", "--", "/opt/idroid/docker/entrypoint.sh"]
