-include local.mk

PORTS := iperf1nh

HOST_CC ?= cc
HOST_CFLAGS ?= -O2 -Wall -Wextra -Werror
HOST_LDFLAGS ?=
KB11_CC ?= kb11cc
KB11_CFLAGS ?= -O -lto
KB11_LDFLAGS ?= -i
KB11_BFLAG := $(if $(KB11_PASSES),-B$(KB11_PASSES),$(if $(findstring /,$(KB11_CC)),-B$(dir $(KB11_CC)),))

BUILD := build
HOST_DIR := $(BUILD)/host
PDP11_DIR := $(BUILD)/pdp11

.PHONY: all host pdp11 check dist clean help

all: host pdp11

help:
	@echo "Targets:"
	@echo "  make host     Build native host binaries in $(HOST_DIR)/"
	@echo "  make pdp11    Cross-compile 2.11BSD binaries in $(PDP11_DIR)/ (requires KB11_ROOT)"
	@echo "  make check    Run host and neokb11-exec tests"
	@echo "  make dist     Create 2.11BSD-compatible $(BUILD)/ports.tar"
	@echo "  make clean    Remove $(BUILD)/ and build artifacts in ports/"

host:
	@mkdir -p $(HOST_DIR)
	@for p in $(PORTS); do \
		$(MAKE) -C ports/$$p clean >/dev/null && \
		$(MAKE) -C ports/$$p CC="$(HOST_CC)" CFLAGS="$(HOST_CFLAGS)" LDFLAGS="$(HOST_LDFLAGS)" && \
		cp ports/$$p/$$p $(HOST_DIR)/$$p && \
		$(MAKE) -C ports/$$p clean >/dev/null || exit 1; \
	done

pdp11:
	@if [ -z "$(KB11_ROOT)" ]; then \
		echo "KB11_ROOT is not set (path to 2.11BSD root tree)" >&2; \
		exit 1; \
	fi
	@mkdir -p $(PDP11_DIR)
	@for p in $(PORTS); do \
		$(MAKE) -C ports/$$p clean >/dev/null && \
		KB11_ROOT="$(KB11_ROOT)" $(MAKE) -C ports/$$p CC="$(KB11_CC)" CFLAGS="$(KB11_BFLAG) $(KB11_CFLAGS)" LDFLAGS="$(KB11_LDFLAGS)" && \
		cp ports/$$p/$$p $(PDP11_DIR)/$$p && \
		$(MAKE) -C ports/$$p clean >/dev/null || exit 1; \
	done

check: host
	@for p in $(PORTS); do \
		if [ -f ports/$$p/test.py ]; then \
			echo "==> testing $$p"; \
			HOST_BIN="$(CURDIR)/$(HOST_DIR)/$$p" \
			PDP11_BIN="$(CURDIR)/$(PDP11_DIR)/$$p" \
			KB11_ROOT="$(KB11_ROOT)" \
			KB11_EXEC="$(KB11_EXEC)" \
			python3 ports/$$p/test.py || exit 1; \
		fi; \
	done

dist:
	@mkdir -p $(BUILD)
	@for p in $(PORTS); do $(MAKE) -C ports/$$p clean >/dev/null; done
	tar --format=v7 --exclude='test.py' --exclude='__pycache__' -cf $(BUILD)/ports.tar -C ports $(PORTS)
	@ls -lh $(BUILD)/ports.tar

clean:
	rm -rf $(BUILD)
	@for p in $(PORTS); do $(MAKE) -C ports/$$p clean >/dev/null; done
