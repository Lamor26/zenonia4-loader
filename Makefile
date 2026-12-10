CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
SRC = main.c apk.c elf.c bionic.c gl.c jni.c font.c audio.c vorbis.c

zenonia4.aarch64: $(SRC) z4.h
	$(CC) $(CFLAGS) -o $@ $(SRC) $$(sdl2-config --cflags --libs) -lz -lm -ldl -lpthread
