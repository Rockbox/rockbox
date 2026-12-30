CFLAGS = -Wall

ifeq ($(findstring CYGWIN,$(shell uname)),CYGWIN)
OUTPUT=arm_disass.exe
CFLAGS+=-mno-cygwin
else
OUTPUT=arm_disass
endif

STRIP ?= strip

all: $(OUTPUT)

$(OUTPUT): main.c disasm_arm.c
	$(CC) $(CFLAGS) -o arm_disass main.c disasm_arm.c
	$(STRIP) $(OUTPUT)

arm_disass.exe: main.c disasm_arm.c
	$(CC) $(CFLAGS) -o arm_disass.exe main.c disasm_arm.c
	$(STRIP) arm_disass.exe

clean:
	rm -f arm_disass main.o disasm_arm.o
