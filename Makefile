CXX      := g++
CXXFLAGS := -std=c++2c -Wall -Wextra -I. -Ilibs -Ilibs/doctest -Itest -Isrc

TEST_MAIN := test/test_main.cpp
TEST_SRCS := $(filter-out $(TEST_MAIN), $(wildcard test/*.cpp)) src/viz/replay.cpp
TEST_HDRS := $(wildcard src/*/*.hpp)

# ---------------------------------------------------------------------------
# FTXUI (vendored submodule, compiled as three static libraries).
# FTXUI is C++17; the visualiser itself is C++20. Keep this separate from the
# core/test flags, which still use the C++2c flag of the main project.
# ---------------------------------------------------------------------------
FTXUI_DIR      := libs/FTXUI
FTXUI_INC      := -I$(FTXUI_DIR)/include -I$(FTXUI_DIR)/src
FTXUI_CXXFLAGS := -std=c++20 -O2 -pthread $(FTXUI_INC)
FTXUI_OBJDIR   := build/ftxui

FTXUI_SCREEN_SRCS := \
	$(filter-out %_test.cpp %_fuzzer.cpp, $(wildcard $(FTXUI_DIR)/src/ftxui/screen/*.cpp)) \
	$(FTXUI_DIR)/src/ftxui/util/ref.cpp
FTXUI_DOM_SRCS := \
	$(filter-out %_test.cpp %_fuzzer.cpp, $(wildcard $(FTXUI_DIR)/src/ftxui/dom/*.cpp))
FTXUI_COMPONENT_SRCS := \
	$(filter-out %_test.cpp %_fuzzer.cpp, $(wildcard $(FTXUI_DIR)/src/ftxui/component/*.cpp))

FTXUI_SCREEN_OBJS := $(patsubst $(FTXUI_DIR)/src/ftxui/%.cpp,$(FTXUI_OBJDIR)/%.o,$(FTXUI_SCREEN_SRCS))
FTXUI_DOM_OBJS := $(patsubst $(FTXUI_DIR)/src/ftxui/%.cpp,$(FTXUI_OBJDIR)/%.o,$(FTXUI_DOM_SRCS))
FTXUI_COMPONENT_OBJS := $(patsubst $(FTXUI_DIR)/src/ftxui/%.cpp,$(FTXUI_OBJDIR)/%.o,$(FTXUI_COMPONENT_SRCS))

FTXUI_SCREEN_LIB := $(FTXUI_OBJDIR)/libftxui-screen.a
FTXUI_DOM_LIB := $(FTXUI_OBJDIR)/libftxui-dom.a
FTXUI_COMPONENT_LIB := $(FTXUI_OBJDIR)/libftxui-component.a
FTXUI_LIBS := $(FTXUI_COMPONENT_LIB) $(FTXUI_DOM_LIB) $(FTXUI_SCREEN_LIB)

VIZ_CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -pthread -Isrc $(FTXUI_INC)
VIZ_SRCS := src/viz/main.cpp src/viz/replay.cpp
LIVE_SRCS := src/viz/live_main.cpp
VIZ_HDRS := src/viz/replay.hpp $(wildcard src/*.hpp src/*/*.hpp)

.PHONY: all test core viz live clean

all: test core viz live

build/tests: $(TEST_MAIN) $(TEST_SRCS) $(TEST_HDRS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(TEST_MAIN) $(TEST_SRCS) -o $@

test: build/tests
	./build/tests

build/csvmain: src/cli/CSVmain.cpp $(TEST_HDRS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) src/cli/CSVmain.cpp -o $@

core: build/csvmain

$(FTXUI_OBJDIR)/%.o: $(FTXUI_DIR)/src/ftxui/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(FTXUI_CXXFLAGS) -c $< -o $@

$(FTXUI_SCREEN_LIB): $(FTXUI_SCREEN_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@
	ar rcs $@ $^

$(FTXUI_DOM_LIB): $(FTXUI_DOM_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@
	ar rcs $@ $^

$(FTXUI_COMPONENT_LIB): $(FTXUI_COMPONENT_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@
	ar rcs $@ $^

build/viz: $(VIZ_SRCS) $(VIZ_HDRS) $(FTXUI_LIBS)
	@mkdir -p build
	$(CXX) $(VIZ_CXXFLAGS) $(VIZ_SRCS) -o $@ $(FTXUI_LIBS)

build/live: $(LIVE_SRCS) $(VIZ_HDRS) $(FTXUI_LIBS)
	@mkdir -p build
	$(CXX) $(VIZ_CXXFLAGS) $(LIVE_SRCS) -o $@ $(FTXUI_LIBS)

viz: build/viz
live: build/live

clean:
	rm -rf build
