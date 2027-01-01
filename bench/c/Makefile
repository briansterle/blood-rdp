OUT ?= ../build
CFLAGS = -O2 -g -Wall -Wextra -Wno-sign-compare $(shell pkg-config --cflags freetype2)
LIBS = $(shell pkg-config --libs freetype2 x11 xext xtst) -lm

all: $(OUT)/show $(OUT)/probe $(OUT)/watch
$(OUT)/%: %.c scene.c scene.h util.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< scene.c $(LIBS)
