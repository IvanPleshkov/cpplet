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

# src/rt/ is the runtime of generated programs, not part of the compiler.
SRCS := $(shell find $(SRC_DIR) -name '*.cpp' -not -path '$(SRC_DIR)/rt/*')
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))
PROBE_OBJ := $(BUILD_DIR)/tools/rule-probe.o
HARNESS_OBJ := $(BUILD_DIR)/tools/cpplet-test.o

# The runtime library `--execute --backend=c` links, one per target
# (docs/design/codegen.md §5): the runtime itself plus the compiler's own
# numeric code and host services. `all` builds the x86_64 one; `make rt` the
# others too, which need their cross compilers.
RT_SRCS := $(shell find $(SRC_DIR)/rt $(SRC_DIR)/target -name '*.cpp') \
           $(addprefix $(SRC_DIR)/,runtime/default_runtime_host.cpp ir/softmath.cpp ir/softtrans.cpp)
RT_DIR  := $(BUILD_DIR)/rt
RT_X86_64  := $(RT_DIR)/x86_64-unknown-linux-gnu/libcpplet_rt.a
RT_I386    := $(RT_DIR)/i386-unknown-linux-gnu/libcpplet_rt.a
RT_AARCH64 := $(RT_DIR)/aarch64-unknown-linux-gnu/libcpplet_rt.a
RT_ALL     := $(RT_X86_64) $(RT_I386) $(RT_AARCH64)
$(RT_X86_64):  RT_CXX := $(CXX)
# <asm/…> of the x86_64 kernel headers serves both; Debian links it for -m32
# only in the gcc-multilib metapackage.
$(RT_I386):    RT_CXX := $(CXX) -m32 -msse2 -mfpmath=sse -idirafter /usr/include/x86_64-linux-gnu
$(RT_AARCH64): RT_CXX := aarch64-linux-gnu-g++

DEPS := $(OBJS:.o=.d) $(foreach l,$(RT_ALL),$(patsubst $(SRC_DIR)/%.cpp,$(dir $(l))%.d,$(RT_SRCS))) $(PROBE_OBJ:.o=.d) $(HARNESS_OBJ:.o=.d)

.PHONY: all rt clean test test-unit test-std compdb bench

all: $(TARGET) $(PROBE) $(HARNESS) $(RT_X86_64)

rt: $(RT_ALL)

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

define RT_RULES
$(dir $(1))%.o: $(SRC_DIR)/%.cpp
	@mkdir -p $$(dir $$@)
	@echo "  CXX  $$< ($(notdir $(patsubst %/,%,$(dir $(1)))))"
	$$(Q)$$(RT_CXX) $$(CPPFLAGS) $$(CXXFLAGS) -MMD -MP -c -o $$@ $$<
$(1): $(patsubst $(SRC_DIR)/%.cpp,$(dir $(1))%.o,$(RT_SRCS))
	@echo "  AR   $$@"
	$$(Q)ar rcs $$@ $$^
endef
$(foreach l,$(RT_ALL),$(eval $(call RT_RULES,$(l))))

-include $(DEPS)

# The coverage build (#981) is cleaned too: a stale build-cov/ next to a
# fresh build/ is exactly the state that makes the coverage map lie about
# which lines a test executed.
clean: coverage-clean asan-clean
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

# ---- coverage build (#981) -------------------------------------------------
# A SECOND, instrumented copy of the same sources in build-cov/, used only by
# tools/coverage-map.sh to record which tests execute which src/ lines. It is
# never the compiler under test: goldens are always produced by ./cpplet.
#
# Requires a clang (`-fprofile-instr-generate -fcoverage-mapping` are clang
# spellings; g++ has none). Override COV_CXX when the default `clang++` is not
# the right one -- e.g. `make coverage COV_CXX=clang++-18` on the Linux box.
# The matching llvm-profdata/llvm-cov are found by tools/coverage-map.sh via
# $LLVM_BIN, then $PATH, then `xcrun`.
COV_BUILD_DIR := build-cov
COV_TARGET    := cpplet-cov
COV_PROBE     := rule-probe-cov
COV_CXX       ?= clang++
# -O1 (not -O2): keeps the instrumented build near the measured 29 s while
# still giving usable line mappings.
COV_CXXFLAGS  ?= -std=c++17 -O1 -fprofile-instr-generate -fcoverage-mapping
COV_OBJS      := $(patsubst $(SRC_DIR)/%.cpp,$(COV_BUILD_DIR)/%.o,$(SRCS))
COV_PROBE_OBJ := $(COV_BUILD_DIR)/tools/rule-probe.o
COV_DEPS      := $(COV_OBJS:.o=.d) $(COV_PROBE_OBJ:.o=.d)

