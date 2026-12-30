# This contains the file to upload
ROMFILE=player.rom

ifndef VERSION
VERSION=$(shell ../../tools/version.sh ../../)
endif

CFLAGS=-Wall -W -I/usr/local/include -DVERSION=\"$(VERSION)\"

ifeq ($(findstring CYGWIN,$(shell uname)),CYGWIN)
OUTPUT=tcctool.exe
CFLAGS+=-mno-cygwin
else
OUTPUT=tcctool
endif

LIBS = -lusb
WINLIBS = -I libusb-win32-device-bin-0.1.12.1/include libusb-win32-device-bin-0.1.12.1/lib/dynamic/libusb_dyn.c

STRIP ?= strip

all: $(OUTPUT)

tcctool: tcctool.c
	$(CC) $(CFLAGS) $(LIBS) -o tcctool tcctool.c
	$(STRIP) tcctool

tcctool.exe:  tcctool.c
	$(CC) $(CFLAGS) $(WINLIBS) -o tcctool.exe tcctool.c
	$(STRIP) tcctool.exe

clean:
	rm -f tcctool.exe tcctool
