# 轻量聊天室 · 原生 C++ 服务端(多阶段构建, 运行镜像仅 ~80MB, 常驻内存约 2~4MB)
FROM gcc:12-slim AS build
WORKDIR /src
COPY server_native.cpp .
RUN g++ -std=c++17 -O2 -static -s server_native.cpp -o server_native

FROM debian:bookworm-slim
WORKDIR /app
COPY --from=build /src/server_native ./
COPY index.html ./
COPY update/ ./update/
EXPOSE 8000
ENV PORT=8000
CMD ["./server_native"]
