CC ?= cc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -Werror
GUI_CFLAGS := $(shell pkg-config --cflags sdl2 libavformat libavcodec libavutil libswscale 2>/dev/null)
GUI_LIBS := $(shell pkg-config --libs sdl2 libavformat libavcodec libavutil libswscale 2>/dev/null)

all: kamera

kamera: kamera.c
	$(CC) $(CFLAGS) -o $@ $<

gui: kamera-gui

kamera-gui: kamera_gui.c sha256.h
	$(CC) $(CFLAGS) $(GUI_CFLAGS) -o $@ $< $(GUI_LIBS)

clean:
	rm -f kamera kamera-gui

.PHONY: all gui clean
