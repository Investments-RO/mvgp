CC = cc
CFLAGS = -O2 -Wall -Wextra
NATIVE = ../worker/native
PACKAGES = json-c openssl
CPPFLAGS += -I$(NATIVE) $(shell pkg-config --cflags $(PACKAGES))
LDLIBS += $(shell pkg-config --libs $(PACKAGES)) -lm
SOURCES = mvgp-prepare.c market-archive.c $(NATIVE)/mgen1-json.c

mvgp-prepare: $(SOURCES) market-archive.h $(wildcard $(NATIVE)/*.h)
	$(CC) -std=c17 $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) $(LDLIBS) -o $@
