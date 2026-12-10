# syntax=docker/dockerfile:1

FROM ubuntu:24.04 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential ca-certificates clang cmake git ninja-build pkg-config \
        libgrpc++-dev libprotobuf-dev libssl-dev protobuf-compiler protobuf-compiler-grpc zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake --preset clang-release \
        -DLEDGERLINE_BUILD_TESTS=OFF \
        -DLEDGERLINE_BUILD_BENCH=OFF \
        -DLEDGERLINE_BUILD_FUZZ=OFF \
        -DLEDGERLINE_BUILD_ADAPTER=OFF \
    && cmake --build --preset clang-release --target \
        ledgerline-gateway ledgerline-load ledgerline-replay ledgerline-backtest ledgerline-feed

FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates libatomic1 libgrpc++1.51t64 libprotobuf32t64 libssl3 zlib1g \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/clang-release/tools/ledgerline-gateway /usr/local/bin/ledgerline-gateway
COPY --from=build /src/build/clang-release/tools/ledgerline-load /usr/local/bin/ledgerline-load
COPY --from=build /src/build/clang-release/tools/ledgerline-replay /usr/local/bin/ledgerline-replay
COPY --from=build /src/build/clang-release/tools/ledgerline-backtest /usr/local/bin/ledgerline-backtest
COPY --from=build /src/build/clang-release/tools/ledgerline-feed /usr/local/bin/ledgerline-feed
COPY examples /opt/ledgerline/examples
COPY fixtures /opt/ledgerline/fixtures
COPY scripts/demo.sh /opt/ledgerline/demo.sh
RUN chmod +x /opt/ledgerline/demo.sh
EXPOSE 50051
ENTRYPOINT ["ledgerline-gateway"]
CMD ["--listen", "0.0.0.0:50051"]
