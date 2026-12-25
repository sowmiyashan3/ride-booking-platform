# Builds and runs the Uber-lite server (see docker-compose.yml, profile "app").
FROM ubuntu:24.04 AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake pkg-config ca-certificates \
      libdrogon-dev libjsoncpp-dev uuid-dev zlib1g-dev libssl-dev libbrotli-dev libc-ares-dev \
      libpq-dev libhiredis-dev libsqlite3-dev libmariadb-dev libmariadb-dev-compat libyaml-cpp-dev libboost-dev \
      libh3-dev liburing-dev liblz4-dev libgtest-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt CMakePresets.json ./
COPY src src
COPY sim sim
COPY tools tools
COPY tests tests
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j"$(nproc)" \
    && ./build/ul_tests --gtest_brief=1

FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      libdrogon1t64 libjsoncpp25 libuuid1 zlib1g libssl3t64 libbrotli1 libc-ares2 \
      libpq5 libhiredis1.1.0 libsqlite3-0 libmariadb3 libyaml-cpp0.8 \
      libh3-1 liburing2 liblz4-1 curl \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY --from=build /src/build/uberlite_server /src/build/uberlite_sim /src/build/trace_reader /usr/local/bin/
COPY config/config.docker.json /app/config/config.json
COPY web /app/web
EXPOSE 8080
HEALTHCHECK CMD curl -sf localhost:8080/health || exit 1
CMD ["uberlite_server", "/app/config/config.json"]
