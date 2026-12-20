# Lightweight native build. CMake is the primary build system; this Makefile is
# convenient for local toolchains such as Zig's `zig c++`:
#   make CXX="/path/to/zig c++ -target x86_64-linux-gnu"
# Tip: when using Zig, set ZIG_GLOBAL_CACHE_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/deckvox-zig".

CXX ?= c++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic
CPPFLAGS += -Iinclude -Ithird_party -DDECKVOX_VERSION=\"$(shell cat VERSION)\"
DEPFLAGS ?= -MMD -MP
LDLIBS += -pthread -ldl

BUILD_DIR ?= build
BIN_DIR ?= $(BUILD_DIR)

COMMON_OBJ := $(BUILD_DIR)/common.o
CONFIG_OBJ := $(BUILD_DIR)/config.o
COMMANDS_OBJ := $(BUILD_DIR)/commands.o
ENGINE_OBJ := $(BUILD_DIR)/engine.o
CHINESE_OBJ := $(BUILD_DIR)/chinese.o
SPEAKER_OBJ := $(BUILD_DIR)/speaker_profile.o
HELPERS_OBJ := $(BUILD_DIR)/daemon_helpers.o

OBJS := $(COMMON_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(ENGINE_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(HELPERS_OBJ)
TARGETS := $(BIN_DIR)/deckvox $(BIN_DIR)/deckvox-server $(BIN_DIR)/deckvox-daemon $(BIN_DIR)/deckvox-hud
TEST_TARGET := $(BIN_DIR)/deckvox_tests
DEPS := $(OBJS:.o=.d)

.PHONY: all clean test

all: $(TARGETS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

ifneq ($(BIN_DIR),$(BUILD_DIR))
$(BIN_DIR):
	mkdir -p $(BIN_DIR)
endif

$(COMMON_OBJ): src/common.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(CONFIG_OBJ): src/config.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(COMMANDS_OBJ): src/commands.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(ENGINE_OBJ): src/engine.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(CHINESE_OBJ): src/chinese.cpp src/chinese_tables.inc | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(SPEAKER_OBJ): src/speaker_profile.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(HELPERS_OBJ): src/daemon_helpers.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(BIN_DIR)/deckvox-server: src/server.cpp src/server_main.cpp include/deckvox/server.hpp $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/server.cpp src/server_main.cpp $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMON_OBJ) $(LDLIBS) -o $@

$(BIN_DIR)/deckvox-daemon: src/daemon.cpp src/daemon_main.cpp src/hud_bridge.cpp include/deckvox/daemon.hpp include/deckvox/hud_bridge.hpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/daemon.cpp src/daemon_main.cpp src/hud_bridge.cpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) $(LDLIBS) -o $@

$(BIN_DIR)/deckvox-hud: src/hud.cpp include/deckvox/hud.hpp $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/hud.cpp $(COMMON_OBJ) $(LDLIBS) -o $@

$(BIN_DIR)/deckvox: src/cli.cpp src/cli_main.cpp include/deckvox/cli.hpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) src/cli.cpp src/cli_main.cpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) $(LDLIBS) -o $@

$(TEST_TARGET): tests/deckvox_tests.cpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) | $(BIN_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) tests/deckvox_tests.cpp $(HELPERS_OBJ) $(CHINESE_OBJ) $(SPEAKER_OBJ) $(ENGINE_OBJ) $(CONFIG_OBJ) $(COMMANDS_OBJ) $(COMMON_OBJ) $(LDLIBS) -o $@

test: $(TEST_TARGET) $(TARGETS)
	$(TEST_TARGET)

clean:
	rm -rf $(BUILD_DIR) $(TARGETS) $(TEST_TARGET)

-include $(DEPS)
