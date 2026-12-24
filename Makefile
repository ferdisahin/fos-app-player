# Builds inside a container of Debian 13 for arm64, see Dockerfile.
CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror
FLAGS = -std=gnu11 $(shell pkg-config --cflags libavformat libavcodec libavutil dvdread libbluray libcdio)
# FOS TV has FFmpeg and libbluray. libdvdread (see dvd_input.c) and libcdio come with the program.
LIBS = $(shell pkg-config --libs libavformat libavcodec libavutil libbluray) -l:libdvdread.a -l:libcdio.a -lm
FILES = source.c dvd.c dvd_input.c bluray.c audio.c remux.c

app: main.c $(FILES) backend.h source.h
	$(CC) $(CFLAGS) $(FLAGS) -o $@ main.c $(FILES) $(LIBS)

test: app
	python3 -I test/run.py $(CURDIR)

clean:
	rm -rf app build

.PHONY: test clean
