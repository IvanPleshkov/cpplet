CXX      ?= c++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Wpedantic -O2
CPPFLAGS += -Isrc
LDFLAGS  ?=

BUILD_DIR := build

# Quiet recipes: one `CXX file` / `LINK bin` line each instead of the full
# command. The link line alone is ~8 KB (every object file spelled out), and
# an agent tailing `make` output pays for it three times per build. `make V=1`
# shows the full commands.
Q := $(if $(V),,@)
SRC_DIR   := src
TARGET    := cpplet
# Per-rule parser probe (#322) — a second front end over the same
# objects. See tools/rule-probe.cpp and tests/unit/rule_probe/.
PROBE     := rule-probe
# Linked test harness (#906) — a third front end over the same objects.
# See tools/cpplet-test.cpp and the design in #901.
HARNESS   := cpplet-test

SRCS := $(shell find $(SRC_DIR) -name '*.cpp')
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))
PROBE_OBJ := $(BUILD_DIR)/tools/rule-probe.o
HARNESS_OBJ := $(BUILD_DIR)/tools/cpplet-test.o
DEPS := $(OBJS:.o=.d) $(PROBE_OBJ:.o=.d) $(HARNESS_OBJ:.o=.d)

.PHONY: all clean test test-unit test-std compdb bench

all: $(TARGET) $(PROBE) $(HARNESS)

test: test-unit test-std

test-unit: $(TARGET)
	tests/run-unit.sh

test-std: $(TARGET)
	tests/run-std.sh

# Build-system baseline benchmark: K separate processes vs one
# multi-input invocation over a generated template-heavy corpus.
# Prints a table, asserts nothing. See docs/build-system.md.
bench: $(TARGET)
	bench/run.sh

$(TARGET): $(OBJS)
	@echo "  LINK $@"
	$(Q)$(CXX) $(LDFLAGS) -o $@ $^

# The probe brings its own main(), so it links every compiler object
# EXCEPT main.o. Linking the real objects (rather than a private mini
# parser) is the point: a harness whose parser can drift from the
# shipped one asserts nothing.
$(PROBE): $(PROBE_OBJ) $(filter-out $(BUILD_DIR)/main.o,$(OBJS))
	@echo "  LINK $@"
	$(Q)$(CXX) $(LDFLAGS) -o $@ $^

# Same shape as the probe, and for the same reason: the harness links the
# REAL driver (driver::parse_command_line / driver::run) so a test's .args
# mean in the harness exactly what they mean in production. A harness with
# its own option parser asserts against a command line cpplet never runs.
$(HARNESS): $(HARNESS_OBJ) $(filter-out $(BUILD_DIR)/main.o,$(OBJS))
	@echo "  LINK $@"
	$(Q)$(CXX) $(LDFLAGS) -o $@ $^

$(BUILD_DIR)/tools/%.o: tools/%.cpp
	@mkdir -p $(dir $@)
	@echo "  CXX  $<"
	$(Q)$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c -o $@ $<

# -MMD writes a .d file listing this .cpp's header dependencies (excluding
# system headers). -MP adds phony targets for each header so deleting one
# doesn't break the build.
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp
	@mkdir -p $(dir $@)
	@echo "  CXX  $<"
	$(Q)$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c -o $@ $<

-include $(DEPS)

clean:
	rm -rf $(BUILD_DIR) $(TARGET) $(PROBE) $(HARNESS)

# clangd/LSP compilation database. Regenerate after adding/removing a
# source file; flags mirror the compile rule above. tools/ sources are
# listed too — same flags, and clangd is just as useful there.
compdb:
	@{ echo '['; sep=''; \
	for f in $(SRCS) tools/rule-probe.cpp tools/cpplet-test.cpp; do \
	  printf '%s\n  {"directory": "%s", "file": "%s", "command": "$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c %s"}' \
	    "$$sep" "$$(pwd)" "$$f" "$$f"; \
	  sep=','; \
	done; \
	printf '\n]\n'; } > compile_commands.json
	@echo "compile_commands.json: $$(grep -c '"file"' compile_commands.json) entries"
