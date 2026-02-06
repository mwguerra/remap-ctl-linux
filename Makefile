CC      ?= gcc
CFLAGS  ?= -Wall -Wextra -O2
TARGET   = remap-ctl
SOURCES  = remap-ctl.c cJSON.c
PREFIX  ?= /usr/local

.PHONY: all clean install uninstall

all: $(TARGET)

$(TARGET): $(SOURCES) cJSON.h
	$(CC) $(CFLAGS) -o $@ $(SOURCES) -lm

clean:
	rm -f $(TARGET)

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET)
