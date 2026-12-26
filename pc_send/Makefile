CC ?= gcc
WINCC ?= x86_64-w64-mingw32-gcc
WINDRES ?= x86_64-w64-mingw32-windres

CFLAGS ?= -O3 -Wall -Wextra -std=c11 -pthread -I.
LINUX_LIBS = -lpulse -lm -pthread
WIN_LIBS = -lws2_32 -lole32 -lwinmm -luuid -ladvapi32 -lm

LINUX_TARGET = rpi_streamer_linux
WIN_TARGET = rpi_streamer_windows.exe

all: $(LINUX_TARGET)

$(LINUX_TARGET): pc_sender_linux.c pc_protocol.h
	$(CC) $(CFLAGS) -s pc_sender_linux.c -o $(LINUX_TARGET) $(LINUX_LIBS)

windows: pc_sender_windows.c pc_protocol.h app.rc app.manifest
	$(WINDRES) app.rc -O coff -o app.res.o
	$(WINCC) -O3 -Wall -Wextra -std=c11 -static -s -I. pc_sender_windows.c app.res.o -o $(WIN_TARGET) $(WIN_LIBS)
	rm -f app.res.o

clean:
	rm -f $(LINUX_TARGET) $(WIN_TARGET) app.res.o

.PHONY: all windows clean
