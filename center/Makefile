CC = cc
CFLAGS = -O2 -Wall -Wextra
NATIVE = ../worker/native
PACKAGES = json-c libevent openssl sqlite3 zlib
CPPFLAGS += -I$(NATIVE) $(shell pkg-config --cflags $(PACKAGES))
LDLIBS += $(shell pkg-config --libs $(PACKAGES)) -lm
SOURCES = center.c center-config.c center-store.c mgen-hints-main.c mgen-hints-core.c mgen-hints-archive.c $(NATIVE)/mgen1-json.c

mvgp-center: $(SOURCES) $(wildcard *.h) $(wildcard $(NATIVE)/*.h)
	$(CC) -std=c17 -pthread $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) $(LDLIBS) -o $@
