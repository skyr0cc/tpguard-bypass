CXX := x86_64-w64-mingw32-g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -mwindows -municode -O2 -Ivendor/imgui
LDFLAGS := -static -static-libgcc -static-libstdc++
LDLIBS := -luser32 -lgdi32 -lgdiplus -ld3d11 -ldxgi -ld3dcompiler -ldwmapi -lshell32 -lole32

TARGET := build/skyro_wtf.exe

IMGUI_SOURCES := \
	vendor/imgui/imgui.cpp \
	vendor/imgui/imgui_draw.cpp \
	vendor/imgui/imgui_tables.cpp \
	vendor/imgui/imgui_widgets.cpp \
	vendor/imgui/backends/imgui_impl_win32.cpp \
	vendor/imgui/backends/imgui_impl_dx11.cpp

SOURCES := src/skyro_wtf.cpp $(IMGUI_SOURCES)
HEADERS := src/tp_guard_lua.h src/job_feed.h src/job_parse.h src/log_state.h

.PHONY: all clean test cli

all: $(TARGET)

$(TARGET): $(SOURCES) $(HEADERS)
	mkdir -p build/assets
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(SOURCES) -o $(TARGET) $(LDLIBS)
	cp -R assets/. build/assets/

clean:
	rm -rf build

# Host-side checks for the pure capture logic (no Windows needed).
test: build/feed_logic_test build/tailer_posix_test
	./build/feed_logic_test
	d=$$(mktemp -d) && ./build/tailer_posix_test "$$d"; r=$$?; rm -rf "$$d"; exit $$r

build/feed_logic_test: tests/feed_logic_test.cpp src/job_parse.h src/log_state.h
	mkdir -p build
	g++ -std=c++17 -Wall -Wextra -Wpedantic -Isrc tests/feed_logic_test.cpp -o build/feed_logic_test

# macOS and Linux terminal version (same capture rules as the Windows GUI).
# On a Mac: make cli CXX_HOST=clang++
CXX_HOST ?= g++
CLI_SOURCES := src/rejoin_cli.cpp src/posix_feed.h src/job_parse.h src/log_state.h

cli: build/skyro_rejoin

build/skyro_rejoin: $(CLI_SOURCES)
	mkdir -p build
	$(CXX_HOST) -std=c++17 -O2 -Wall -Wextra -Wpedantic -Isrc src/rejoin_cli.cpp -o build/skyro_rejoin

build/tailer_posix_test: tests/tailer_posix_test.cpp src/posix_feed.h src/job_parse.h src/log_state.h
	mkdir -p build
	$(CXX_HOST) -std=c++17 -Wall -Wextra -Wpedantic -Isrc tests/tailer_posix_test.cpp -o build/tailer_posix_test
