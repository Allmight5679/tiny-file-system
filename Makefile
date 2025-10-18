# Makefile for tiny_file_system_chat.c (FUSE3 in-memory FS)

APP := tinyfs
SRC := tiny_file_system_chat.c
CC  := gcc

# Try pkg-config first. If missing, you can set CPPFLAGS/LDFLAGS manually below.
PKG_CFLAGS := $(shell pkg-config --cflags fuse3 2>/dev/null)
PKG_LDLIBS := $(shell pkg-config --libs   fuse3 2>/dev/null)

# Fallbacks (uncomment/edit if pkg-config isn’t found)
# CPPFLAGS += -I/usr/include/fuse3
# LDLIBS   += -lfuse3

CFLAGS   ?= -O2 -Wall -Wextra
CPPFLAGS += $(PKG_CFLAGS)
LDLIBS   += $(PKG_LDLIBS)

# Detect macOS vs Linux for unmount command
UNMOUNT ?= $(shell if command -v fusermount3 >/dev/null; then echo "fusermount3 -u"; \
	            elif command -v fusermount >/dev/null; then echo "fusermount -u"; \
	            else echo "umount"; fi)

# Optional: path to clang-format (only used by `make format`)
CLANG_FORMAT ?= clang-format

.PHONY: all run mount unmount clean format help

all: $(APP)

$(APP): $(SRC)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $< $(LDLIBS)

run: $(APP)
	@echo "Usage: make run MOUNT=./mnt"
	@[ -n "$(MOUNT)" ] || (echo "Set MOUNT=path (e.g., MOUNT=./mnt)"; exit 1)
	mkdir -p "$(MOUNT)"
	./$(APP) "$(MOUNT)" -f

mount: run

unmount:
	@[ -n "$(MOUNT)" ] || (echo "Set MOUNT=path (e.g., MOUNT=./mnt)"; exit 1)
	$(UNMOUNT) "$(MOUNT)"

clean:
	$(RM) $(APP)

format:
	@which $(CLANG_FORMAT) >/dev/null 2>&1 && \
	  $(CLANG_FORMAT) -i $(SRC) || \
	  (echo "clang-format not found; skipping format." && exit 0)

help:
	@echo "Targets:"
	@echo "  all        - build $(APP)"
	@echo "  run        - run foreground (set MOUNT=./mnt)"
	@echo "  unmount    - unmount the MOUNT dir"
	@echo "  clean      - remove binary"
	@echo "  format     - clang-format the source (if available)"
