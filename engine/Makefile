CC ?= $(CURDIR)/../.tools/zig/zig cc
AR ?= $(CURDIR)/../.tools/zig/zig ar
CFLAGS ?= -std=c11 -O3 -march=native -ffast-math -fno-finite-math-only -DBP_USE_ZLIB_NG -Wall -Wextra -Iinclude -I../arena/medir/adaptadores
LDFLAGS ?= -lz-ng -lm -lpthread

BUILD_DIR = build
SRCS = src/bp_stream.c src/bp_pdf.c src/bp_ps.c src/bp_mesh_pat.c src/bp_rast.c src/bp_render.c
OBJS = $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))

.PHONY: all clean shared arena

all: $(BUILD_DIR)/bestpdf_arena $(BUILD_DIR)/libbestpdf.so

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c include/bestpdf.h src/bp_internal.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -fPIC -c $< -o $@

$(BUILD_DIR)/libbestpdf.a: $(OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/libbestpdf.so: $(OBJS)
	$(CC) -shared $(OBJS) $(LDFLAGS) -o $@

$(BUILD_DIR)/bestpdf_arena: src/bestpdf_arena.c $(BUILD_DIR)/libbestpdf.a
	$(CC) $(CFLAGS) src/bestpdf_arena.c $(BUILD_DIR)/libbestpdf.a $(LDFLAGS) -o $@

clean:
	rm -rf $(BUILD_DIR)
