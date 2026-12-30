ifndef V
SILENT = @
endif

all: bin2c

bin2c: bin2c.c
	@echo CC $<
	$(SILENT)$(CC) $(CFLAGS) -o bin2c bin2c.c

clean:
	$(RM) bin2c
