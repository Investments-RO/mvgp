CC = cc
CFLAGS = -O2 -Wall -Wextra
NATIVE = ../worker/native
CPPFLAGS += -I$(NATIVE)
LDLIBS += -ljson-c -lcrypto

mvgp-install: mvgp-install.c $(NATIVE)/mgen-archive-wire.h $(NATIVE)/mgen-hints-wire.h $(NATIVE)/mgen-engine.h
	$(CC) -std=c17 $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) $(LDLIBS) -o $@
