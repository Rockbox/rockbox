CFLAGS=-Wall -W -DWITH_BOOTOBJS -I../../../tools

ifeq ($(findstring CYGWIN,$(shell uname)),CYGWIN)
OUTPUT=beastpatcher.exe
CFLAGS+=-mno-cygwin
else
OUTPUT=beastpatcher
endif

STRIP ?= strip

LIBS := -lmtp
ifdef STATIC
LIBS := -Wl,-Bstatic $(LIBS) -Wl,-Bdynamic
endif
CFLAGS += $(shell printf \
	'\#include <libmtp.h>\nlibmtp version: LIBMTP_VERSION\n' | \
	gcc -E -P - -o - | grep -q '^libmtp version: 0\.2' && echo '-DOLDMTP')
CFLAGS += $(shell printf \
	'\#include <libmtp.h>\nlibmtp version: LIBMTP_VERSION\n' | \
	gcc -E -P - -o - | grep -q '^libmtp version: 0\.2\.[0-5]' && echo '-DREALLYOLDMTP')

WINLIBS = ../MTP_DLL.dll

NATIVECC = gcc

all: $(OUTPUT)

SOURCES = beastpatcher.c bootimg.c mknkboot.c md5.c main.c
HEADERS = beastpatcher.h mtp_common.h bootimg.h mknkboot.h md5.h
OBJS    = beastpatcher.o bootimg.o mknkboot.o md5.o main.o mtp_libmtp.o
MTPSRCS_W32 = mtp_win32.c
MTPSRCS_MTP = mtp_libmtp.c

beastpatcher: $(SOURCES) $(HEADERS) $(MTPSRCS_MTP)
	$(CC) $(CFLAGS) -DBEASTPATCHER -o beastpatcher $(SOURCES) $(MTPSRCS_MTP) $(LIBS)
	$(STRIP) beastpatcher

beastpatcher.exe: $(SOURCES) $(HEADERS) $(MTPSRCS_W32) $(WINLIBS)
	$(CC) $(CFLAGS) -DBEASTPATCHER -o beastpatcher.exe $(SOURCES) $(MTPSRCS_W32) $(WINLIBS)
	$(STRIP) beastpatcher.exe

bin2c: ../../tools/bin2c.c
	$(NATIVECC) $(CFLAGS) -o bin2c ../../tools/bin2c.c

bootimg.c: bootloader.bin bin2c
	./bin2c bootloader.bin bootimg

bootimg.h: bootimg.c

mknkboot: mknkboot.c md5.c
	$(SILENT)$(NATIVECC) $(CFLAGS) $+ -o $@
clean:
	rm -f beastpatcher.exe beastpatcher bin2c bootimg.c bootimg.h mknkboot *~ *.o beastpatcher.dmg
