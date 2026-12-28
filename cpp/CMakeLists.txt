# GalileoX1 C++ — CMake build (alternative to the Makefile).
#   cmake -S cpp -B cpp/build && cmake --build cpp/build
#   ./cpp/build/galileo-tests && ./cpp/build/galileo-demo
cmake_minimum_required(VERSION 3.16)
project(galileox1 CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(CURL)
if(CURL_FOUND)
  add_compile_definitions(GALILEO_HAVE_CURL)
endif()

if(WIN32)
  set(PLATFORM_SRC src/windows_os.cpp)
elseif(APPLE)
  set(PLATFORM_SRC src/macos_os.cpp)
else()
  set(PLATFORM_SRC src/platform_linux.cpp)
endif()

add_library(galileo
  src/json.cpp src/compressor.cpp src/rule_engine.cpp src/brain_stub.cpp
  src/groq_brain.cpp src/audio.cpp src/learned_rules.cpp src/orchestrator.cpp
  src/sha256.cpp src/model_manager.cpp src/groq_key.cpp ${PLATFORM_SRC})
target_include_directories(galileo PUBLIC include)
if(CURL_FOUND)
  target_link_libraries(galileo PUBLIC CURL::libcurl)
endif()
if(WIN32 AND NOT CURL_FOUND)
  target_link_libraries(galileo PUBLIC winhttp)
endif()
find_package(Threads REQUIRED)
target_link_libraries(galileo PUBLIC Threads::Threads)
if(MSVC)
  target_compile_options(galileo PRIVATE /utf-8)
endif()

add_executable(galileo-tests tests/test_main.cpp)
target_link_libraries(galileo-tests PRIVATE galileo)
add_executable(galileo-demo apps/demo.cpp)
target_link_libraries(galileo-demo PRIVATE galileo)
add_executable(galileo-setup apps/setup.cpp)
target_link_libraries(galileo-setup PRIVATE galileo)

if(WIN32)
  add_executable(GalileoX1 WIN32 apps/setup_gui.cpp)
  target_link_libraries(GalileoX1 PRIVATE galileo comctl32 shell32 comdlg32 gdi32)
if(MSVC)
  target_compile_options(GalileoX1 PRIVATE /utf-8)
endif()
endif()
