# Build/test/lint entry points for humans, editors (nvim :make), coding agents,
# and CI (V=1). scripts/check.py runs them and documents its output modes.

BUILD_DIR ?= build
V ?=

.PHONY: all tests lint install symlink clean

all:
	@BUILD_DIR='$(BUILD_DIR)' V='$(V)' scripts/check.py build

tests:
	@BUILD_DIR='$(BUILD_DIR)' V='$(V)' scripts/check.py test

lint:
	@BUILD_DIR='$(BUILD_DIR)' V='$(V)' scripts/check.py lint

install: all
	meson install -C $(BUILD_DIR)

# hax resolves subagent `hax` invocations through PATH, so development is nicest
# with the dev binary linked there; the symlink tracks every rebuild.
symlink: all
	@mkdir -p "$(HOME)/.local/bin"; \
	target="$$(cd "$(BUILD_DIR)" && pwd)/hax"; \
	link="$(HOME)/.local/bin/hax"; \
	ln -sf "$$target" "$$link" && echo "$$link -> $$target"

clean:
	rm -rf $(BUILD_DIR)
