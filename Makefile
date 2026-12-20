# @file_purpose Builds the fpm2 binary and the unit tests with plain make, without third-party dependencies.
# FPM2 - cross-platform TUI/CLI for legacy FPM catalog databases. No third-party dependencies.
#   make          build build/fpm2
#   make test     build and run the unit tests
#   make clean
CXX      ?= c++
BUILD    := build
.DEFAULT_GOAL := all
CXXFLAGS ?= -O2
CXXFLAGS += -std=c++17 -Wall -Wextra -Isrc -pthread
LDFLAGS  += -pthread

# Windows: natively under MSYS2/MinGW (uname says MINGW*/MSYS*), or cross-compiling with a
# mingw-w64 compiler, e.g.  make CXX=x86_64-w64-mingw32-g++-posix
UNAME := $(shell uname -s 2>/dev/null)
ifneq (,$(findstring MINGW,$(UNAME))$(findstring MSYS,$(UNAME))$(findstring mingw,$(CXX)))
  EXE := .exe
  LDFLAGS += -static
endif

LIB_SRC := src/charset.cpp src/mapped_file.cpp src/fpm_db.cpp src/scan.cpp src/live_search.cpp src/term.cpp src/tui.cpp
LIB_OBJ := $(LIB_SRC:%.cpp=$(BUILD)/%.o)

# Build identifier shown by `fpm2 --version`; the stamp file makes main.o rebuild when it changes.
GIT_REV := $(shell git describe --always --dirty 2>/dev/null || echo unknown)
$(BUILD)/rev.stamp: FORCE
	@mkdir -p $(BUILD)
	@echo '$(GIT_REV)' | cmp -s - $@ || echo '$(GIT_REV)' > $@
$(BUILD)/src/main.o: $(BUILD)/rev.stamp
$(BUILD)/src/main.o: CXXFLAGS += -DFPM2_REV='"$(GIT_REV)"'

.PHONY: all test clean FORCE
FORCE:
all: $(BUILD)/fpm2$(EXE)

$(BUILD)/fpm2$(EXE): $(LIB_OBJ) $(BUILD)/src/main.o
	$(CXX) -o $@ $^ $(LDFLAGS)

TEST_OBJ := $(BUILD)/tests/main.o $(BUILD)/tests/test_core.o $(BUILD)/tests/test_tui.o

$(BUILD)/fpm_tests$(EXE): $(LIB_OBJ) $(TEST_OBJ)
	$(CXX) -o $@ $^ $(LDFLAGS)

test: $(BUILD)/fpm_tests$(EXE)
	$(BUILD)/fpm_tests$(EXE)

$(BUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -rf $(BUILD)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
