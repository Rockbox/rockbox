CFLAGS = -Wall
LIBS = -lmtp
OUTPUT = sendfirm
EXTRA_CFLAGS = $(shell printf \
	'\#include <libmtp.h>\nlibmtp version: LIBMTP_VERSION\n' | \
	$(CC) -E -P - -o - | grep -q '^libmtp version: 0\.2' && echo '-DOLDMTP')

all: $(OUTPUT)

$(OUTPUT): sendfirm.c
	$(CC) $(EXTRA_CFLAGS) $(CFLAGS) -o $(OUTPUT) sendfirm.c $(LIBS)

$(OUTPUT).exe: sendfirm_win.c
	$(CC) $(CFLAGS) -o $(OUTPUT).exe sendfirm_win.c MTP_DLL.dll

# Zen Vision:M flasher for Windows, through the system's own MTP driver
zvmflash_win.exe: zvmflash_win.c
	$(CC) $(CFLAGS) -o zvmflash_win.exe zvmflash_win.c \
		-lole32 -loleaut32 -luuid -lbcrypt

clean:
	rm -f $(OUTPUT) $(OUTPUT).exe zvmflash_win.exe
