CXX      ?= c++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Wpedantic -O2
CPPFLAGS += -Isrc
LDFLAGS  ?=

BUILD_DIR := build
SRC_DIR   := src
TARGET    := cpplet

SRCS := $(shell find $(SRC_DIR) -name '*.cpp')
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

.PHONY: all clean test test-unit test-std

all: $(TARGET)

test: test-unit test-std

test-unit: $(TARGET)
	tests/run-unit.sh

test-std: $(TARGET)
	tests/run-std.sh

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^

# -MMD writes a .d file listing this .cpp's header dependencies (excluding
# system headers). -MP adds phony targets for each header so deleting one
# doesn't break the build.
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c -o $@ $<

-include $(DEPS)

clean:
	rm -rf $(BUILD_DIR) $(TARGET)
