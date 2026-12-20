# Lightweight native build. CMake is the primary build system; this Makefile is
# convenient for local toolchains such as Zig's `zig c++`:
#   make CXX="/path/to/zig c++ -target x86_64-linux-gnu"

CXX ?= c++
CXXFLAGS ?= -O2 -g
CPPFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -Iinclude -Ithird_party -DDECKVOX_VERSION=\"$(shell cat VERSION)\"
LDLIBS += -pthread -ldl

BUILD_DIR ?= build
BIN_DIR ?= $(BUILD_DIR)

COMMON_SRC := src/common.cpp
CONFIG_SRC := src/config.cpp
COMMANDS_SRC := src/commands.cpp
ENGINE_SRC := src/engine.cpp
CHINESE_SRC := src/chinese.cpp
SPEAKER_SRC := src/speaker_profile.cpp
HELPERS_SRC := src/daemon_helpers.cpp

COMMON_OBJ := $(BUILD_DIR)/common.o
CONFIG_OBJ := $(BUILD_DIR)/config.o
COMMANDS_OBJ := $(BUILD_DIR)/commands.o
ENGINE_OBJ := $(BUILD_DIR)/engine.o
CHINESE_OBJ := $(BUILD_DIR)/chinese.o
SPEAKER_OBJ := $(BUILD_DIR)/speaker_profile.o
HELPERS_OBJ := $(BUILD_DIR)/daemon_helpers.o

# Zig writes its cache under .zig-cache unless redirected; keep it out of the tree.
ZIG_GLOBAL_CACHE_DIR ?= /tmp/opencode/zig-cache
export ZIG_GLOBAL_CACHE_DIR

.PHONY: all clean test

all: $(BIN_DIR)/deckvox $(BIN_DIR)/deckvox-server $(BIN_DIR)/deckvox-daemon $(BIN_DIR)/deckvox-hud

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(COMMON_OBJ): src/common.cpp include/deckvox/common.hpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(CONFIG_OBJ): src/config.cpp include/deckvox/config.hpp include/deckvox/common.hpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(COMMANDS_OBJ): src/commands.cpp include/deckvox/commands.hpp include/deckvox/common.hpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(ENGINE_OBJ): src/engine.cpp include/deckvox/engine.hpp include/deckvox/common.hpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(CHINESE_OBJ): src/chinese.cpp src/chinese_tables.inc include/deckvox/chinese.hpp include/deckvox/common.hpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(SPEAKER_OBJ): src/speaker_profile.cpp include/deckvox/speaker_profile.hpp include/deckvox/common.hpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(HELPERS_OBJ): src/daemon_helpers.cpp include/deckvox/daemon_helpers.hpp include/deckvox/common.hpp include/deckvox/chinese.hpp include/deckvox/speaker_profile.hpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BIN_DIR)/deckvox-server: src/server.cpp src/server_main.cpp include/deckvox/server.hpp $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/server.cpp src/server_main.cpp $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMON_OBJ) $(LDLIBS) -o $@

$(BIN_DIR)/deckvox-daemon: src/daemon.cpp src/daemon_main.cpp src/hud_bridge.cpp include/deckvox/daemon.hpp include/deckvox/hud_bridge.hpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/daemon.cpp src/daemon_main.cpp src/hud_bridge.cpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) $(LDLIBS) -o $@

$(BIN_DIR)/deckvox-hud: src/hud.cpp include/deckvox/hud.hpp $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/hud.cpp $(COMMON_OBJ) $(LDLIBS) -o $@

$(BIN_DIR)/deckvox: src/cli.cpp src/cli_main.cpp include/deckvox/cli.hpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/cli.cpp src/cli_main.cpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) $(LDLIBS) -o $@

$(BIN_DIR)/deckvox_tests: tests/deckvox_tests.cpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) tests/deckvox_tests.cpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) $(LDLIBS) -o $@

test: $(BIN_DIR)/deckvox_tests $(BIN_DIR)/deckvox $(BIN_DIR)/deckvox-server $(BIN_DIR)/deckvox-daemon $(BIN_DIR)/deckvox-hud
	$(BIN_DIR)/deckvox_tests

clean:
	rm -rf $(BUILD_DIR)