.PHONY: coverage
# rule-probe too: tests/unit/rule_probe/ runs the probe, not cpplet, and a
# test that produces no .profraw would silently contribute nothing to the map.
coverage: $(COV_TARGET) $(COV_PROBE) $(COV_BUILD_DIR)/commit.txt

# The provenance stamp. A coverage map's line numbers are only meaningful in
# the coordinates of the commit the INSTRUMENTED BINARY was built from, and
# a `git pull` between `make coverage` and `tools/coverage-map.sh` leaves no
# other trace. `-dirty` is part of the stamp because a map built from an
# uncommitted tree matches no commit at all. Written last (order-only on the
# binaries) so a failed build never leaves a stamp claiming success.
$(COV_BUILD_DIR)/commit.txt: $(COV_TARGET) $(COV_PROBE)
	@mkdir -p $(dir $@)
	@printf '%s%s\n' "$$(git rev-parse HEAD)" \
	  "$$(git diff --quiet HEAD -- src/ tools/ || echo -dirty)" > $@
	@echo "  STAMP $@ = $$(cat $@)"

$(COV_TARGET): $(COV_OBJS)
	@echo "  LINK $@"
	$(Q)$(COV_CXX) $(LDFLAGS) -fprofile-instr-generate -o $@ $^

$(COV_PROBE): $(COV_PROBE_OBJ) $(filter-out $(COV_BUILD_DIR)/main.o,$(COV_OBJS))
	@echo "  LINK $@"
	$(Q)$(COV_CXX) $(LDFLAGS) -fprofile-instr-generate -o $@ $^

$(COV_BUILD_DIR)/tools/%.o: tools/%.cpp
	@mkdir -p $(dir $@)
	@echo "  CXX  [cov] $<"
	$(Q)$(COV_CXX) $(CPPFLAGS) $(COV_CXXFLAGS) -MMD -MP -c -o $@ $<

$(COV_BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp
	@mkdir -p $(dir $@)
	@echo "  CXX  [cov] $<"
	$(Q)$(COV_CXX) $(CPPFLAGS) $(COV_CXXFLAGS) -MMD -MP -c -o $@ $<

-include $(COV_DEPS)

.PHONY: coverage-clean
coverage-clean:
	rm -rf $(COV_BUILD_DIR) $(COV_TARGET) $(COV_PROBE)

# ---- the build that watches its own memory (#3549) -------------------------
# cpplet, its probe and its harness with the address sanitizer, in build-asan/, for tools/memory-check.sh. A build by g++
# reads a freed block without a sign, because the bytes are still there: 600 unit tests did for months.
ASAN_BUILD_DIR := build-asan
ASAN_CXXFLAGS  ?= -std=c++17 -O1 -g1 -fno-omit-frame-pointer -fsanitize=address -fsanitize-recover=address
ASAN_BINARIES  := cpplet-asan rule-probe-asan cpplet-test-asan
ASAN_OBJS      := $(patsubst $(SRC_DIR)/%.cpp,$(ASAN_BUILD_DIR)/%.o,$(SRCS))
ASAN_LIB_OBJS  := $(filter-out $(ASAN_BUILD_DIR)/main.o,$(ASAN_OBJS))

.PHONY: asan asan-clean
asan: $(ASAN_BINARIES)

cpplet-asan:      $(ASAN_OBJS)
rule-probe-asan:  $(ASAN_BUILD_DIR)/tools/rule-probe.o $(ASAN_LIB_OBJS)
cpplet-test-asan: $(ASAN_BUILD_DIR)/tools/cpplet-test.o $(ASAN_LIB_OBJS)
$(ASAN_BINARIES):
	@echo "  LINK $@"
	$(Q)$(CXX) $(LDFLAGS) -fsanitize=address -o $@ $^

$(ASAN_BUILD_DIR)/tools/%.o: tools/%.cpp
	@mkdir -p $(dir $@)
	@echo "  CXX  [asan] $<"
	$(Q)$(CXX) $(CPPFLAGS) $(ASAN_CXXFLAGS) -MMD -MP -c -o $@ $<

$(ASAN_BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp
	@mkdir -p $(dir $@)
	@echo "  CXX  [asan] $<"
	$(Q)$(CXX) $(CPPFLAGS) $(ASAN_CXXFLAGS) -MMD -MP -c -o $@ $<

-include $(ASAN_OBJS:.o=.d) $(ASAN_BUILD_DIR)/tools/rule-probe.d $(ASAN_BUILD_DIR)/tools/cpplet-test.d

asan-clean:
	rm -rf $(ASAN_BUILD_DIR) $(ASAN_BINARIES)
