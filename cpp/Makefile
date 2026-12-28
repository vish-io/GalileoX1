# GalileoX1 C++ build — no CMake required (works in the Arena sandbox and
# on any dev machine with g++/clang/MSVC-compatible compiler).
#   make        build demo + tests
#   make test   build and run the test suite
#   make demo   build and run the demo
#   make clean
CXX      ?= g++
CXXFLAGS ?= -O3 -std=c++17 -Wall -Wextra -pthread -Iinclude
PLATFORM := $(shell uname -s)

ifeq ($(PLATFORM),Windows_NT)
  PLATFORM_SRC := src/windows_os.cpp
  LDLIBS += -lwinhttp
else ifeq ($(PLATFORM),Darwin)
  PLATFORM_SRC := src/macos_os.cpp
else
  PLATFORM_SRC := src/platform_linux.cpp
endif
LIB_SRC := src/json.cpp src/compressor.cpp src/rule_engine.cpp src/brain_stub.cpp \
           src/groq_brain.cpp src/audio.cpp src/learned_rules.cpp src/sha256.cpp \
           src/model_manager.cpp src/groq_key.cpp src/orchestrator.cpp $(PLATFORM_SRC)

# Live Groq transport when libcurl headers are available (Linux/macOS dev
# machines); sandbox builds fall back to MockBrain-only GroqBrain stub.
ifneq ($(wildcard /usr/include/curl/curl.h),)
  CXXFLAGS += -DGALILEO_HAVE_CURL
  LDLIBS += -lcurl
endif

BUILD := build
LIB_OBJ := $(LIB_SRC:src/%.cpp=$(BUILD)/%.o)
HEADERS := $(wildcard include/galileo/*.hpp)

all: $(BUILD)/galileo-tests $(BUILD)/galileo-demo $(BUILD)/galileo-setup

$(BUILD)/%.o: src/%.cpp $(HEADERS)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/galileo-tests: tests/test_main.cpp $(LIB_OBJ) $(HEADERS)
	$(CXX) $(CXXFLAGS) tests/test_main.cpp $(LIB_OBJ) -o $@ $(LDLIBS)

$(BUILD)/galileo-demo: apps/demo.cpp $(LIB_OBJ) $(HEADERS)
	$(CXX) $(CXXFLAGS) apps/demo.cpp $(LIB_OBJ) -o $@ $(LDLIBS)

$(BUILD)/galileo-setup: apps/setup.cpp $(LIB_OBJ) $(HEADERS)
	$(CXX) $(CXXFLAGS) apps/setup.cpp $(LIB_OBJ) -o $@ $(LDLIBS)
	cp $@ $(BUILD)/galileo

test: $(BUILD)/galileo-tests
	./$(BUILD)/galileo-tests

demo: $(BUILD)/galileo-demo
	./$(BUILD)/galileo-demo

clean:
	rm -rf $(BUILD)

.PHONY: all test demo clean setup

setup: $(BUILD)/galileo-setup
	./$(BUILD)/galileo-setup status
