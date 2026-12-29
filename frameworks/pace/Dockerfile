FROM debian:13-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl g++ libdeflate-dev libmimalloc-dev libssl-dev \
        liburing-dev libprotobuf-dev protobuf-compiler xmake && rm -rf /var/lib/apt/lists/*

WORKDIR /src
RUN curl -fsSL --retry 3 https://github.com/TabNahida/PACE/archive/refs/tags/v1.4.0.tar.gz -o pace.tar.gz \
    && echo "9c7bc5f71f8b85565881974ad7fcaa89a2a1ef3d06ab0dc536ba811eefea206c  pace.tar.gz" | sha256sum -c - \
    && mkdir pace && tar -xf pace.tar.gz --strip-components=1 -C pace
RUN curl -fsSL --retry 3 https://github.com/ibireme/yyjson/archive/refs/tags/0.12.0.tar.gz -o yyjson.tar.gz \
    && echo "b16246f617b2a136c78d73e5e2647c6f1de1313e46678062985bdcf1f40bb75d  yyjson.tar.gz" | sha256sum -c - \
    && tar -xf yyjson.tar.gz --strip-components=2 yyjson-0.12.0/src/yyjson.c yyjson-0.12.0/src/yyjson.h

ENV XMAKE_ROOT=y XMAKE_STATS=false
ARG JOBS=4
COPY xmake.lua *.cpp *.hpp benchmark.proto ./
RUN protoc --cpp_out=. benchmark.proto \
    && xmake f -y -m release --tls=y --http2=y --http3=y --uring=y --http_client=n --webtransport=n \
    && xmake build -j "$JOBS" arena && cp build/linux/*/release/arena /server && strip /server

FROM debian:13-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
        libdeflate0 libmimalloc3 libprotobuf-lite32t64 libssl3t64 libstdc++6 liburing2 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /server /server
ENV PACE_IO_BACKEND=io_uring
ENTRYPOINT ["/server"]
