# Build the socket server (with the ledger, user, game and betting code), and the client.
#   make         build build/server, build/client and the backend objects
#   make server  build the socket server (port 9003) to build/server. Linux only (uses epoll):
#                on macOS build it in Docker
#   make client  build the command-line test client to build/client (run: ./build/client localhost)
#   make cli     build the full-screen terminal client to build/cli (run: ./build/cli localhost)
#   make clean   remove build output
#
# Run from the repo root, so db/passages.db, db/typeracer.db and db/schema.sql are found.
# Needs SQLite: built into macOS; on Ubuntu run `sudo apt install libsqlite3-dev sqlite3`.
# Needs libsodium: on macOS run `brew install libsodium`; on Ubuntu `sudo apt install libsodium-dev`.
# Needs pkg-config (finds libsodium): on macOS `brew install pkgconf`; on Ubuntu `sudo apt install pkg-config`.
# Needs nlohmann JSON (server and client): on macOS `brew install nlohmann-json`; on Ubuntu `sudo apt install nlohmann-json3-dev`.

CXX      := g++
CXXFLAGS := -std=c++20 -Wall -Wextra -g -Iinclude $(shell pkg-config --cflags libsodium) $(shell pkg-config --cflags nlohmann_json 2>/dev/null)
LDLIBS   := -pthread -lsqlite3 $(shell pkg-config --libs libsodium)

SRCS  := src/ledger.cpp src/betting.cpp src/user.cpp src/game.cpp src/game_manager.cpp
OBJS  := $(SRCS:src/%.cpp=build/%.o)

all: server client cli $(OBJS)

# The socket server links in the ledger, user, game and betting code (and SQLite + libsodium).
server: build/server

build/server: src/server.cpp $(OBJS) include/*.h | build
	$(CXX) $(CXXFLAGS) src/server.cpp $(OBJS) -o $@ $(LDLIBS)

client: build/client

build/client: src/client.cpp | build
	$(CXX) $(CXXFLAGS) $< -o $@

cli: build/cli

build/cli: src/cli.cpp include/ascii_art.h | build
	$(CXX) $(CXXFLAGS) $< -o $@

build/%.o: src/%.cpp include/*.h | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all server client cli clean
