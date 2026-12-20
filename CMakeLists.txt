cmake_minimum_required(VERSION 3.16)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" DECKVOX_VERSION_RAW)
string(STRIP "${DECKVOX_VERSION_RAW}" DECKVOX_VERSION)
project(deckvox VERSION ${DECKVOX_VERSION} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(DECKVOX_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(DECKVOX_BUILD_TESTS "Build native test binaries" ON)

find_package(Threads REQUIRED)

add_compile_options(-Wall -Wextra -Wpedantic)
add_compile_definitions(DECKVOX_VERSION="${PROJECT_VERSION}")

if(DECKVOX_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

add_library(deckvox_common STATIC src/common.cpp)
target_link_libraries(deckvox_common PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

add_library(deckvox_config STATIC src/config.cpp)
target_link_libraries(deckvox_config PUBLIC deckvox_common)

add_library(deckvox_commands STATIC src/commands.cpp)
target_link_libraries(deckvox_commands PUBLIC deckvox_common)

add_library(deckvox_engine STATIC src/engine.cpp)
target_link_libraries(deckvox_engine PUBLIC deckvox_common ${CMAKE_DL_LIBS})

add_library(deckvox_chinese STATIC src/chinese.cpp)
target_link_libraries(deckvox_chinese PUBLIC deckvox_common)

add_library(deckvox_speaker STATIC src/speaker_profile.cpp)
target_link_libraries(deckvox_speaker PUBLIC deckvox_common ${CMAKE_DL_LIBS})

add_library(deckvox_helpers STATIC src/daemon_helpers.cpp)
target_link_libraries(deckvox_helpers PUBLIC deckvox_chinese deckvox_speaker deckvox_common deckvox_commands deckvox_config)

add_executable(deckvox-server src/server_main.cpp src/server.cpp)
target_link_libraries(deckvox-server PRIVATE deckvox_engine deckvox_config deckvox_common)

add_executable(deckvox-daemon src/daemon_main.cpp src/daemon.cpp src/hud_bridge.cpp)
target_link_libraries(deckvox-daemon PRIVATE deckvox_helpers deckvox_engine deckvox_config deckvox_commands deckvox_common)

add_executable(deckvox-hud src/hud.cpp)
target_link_libraries(deckvox-hud PRIVATE deckvox_common ${CMAKE_DL_LIBS})

add_executable(deckvox src/cli_main.cpp src/cli.cpp)
target_link_libraries(deckvox PRIVATE deckvox_helpers deckvox_engine deckvox_config deckvox_common ${CMAKE_DL_LIBS})

install(TARGETS deckvox deckvox-server deckvox-daemon deckvox-hud RUNTIME DESTINATION bin)

if(DECKVOX_BUILD_TESTS)
  enable_testing()
  add_executable(deckvox_tests tests/deckvox_tests.cpp)
  target_link_libraries(deckvox_tests PRIVATE deckvox_helpers deckvox_engine deckvox_config deckvox_commands deckvox_common)
  add_test(NAME deckvox_tests COMMAND deckvox_tests)
endif()
