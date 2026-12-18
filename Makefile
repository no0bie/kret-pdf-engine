CC ?= cc
AR ?= ar

UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

ifeq ($(UNAME_M),arm64)
  ARCH_FLAGS ?= -mcpu=native
else ifeq ($(UNAME_M),aarch64)
  ARCH_FLAGS ?= -mcpu=native
else
  ARCH_FLAGS ?= -march=native
endif

PLATFORM_DEFS :=
SHARED_EXT := so
SHARED_FLAG := -shared
ifeq ($(UNAME_S),Darwin)
  PLATFORM_DEFS := -D_DARWIN_C_SOURCE
  SHARED_EXT := dylib
  SHARED_FLAG := -dynamiclib
endif

CFLAGS ?= -std=c11 -O3 $(ARCH_FLAGS) -ffast-math -fno-finite-math-only $(PLATFORM_DEFS) -Wall -Wextra -fPIC -Iinclude -Isrc -Ithird_party
LDFLAGS ?= -lz -lm -lpthread

FREETYPE ?= $(shell pkg-config --exists freetype2 2>/dev/null && echo 1)
ifeq ($(FREETYPE),1)
  CPPFLAGS += -DBP_HAVE_FREETYPE $(shell pkg-config --cflags freetype2)
  LDLIBS += $(shell pkg-config --libs freetype2)
endif
BUILD_DIR ?= build
SRCS := src/bp_stream.c src/bp_par_flate.c src/bp_pdf.c src/bp_ps.c src/bp_mesh_pat.c src/bp_rast.c src/bp_render.c
SRCS += src/bp_font.c src/bp_cmap.c src/bp_widths.c src/bp_encoding.c src/bp_embedded.c
OBJS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))

.PHONY: all static shared clean

all: static shared

static: $(BUILD_DIR)/libkret_pdf_engine.a
shared: $(BUILD_DIR)/libkret_pdf_engine.$(SHARED_EXT)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c include/kret_pdf_engine.h $(wildcard src/*.h) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/libkret_pdf_engine.a: $(OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/libkret_pdf_engine.$(SHARED_EXT): $(OBJS)
	$(CC) $(SHARED_FLAG) $(OBJS) $(LDFLAGS) $(LDLIBS) -o $@

clean:
	rm -rf $(BUILD_DIR)
