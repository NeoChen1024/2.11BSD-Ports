CC = cc
CFLAGS = -O
LDFLAGS = -i
PREFIX = /usr/local
BINDIR = $(PREFIX)/bin
MANDIR = $(PREFIX)/man/man1

PROG = iperf1nh
OBJS = iperf1nh.o

all: $(PROG)

$(PROG): $(OBJS)
	$(CC) $(CFLAGS) -o $(PROG) $(OBJS) $(LDFLAGS)

.c.o:
	$(CC) $(CFLAGS) -c $<

install: $(PROG)
	cp $(PROG) $(BINDIR)/$(PROG)
	chmod 755 $(BINDIR)/$(PROG)
	cp $(PROG).1 $(MANDIR)/$(PROG).1
	chmod 644 $(MANDIR)/$(PROG).1

clean:
	rm -f $(PROG) $(OBJS) $(PROG).kdbg
