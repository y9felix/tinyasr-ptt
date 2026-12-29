.POSIX:

CC          = cc
TINYASR_DIR = ../tinyasr
CFLAGS      = -std=c99 -pedantic -Wall -Wextra -O2 -I$(TINYASR_DIR)/include
LDFLAGS     = $(TINYASR_DIR)/target/release/libtinyasr.a -lpthread -ldl -lm
PREFIX      = $(HOME)/.local

tinyasr-ptt: tinyasr_ptt.c $(TINYASR_DIR)/target/release/libtinyasr.a
	$(CC) $(CFLAGS) -o $@ tinyasr_ptt.c $(LDFLAGS)

install: tinyasr-ptt
	install -Dm755 tinyasr-ptt $(PREFIX)/bin/tinyasr-ptt

clean:
	rm -f tinyasr-ptt
