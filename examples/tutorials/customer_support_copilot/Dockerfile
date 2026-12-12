FROM alpine:3.22 AS dependencies
RUN apk add --no-cache build-base ca-certificates cmake curl-dev git linux-headers ninja openssl-dev simdjson-dev simdjson-static zlib-dev
COPY cmake/GrpcVersion.cmake cmake/InstallGrpc.cmake /dependency-scripts/
COPY examples/tutorials/docker-grpc-toolchain.cmake /dependency-scripts/
RUN CMAKE_TOOLCHAIN_FILE=/dependency-scripts/docker-grpc-toolchain.cmake \
    cmake -DA2A_GRPC_INSTALL_PREFIX=/grpc "-DA2A_GRPC_BUILD_JOBS=$(nproc)" -P /dependency-scripts/InstallGrpc.cmake \
    && rm -rf /grpc-source-* /grpc-build-*
FROM dependencies AS sdk
ENV CMAKE_PREFIX_PATH=/grpc
WORKDIR /src
COPY CMakeLists.txt ./
COPY cmake/ cmake/
COPY include/ include/
COPY proto/ proto/
COPY src/ src/
COPY third_party/ third_party/
RUN cmake -S . -B /build-sdk -G Ninja -DA2A_ENABLE_TESTING=OFF -DA2A_BUILD_EXAMPLES=OFF -DA2A_ENABLE_POSTGRES_STORE=OFF -DCMAKE_INSTALL_PREFIX=/install && cmake --build /build-sdk --parallel && cmake --install /build-sdk
FROM sdk AS build
COPY examples/tutorials/customer_support_copilot/ examples/tutorials/customer_support_copilot/
COPY examples/tutorials/common/ examples/tutorials/common/
RUN cmake -S examples/tutorials/customer_support_copilot -B /build-tutorial -G Ninja \
      -DCMAKE_FIND_PACKAGE_PREFER_CONFIG=ON -DCMAKE_PREFIX_PATH='/install;/grpc' \
    && cmake --build /build-tutorial --parallel
FROM alpine:3.22
RUN apk add --no-cache ca-certificates libcurl libssl3 libstdc++ simdjson zlib \
    && adduser -S -D -H -u 10001 tutorial
COPY --from=build /build-tutorial/support_client /build-tutorial/support_coordinator /build-tutorial/support_specialist /opt/tutorial/
COPY examples/tutorials/customer_support_copilot/samples /opt/tutorial/samples
USER tutorial
WORKDIR /opt/tutorial
