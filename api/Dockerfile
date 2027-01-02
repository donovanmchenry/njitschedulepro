FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install --no-install-recommends -y \
    build-essential cmake ca-certificates libcurl4-openssl-dev libssl-dev \
    zlib1g-dev libicu-dev libxml2-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /build
COPY native ./native
RUN cmake -S native -B out -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
    -DSCHEDULER_BUILD_PYTHON=OFF -DSCHEDULER_BUILD_SERVICE=ON -DBUILD_TESTING=OFF \
    && cmake --build out --parallel 2 \
    && cmake --install out --prefix /opt/njit

FROM debian:bookworm-slim
RUN apt-get update && apt-get install --no-install-recommends -y \
    ca-certificates libstdc++6 libcurl4 libssl3 zlib1g libicu72 libxml2 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY --from=build /opt/njit/bin/ /usr/local/bin/
COPY data ./data
ENV NJIT_DATA_DIR=/app/data
ENV NJIT_CATALOG_DIR=/app/courseschedules
USER 65532:65532
EXPOSE 8000
CMD ["njit_schedule_api"]
