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

BUILD_DIR ?= build
PLATFORM_DEFS :=
SHARED_NAME := libkret_pdf_engine.so
SHARED_FLAG := -shared
# OpenSSL libcrypto (3.0+) is required for PDF password decryption (RC4-128
# and AES-128 through EVP). Keep it in SYS_LIBS so override CFLAGS cannot drop it.
CRYPTO_CFLAGS := $(shell pkg-config --cflags libcrypto 2>/dev/null)
CRYPTO_LIBS := $(shell pkg-config --libs libcrypto 2>/dev/null)
ifeq ($(UNAME_S),Darwin)
  ifeq ($(strip $(CRYPTO_LIBS)),)
    OPENSSL_PREFIX := $(shell brew --prefix openssl@3 2>/dev/null)
    ifneq ($(strip $(OPENSSL_PREFIX)),)
      CRYPTO_CFLAGS := -I$(OPENSSL_PREFIX)/include
      CRYPTO_LIBS := -L$(OPENSSL_PREFIX)/lib -lcrypto
    endif
  endif
endif
ifeq ($(strip $(CRYPTO_LIBS)),)
  CRYPTO_LIBS := -lcrypto
endif
SYS_LIBS := -lz -lm -lpthread $(CRYPTO_LIBS)
ifeq ($(UNAME_S),Darwin)
  PLATFORM_DEFS := -D_DARWIN_C_SOURCE
  SHARED_NAME := libkret_pdf_engine.dylib
  SHARED_FLAG := -dynamiclib
  SYS_LIBS := -lz -lm $(CRYPTO_LIBS)
endif
CPPFLAGS += $(CRYPTO_CFLAGS)
ifneq (,$(filter MINGW% MSYS% CYGWIN%,$(UNAME_S)))
  SHARED_NAME := libkret_pdf_engine.dll
  SHARED_FLAG := -shared -Wl,--out-implib,$(BUILD_DIR)/libkret_pdf_engine.dll.a -Wl,--export-all-symbols
endif

# CFLAGS/LDFLAGS/LDLIBS are user-overridable. Language, include, PIC and the
# required system libraries stay in REQUIRED_CFLAGS/SYS_LIBS so an override
# such as CFLAGS=-O2 from a distro or packager does not break the build.
CFLAGS ?= -O3 $(ARCH_FLAGS) -ffast-math -fno-finite-math-only
REQUIRED_CFLAGS := -std=c11 $(PLATFORM_DEFS) -Wall -Wextra -fPIC -Iinclude -Isrc -Ithird_party
ALL_CFLAGS = $(REQUIRED_CFLAGS) $(CFLAGS)
LDFLAGS ?=
OPT_LIBS :=

FREETYPE ?= $(shell pkg-config --exists freetype2 2>/dev/null && echo 1)
ifeq ($(FREETYPE),1)
  CPPFLAGS += -DBP_HAVE_FREETYPE $(shell pkg-config --cflags freetype2)
  OPT_LIBS += $(shell pkg-config --libs freetype2)
else
  # No FreeType: standalone CFF/Type 1/stb_truetype embedded outlines.
  CPPFLAGS += -DBP_HAVE_STANDALONE_CFF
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
LIBJPEG ?= $(shell pkg-config --exists libjpeg 2>/dev/null && echo 1)
ifeq ($(OPENJPEG),1)
  OPENJPEG_CFLAGS ?= $(shell pkg-config --cflags libopenjp2 2>/dev/null)
  OPENJPEG_LIBS ?= $(shell pkg-config --libs libopenjp2 2>/dev/null || echo -lopenjp2)
  CPPFLAGS += -DBP_HAVE_OPENJPEG $(OPENJPEG_CFLAGS)
  OPT_LIBS += $(OPENJPEG_LIBS)
endif
ifeq ($(JBIG2DEC),1)
  JBIG2DEC_CFLAGS ?= $(shell pkg-config --cflags jbig2dec 2>/dev/null)
  JBIG2DEC_LIBS ?= $(shell pkg-config --libs jbig2dec 2>/dev/null || echo -ljbig2dec)
  CPPFLAGS += -DBP_HAVE_JBIG2DEC $(JBIG2DEC_CFLAGS)
  OPT_LIBS += $(JBIG2DEC_LIBS)
endif
ifeq ($(LCMS2),1)
  LCMS2_CFLAGS ?= $(shell pkg-config --cflags lcms2 2>/dev/null)
  LCMS2_LIBS ?= $(shell pkg-config --libs lcms2 2>/dev/null || echo -llcms2)
  CPPFLAGS += -DBP_HAVE_LCMS2 $(LCMS2_CFLAGS)
  OPT_LIBS += $(LCMS2_LIBS)
endif
ifeq ($(LIBJPEG),1)
  LIBJPEG_CFLAGS ?= $(shell pkg-config --cflags libjpeg 2>/dev/null)
  LIBJPEG_LIBS ?= $(shell pkg-config --libs libjpeg 2>/dev/null || echo -ljpeg)
  CPPFLAGS += -DBP_HAVE_LIBJPEG $(LIBJPEG_CFLAGS)
  OPT_LIBS += $(LIBJPEG_LIBS)
endif

SRCS := src/bp_stream.c src/bp_par_flate.c src/bp_pool.c src/bp_pdf.c src/bp_ps.c src/bp_mesh_pat.c src/bp_rast.c src/bp_render.c
SRCS += src/bp_font.c src/bp_cmap.c src/bp_widths.c src/bp_encoding.c src/bp_embedded.c
SRCS += src/bp_cff.c src/bp_type1.c
SRCS += src/bp_cidmap.c src/bp_jpx.c src/bp_fax.c src/bp_jbig2.c src/bp_layout.c
SRCS += src/bp_docfonts.c src/bp_pagecache.c src/bp_prefetch.c src/bp_icc.c
SRCS += src/bp_dlist.c src/bp_crypt.c src/bp_save.c src/bp_form.c src/bp_sig.c
OBJS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))

.PHONY: all static shared clean

all: static shared

static: $(BUILD_DIR)/libkret_pdf_engine.a
shared: $(BUILD_DIR)/$(SHARED_NAME)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c include/kret_pdf_engine.h $(wildcard src/*.h) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/libkret_pdf_engine.a: $(OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/$(SHARED_NAME): $(OBJS)
	$(CC) $(SHARED_FLAG) $(OBJS) $(LDFLAGS) $(LDLIBS) $(OPT_LIBS) $(SYS_LIBS) -o $@

clean:
	rm -rf $(BUILD_DIR)
