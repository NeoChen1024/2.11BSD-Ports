CC = cc
CFLAGS = -O
CPPFLAGS = -I/usr/local/include
LDFLAGS = -i
TMPMEM = -ltmpmem
LIBS = -lm
PREFIX = /usr/local
BINDIR = $(PREFIX)/bin
MANDIR = $(PREFIX)/man/man1

PROG = ecalc
KERN = fp11_div.o
OBJS = ecalc.o $(KERN)

all: $(PROG)

$(PROG): $(OBJS)
	$(CC) $(CFLAGS) -o $(PROG) $(OBJS) $(LDFLAGS) $(TMPMEM) $(LIBS)

.c.o:
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $<

.s.o:
	$(CC) $(CFLAGS) -c $<

ecalc.o: ecalc.c

install: $(PROG)
	cp $(PROG) $(BINDIR)/$(PROG)
	chmod 755 $(BINDIR)/$(PROG)
	cp $(PROG).1 $(MANDIR)/$(PROG).1
	chmod 644 $(MANDIR)/$(PROG).1

clean:
	rm -f $(PROG) ecalc.o fp11_div.o $(PROG).kdbg
