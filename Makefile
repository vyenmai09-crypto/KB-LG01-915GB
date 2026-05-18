# Makefile for tx_sensor (E22-900M22S LoRa over CH347 USB-SPI on Raspberry Pi 5)

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L
LDLIBS  ?= -lgpiod

PREFIX  ?= /usr/local
BIN     := tx_sensor
SRC     := tx_sensor.c

.PHONY: all clean install uninstall test rx tx

all: $(BIN)

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f $(BIN)

install: $(BIN)
	install -m 0755 $(BIN) $(PREFIX)/bin/$(BIN)

uninstall:
	rm -f $(PREFIX)/bin/$(BIN)

# Quick smoke tests.
tx: $(BIN)
	./$(BIN) tx 0x1234 26.7 55.5 3850 0x07

rx: $(BIN)
	./$(BIN) rx
