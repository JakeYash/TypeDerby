FROM ubuntu:26.04

RUN apt-get update && apt-get install -y \
    vim make git g++ binutils valgrind strace ltrace pkg-config cmake \
    libwebsocketpp-dev libasio-dev libssl-dev \
    libsqlite3-dev sqlite3 \
    libsodium-dev \
    nlohmann-json3-dev \
    netcat-openbsd \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace

CMD ["/bin/bash"]
