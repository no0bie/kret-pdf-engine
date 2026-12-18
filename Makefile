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

# Optional codecs and colour management. Each defaults to 1 when pkg-config
# finds the library; pass OPENJPEG=0 / JBIG2DEC=0 / LCMS2=0 to drop it, or =1
# with OPENJPEG_{CFLAGS,LIBS} / JBIG2DEC_{CFLAGS,LIBS} / LCMS2_{CFLAGS,LIBS}
# set by hand on systems without pkg-config. TIFF needs no toggle: bp_fax.c
# carries its own CCITT G3/G4 decoder and bp_jbig2.c / bp_jpx.c their own
# decoders, so no external TIFF library is linked.
OPENJPEG ?= $(shell pkg-config --exists libopenjp2 2>/dev/null && echo 1)
JBIG2DEC ?= $(shell pkg-config --exists jbig2dec 2>/dev/null && echo 1)
LCMS2 ?= $(shell pkg-config --exists lcms2 2>/dev/null && echo 1)
ifeq ($(OPENJPEG),1)
  OPENJPEG_CFLAGS ?= $(shell pkg-config --cflags libopenjp2 2>/dev/null)
  OPENJPEG_LIBS ?= $(shell pkg-config --libs libopenjp2 2>/dev/null || echo -lopenjp2)
  CPPFLAGS += -DBP_HAVE_OPENJPEG $(OPENJPEG_CFLAGS)
  LDLIBS += $(OPENJPEG_LIBS)
endif
ifeq ($(JBIG2DEC),1)
  JBIG2DEC_CFLAGS ?= $(shell pkg-config --cflags jbig2dec 2>/dev/null)
  JBIG2DEC_LIBS ?= $(shell pkg-config --libs jbig2dec 2>/dev/null || echo -ljbig2dec)
  CPPFLAGS += -DBP_HAVE_JBIG2DEC $(JBIG2DEC_CFLAGS)
  LDLIBS += $(JBIG2DEC_LIBS)
endif
ifeq ($(LCMS2),1)
  LCMS2_CFLAGS ?= $(shell pkg-config --cflags lcms2 2>/dev/null)
  LCMS2_LIBS ?= $(shell pkg-config --libs lcms2 2>/dev/null || echo -llcms2)
  CPPFLAGS += -DBP_HAVE_LCMS2 $(LCMS2_CFLAGS)
  LDLIBS += $(LCMS2_LIBS)
endif

BUILD_DIR ?= build
SRCS := src/bp_stream.c src/bp_par_flate.c src/bp_pdf.c src/bp_ps.c src/bp_mesh_pat.c src/bp_rast.c src/bp_render.c
SRCS += src/bp_font.c src/bp_cmap.c src/bp_widths.c src/bp_encoding.c src/bp_embedded.c
SRCS += src/bp_cidmap.c src/bp_jpx.c src/bp_fax.c src/bp_jbig2.c src/bp_layout.c
SRCS += src/bp_docfonts.c src/bp_pagecache.c src/bp_icc.c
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
