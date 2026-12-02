BUILD_DIR ?= build
BUILD_TYPE ?= Release
BUILD_TESTS ?= OFF
PREFIX ?= /usr
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)

.PHONY: all configure build test install install-user clean help

all: build

configure:
	cmake -S . -B "$(BUILD_DIR)" \
		-DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" \
		-DCMAKE_INSTALL_PREFIX="$(PREFIX)" \
		-DPACMKR_BUILD_TESTS="$(BUILD_TESTS)"

build: configure
	cmake --build "$(BUILD_DIR)" --parallel "$(JOBS)"

test: BUILD_TESTS=ON
test: build
	ctest --test-dir "$(BUILD_DIR)" --output-on-failure

install: build
	install -d "$(PREFIX)/bin"
	ln -sfnT "$(abspath $(BUILD_DIR))/pacmkr" "$(PREFIX)/bin/pacmkr"

install-user:
	$(MAKE) install PREFIX="$(HOME)/.local"

clean:
	cmake -E remove_directory "$(BUILD_DIR)"

help:
	@echo "pacmkr build targets"
	@echo "  make              Build CLI tools"
	@echo "  make test         Build and run tests"
	@echo "  make install      Symlink build executable under PREFIX (default: /usr)"
	@echo "  make install-user Symlink under ~/.local without root"
	@echo "  make clean        Remove BUILD_DIR"
	@echo ""
	@echo "Options: BUILD_TYPE=Debug PREFIX=/usr BUILD_DIR=build"
