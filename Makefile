-include local.mk

PORTS := iperf1nh ecalc

HOST_CC ?= cc
HOST_CFLAGS ?= -O2 -Wall -Wextra -Werror
HOST_LDFLAGS ?=
KB11_CC ?= kb11cc
KB11_CFLAGS ?= -O -lto
KB11_LDFLAGS ?= -i
KB11_BFLAG := $(if $(KB11_PASSES),-B$(KB11_PASSES),$(if $(findstring /,$(KB11_CC)),-B$(dir $(KB11_CC)),))
KB11_SRC ?= $(if $(findstring /,$(KB11_CC)),$(if $(wildcard $(dir $(KB11_CC))../src/tmpmem.c),$(abspath $(dir $(KB11_CC))../src),),)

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
	@HOST_TMPMEM=""; HOST_CPPFLAGS=""; \
	if [ -n "$(KB11_SRC)" ] && [ -f "$(KB11_SRC)/tmpmem.c" ]; then \
		$(HOST_CC) $(HOST_CFLAGS) -c "$(KB11_SRC)/tmpmem.c" -o "$(HOST_DIR)/tmpmem.o" || exit 1; \
		HOST_CPPFLAGS="-I$(KB11_SRC)"; \
		HOST_TMPMEM="$(CURDIR)/$(HOST_DIR)/tmpmem.o"; \
	elif [ -f /usr/local/include/tmpmem.h ]; then \
		HOST_CPPFLAGS="-I/usr/local/include"; \
		HOST_TMPMEM="-ltmpmem"; \
	else \
		echo "KB11_SRC is not set (path to kb11cc/src containing tmpmem.h and tmpmem.c)" >&2; \
		exit 1; \
	fi; \
	for p in $(PORTS); do \
		$(MAKE) -C ports/$$p clean >/dev/null && \
		$(MAKE) -C ports/$$p CC="$(HOST_CC)" CFLAGS="$(HOST_CFLAGS)" CPPFLAGS="$$HOST_CPPFLAGS" LDFLAGS="$(HOST_LDFLAGS)" TMPMEM="$$HOST_TMPMEM" KERN= && \
		cp ports/$$p/$$p $(HOST_DIR)/$$p && \
		$(MAKE) -C ports/$$p clean >/dev/null || exit 1; \
	done

pdp11:
	@if [ -z "$(KB11_ROOT)" ]; then \
		echo "KB11_ROOT is not set (path to 2.11BSD root tree)" >&2; \
		exit 1; \
	fi
	@mkdir -p $(PDP11_DIR)
	@PDP11_TMPMEM="-ltmpmem"; PDP11_CPPFLAGS="-I$(KB11_ROOT)/usr/local/include"; \
	if [ -f "$(KB11_ROOT)/usr/lib/libtmpmem.a" ] || [ -f "$(KB11_ROOT)/usr/local/lib/libtmpmem.a" ]; then \
		if [ ! -f "$(KB11_ROOT)/usr/local/include/tmpmem.h" ]; then \
			PDP11_CPPFLAGS=""; \
		fi; \
	elif [ -n "$(KB11_SRC)" ] && [ -f "$(KB11_SRC)/tmpmem.c" ]; then \
		KB11_ROOT="$(KB11_ROOT)" $(KB11_CC) $(KB11_BFLAG) $(KB11_CFLAGS) -c "$(KB11_SRC)/tmpmem.c" -o "$(PDP11_DIR)/tmpmem.o" || exit 1; \
		PDP11_CPPFLAGS="-I$(KB11_SRC)"; \
		PDP11_TMPMEM="$(CURDIR)/$(PDP11_DIR)/tmpmem.o"; \
	else \
		echo "libtmpmem.a is not installed in KB11_ROOT and KB11_SRC is not set" >&2; \
		exit 1; \
	fi; \
	for p in $(PORTS); do \
		$(MAKE) -C ports/$$p clean >/dev/null && \
		KB11_ROOT="$(KB11_ROOT)" $(MAKE) -C ports/$$p CC="$(KB11_CC)" CFLAGS="$(KB11_BFLAG) $(KB11_CFLAGS)" CPPFLAGS="$$PDP11_CPPFLAGS" LDFLAGS="$(KB11_LDFLAGS)" TMPMEM="$$PDP11_TMPMEM" && \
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
