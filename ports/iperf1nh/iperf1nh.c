/*
 * iperf1nh - minimal TCP/UDP throughput and ping-pong RTT benchmark tool
 * for 2.11BSD (kb11cc) and modern Unix hosts.
 *
 * Uses static buffers only (no malloc) and avoids 64-bit integer types
 * (kb11cc maps long long / int64_t to 32 bits; byte and packet totals use
 * double, which gives 56-bit exact integers on PDP-11 D-float and 53-bit
 * on IEEE-754).
 */

#ifndef pdp11
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200112L
#endif

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef pdp11
typedef int socklen_t;
#ifndef SHUT_WR
#define SHUT_WR 1
#endif
int socket(int, int, int);
int bind(int, struct sockaddr *, int);
int listen(int, int);
int accept(int, struct sockaddr *, int *);
int connect(int, struct sockaddr *, int);
int send(int, const void *, int, int);
int recv(int, void *, int, int);
int sendto(int, const void *, int, int, struct sockaddr *, int);
int recvfrom(int, void *, int, int, struct sockaddr *, int *);
int setsockopt(int, int, int, const void *, int);
int getsockopt(int, int, int, void *, int *);
int getsockname(int, struct sockaddr *, int *);
int shutdown(int, int);
int gettimeofday(struct timeval *, struct timezone *);
#endif

#ifndef INADDR_NONE
#define INADDR_NONE 0xffffffffUL
#endif

/* Protocol constants */
#define DEFAULT_PORT   5201
#define DEFAULT_DUR    5
#define PROTO_VER      1

#define MODE_TCP_TX    1   /* client -> server */
#define MODE_TCP_RX    2   /* server -> client */
#define MODE_TCP_BIDIR 3   /* simultaneous TCP both ways */
#define MODE_RTT       4   /* TCP small-packet ping-pong */
#define MODE_UDP_TX    5   /* client -> server UDP */
#define MODE_UDP_RX    6   /* server -> client UDP */

#define FLAG_NODELAY   1
#define FLAG_COUNT     2

#define MAX_BLK        8192
#define DEF_TCP_BLK    4096
#define DEF_UDP_BLK    1024
#define DEF_RTT_BLK    64
#define UDP_MIN_BLK    12
#define UDP_MAX_BLK    1472
#define RTT_MAX_BLK    4096

#define REQ_LEN        28
#define ACK_LEN        16
#define STATS_LEN      40
#define CTRL_DONE_LEN  4

#define TWO32          4294967296.0

/* Static I/O buffers: 16 KiB total so 2.11BSD data+bss+stack stays compact. */
static uint8_t tx_buf[MAX_BLK];
static uint8_t rx_buf[MAX_BLK];

static volatile sig_atomic_t interrupted = 0;

static void on_sigint(int sig)
{
	(void)sig;
	interrupted = 1;
}

/* ---- Wire helpers (explicit big-endian, architecture-independent) ---- */

static void put_u16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)((v >> 8) & 0xff);
	p[1] = (uint8_t)(v & 0xff);
}

static uint16_t get_u16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void put_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)((v >> 24) & 0xff);
	p[1] = (uint8_t)((v >> 16) & 0xff);
	p[2] = (uint8_t)((v >> 8) & 0xff);
	p[3] = (uint8_t)(v & 0xff);
}

static uint32_t get_u32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) |
	       ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  |
	       (uint32_t)p[3];
}

/* Encode/decode non-negative integer counts (up to 2^53) as big-endian u64. */
static void dbl_to_u64be(double v, uint8_t *p)
{
	uint32_t hi, lo;

	if (v < 0.0)
		v = 0.0;
	hi = (uint32_t)(v / TWO32);
	lo = (uint32_t)(v - (double)hi * TWO32);
	put_u32(p, hi);
	put_u32(p + 4, lo);
}

static double u64be_to_dbl(const uint8_t *p)
{
	uint32_t hi = get_u32(p);
	uint32_t lo = get_u32(p + 4);

	return (double)hi * TWO32 + (double)lo;
}

/* ---- Time and formatting helpers ---- */

static double now_sec(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return (double)tv.tv_sec + (double)tv.tv_usec * 1e-6;
}

static void fmt_bytes(double bytes, char *buf, int len)
{
	if (bytes >= 1048576.0)
		snprintf(buf, (size_t)len, "%.2f MiB", bytes / 1048576.0);
	else if (bytes >= 1024.0)
		snprintf(buf, (size_t)len, "%.2f KiB", bytes / 1024.0);
	else
		snprintf(buf, (size_t)len, "%.0f B", bytes);
}

static void fmt_rate(double bytes, double sec, char *buf, int len)
{
	double bps, mbps, kbps;

	if (sec <= 0.0) {
		snprintf(buf, (size_t)len, "n/a");
		return;
	}
	bps = bytes / sec;
	kbps = bps / 1000.0;
	mbps = (bps * 8.0) / 1000000.0;
	if (kbps >= 1000.0)
		snprintf(buf, (size_t)len, "%.2f MB/s (%.2f Mbps)",
			kbps / 1000.0, mbps);
	else
		snprintf(buf, (size_t)len, "%.1f KB/s (%.1f Kbps)",
			kbps, (bps * 8.0) / 1000.0);
}

/* Parse decimal size with optional K/M suffix (powers of 1024). */
static int parse_size(const char *s, uint32_t *out)
{
	char *end = NULL;
	unsigned long val;
	unsigned long mult = 1UL;

	if (!s || *s == '\0' || *s == '-')
		return -1;
	errno = 0;
	val = strtoul(s, &end, 10);
	if (errno != 0 || end == s)
		return -1;
	if (*end != '\0') {
		if ((*end == 'k' || *end == 'K') && end[1] == '\0')
			mult = 1024UL;
		else if ((*end == 'm' || *end == 'M') && end[1] == '\0')
			mult = 1048576UL;
		else
			return -1;
	}
	if (val > 0xffffffffUL / mult)
		return -1;
	*out = (uint32_t)(val * mult);
	return 0;
}

static const char *mode_name(int mode)
{
	switch (mode) {
	case MODE_TCP_TX:    return "TCP TX";
	case MODE_TCP_RX:    return "TCP RX";
	case MODE_TCP_BIDIR: return "TCP BIDIR";
	case MODE_RTT:       return "TCP RTT";
	case MODE_UDP_TX:    return "UDP TX";
	case MODE_UDP_RX:    return "UDP RX";
	default:             return "UNKNOWN";
	}
}

/* ---- Socket helpers ---- */

static int is_wouldblock(int err)
{
	if (err == EWOULDBLOCK)
		return 1;
#ifdef EAGAIN
	if (err == EAGAIN)
		return 1;
#endif
	return 0;
}

static int set_nonblock(int fd, int on)
{
	int flags = fcntl(fd, F_GETFL, 0);

	if (flags < 0)
		return -1;
	if (on)
		flags |= O_NONBLOCK;
	else
		flags &= ~O_NONBLOCK;
	return fcntl(fd, F_SETFL, flags);
}

static int send_all(int fd, const uint8_t *buf, int len)
{
	int sent = 0;

	while (sent < len) {
		int n = (int)send(fd, (const char *)(buf + sent), len - sent, 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		sent += n;
	}
	return sent;
}

static int recv_all(int fd, uint8_t *buf, int len)
{
	int got = 0;

	while (got < len) {
		int n = (int)recv(fd, (char *)(buf + got), len - got, 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return 0;
		got += n;
	}
	return got;
}

static void apply_sockopts(int fd, uint32_t win_size, int nodelay,
	int is_tcp, uint32_t *out_snd, uint32_t *out_rcv)
{
	int val;
	socklen_t slen;

	if (win_size > 0) {
		val = (int)win_size;
		if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF,
				(const char *)&val, sizeof(val)) < 0) {
			fprintf(stderr, "warning: SO_SNDBUF(%lu): %s\n",
				(unsigned long)win_size, strerror(errno));
		}
		val = (int)win_size;
		if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF,
				(const char *)&val, sizeof(val)) < 0) {
			fprintf(stderr, "warning: SO_RCVBUF(%lu): %s\n",
				(unsigned long)win_size, strerror(errno));
		}
	}
	if (is_tcp && nodelay) {
		val = 1;
		if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
				(const char *)&val, sizeof(val)) < 0) {
			fprintf(stderr, "warning: TCP_NODELAY: %s\n",
				strerror(errno));
		}
	}
	if (out_snd) {
		val = 0;
		slen = (socklen_t)sizeof(val);
		if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF,
				(char *)&val, &slen) == 0 && val > 0)
			*out_snd = (uint32_t)val;
		else
			*out_snd = 0;
	}
	if (out_rcv) {
		val = 0;
		slen = (socklen_t)sizeof(val);
		if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF,
				(char *)&val, &slen) == 0 && val > 0)
			*out_rcv = (uint32_t)val;
		else
			*out_rcv = 0;
	}
}

static int resolve_host(const char *host, struct in_addr *out)
{
	unsigned long addr;
	struct hostent *he;

	addr = inet_addr(host);
	if (addr != INADDR_NONE) {
		out->s_addr = addr;
		return 0;
	}
	he = gethostbyname(host);
	if (!he || he->h_addrtype != AF_INET || he->h_length < 4)
		return -1;
	memcpy(&out->s_addr, he->h_addr_list[0], 4);
	return 0;
}

/* ---- Protocol structs and serialization ---- */

struct req_msg {
	uint8_t  mode;
	uint16_t flags;
	uint32_t blklen;
	uint32_t duration;
	uint32_t count;
	uint32_t win_size;
	uint32_t rate_kbps;
};

struct stats_msg {
	double bytes;
	double usec;
	double packets;
	double lost;
	double ooo;
};

static void pack_req(const struct req_msg *r, uint8_t *p)
{
	p[0] = 'I'; p[1] = 'P'; p[2] = '1'; p[3] = 'H';
	p[4] = PROTO_VER;
	p[5] = r->mode;
	put_u16(p + 6, r->flags);
	put_u32(p + 8, r->blklen);
	put_u32(p + 12, r->duration);
	put_u32(p + 16, r->count);
	put_u32(p + 20, r->win_size);
	put_u32(p + 24, r->rate_kbps);
}

static int unpack_req(const uint8_t *p, struct req_msg *r)
{
	if (p[0] != 'I' || p[1] != 'P' || p[2] != '1' || p[3] != 'H')
		return -1;
	if (p[4] != PROTO_VER)
		return -1;
	r->mode      = p[5];
	r->flags     = get_u16(p + 6);
	r->blklen    = get_u32(p + 8);
	r->duration  = get_u32(p + 12);
	r->count     = get_u32(p + 16);
	r->win_size  = get_u32(p + 20);
	r->rate_kbps = get_u32(p + 24);
	return 0;
}

static void pack_stats(const struct stats_msg *s, uint8_t *p)
{
	dbl_to_u64be(s->bytes, p);
	dbl_to_u64be(s->usec, p + 8);
	dbl_to_u64be(s->packets, p + 16);
	dbl_to_u64be(s->lost, p + 24);
	dbl_to_u64be(s->ooo, p + 32);
}

static void unpack_stats(const uint8_t *p, struct stats_msg *s)
{
	s->bytes   = u64be_to_dbl(p);
	s->usec    = u64be_to_dbl(p + 8);
	s->packets = u64be_to_dbl(p + 16);
	s->lost    = u64be_to_dbl(p + 24);
	s->ooo     = u64be_to_dbl(p + 32);
}

static int validate_req(const struct req_msg *r)
{
	if (r->mode < MODE_TCP_TX || r->mode > MODE_UDP_RX)
		return -1;
	if (r->mode == MODE_UDP_TX || r->mode == MODE_UDP_RX) {
		if (r->blklen < UDP_MIN_BLK || r->blklen > UDP_MAX_BLK)
			return -1;
	} else if (r->mode == MODE_RTT) {
		if (r->blklen < 1 || r->blklen > RTT_MAX_BLK)
			return -1;
	} else {
		if (r->blklen < 1 || r->blklen > MAX_BLK)
			return -1;
	}
	if ((r->flags & FLAG_COUNT) && r->mode == MODE_RTT) {
		if (r->count == 0)
			return -1;
	} else {
		if (r->duration == 0 || r->duration > 3600UL)
			return -1;
	}
	return 0;
}

/* ---- UDP sequence tracker ---- */

struct udp_track {
	int      started;
	uint32_t expected;
	double   packets;
	double   lost;
	double   ooo;
	double   bytes;
};

static void udp_track_init(struct udp_track *t)
{
	memset(t, 0, sizeof(*t));
}

static void udp_track_pkt(struct udp_track *t, uint32_t seq, int len)
{
	t->packets += 1.0;
	t->bytes += (double)len;
	if (!t->started) {
		t->started = 1;
		if (seq > 0)
			t->lost += (double)seq;
		t->expected = seq + 1UL;
		return;
	}
	{
		int32_t diff = (int32_t)(seq - t->expected);

		if (diff == 0) {
			t->expected = seq + 1UL;
		} else if (diff > 0) {
			t->lost += (double)diff;
			t->expected = seq + 1UL;
		} else {
			t->ooo += 1.0;
			if (t->lost > 0.0)
				t->lost -= 1.0;
		}
	}
}

/* ---- Data plane runners ---- */

static void fill_pattern(uint8_t *buf, int len)
{
	int i;

	for (i = 0; i < len; i++)
		buf[i] = (uint8_t)(i & 0xff);
}

static int tcp_send_loop(int fd, int blklen, uint32_t duration,
	int interval, struct stats_msg *st)
{
	double t0, now, end, next_iv;
	double total = 0.0, iv_bytes = 0.0, iv_start;

	fill_pattern(tx_buf, blklen);
	t0 = now_sec();
	end = t0 + (double)duration;
	iv_start = t0;
	next_iv = interval > 0 ? t0 + (double)interval : 0.0;

	while (!interrupted) {
		int n = (int)send(fd, (const char *)tx_buf, blklen, 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EPIPE || errno == ECONNRESET)
				break;
			return -1;
		}
		if (n == 0)
			break;
		total += (double)n;
		iv_bytes += (double)n;
		now = now_sec();
		if (interval > 0 && now >= next_iv) {
			char rbuf[48], bbuf[24];

			fmt_bytes(iv_bytes, bbuf, (int)sizeof(bbuf));
			fmt_rate(iv_bytes, now - iv_start, rbuf, (int)sizeof(rbuf));
			printf("  [%.2f-%.2f s] TX %s  %s\n",
				iv_start - t0, now - t0, bbuf, rbuf);
			fflush(stdout);
			iv_bytes = 0.0;
			iv_start = now;
			next_iv = now + (double)interval;
		}
		if (now >= end)
			break;
	}
	now = now_sec();
	st->bytes = total;
	st->usec = (now - t0) * 1e6;
	st->packets = 0.0;
	st->lost = 0.0;
	st->ooo = 0.0;
	return 0;
}

static int tcp_recv_loop(int fd, int blklen, int interval, struct stats_msg *st)
{
	double t0, now, iv_start, next_iv;
	double total = 0.0, iv_bytes = 0.0;

	t0 = now_sec();
	iv_start = t0;
	next_iv = interval > 0 ? t0 + (double)interval : 0.0;

	while (!interrupted) {
		int n = (int)recv(fd, (char *)rx_buf, blklen, 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			break;
		total += (double)n;
		iv_bytes += (double)n;
		if (interval > 0) {
			now = now_sec();
			if (now >= next_iv) {
				char rbuf[48], bbuf[24];

				fmt_bytes(iv_bytes, bbuf, (int)sizeof(bbuf));
				fmt_rate(iv_bytes, now - iv_start, rbuf, (int)sizeof(rbuf));
				printf("  [%.2f-%.2f s] RX %s  %s\n",
					iv_start - t0, now - t0, bbuf, rbuf);
				fflush(stdout);
				iv_bytes = 0.0;
				iv_start = now;
				next_iv = now + (double)interval;
			}
		}
	}
	now = now_sec();
	st->bytes = total;
	st->usec = (now - t0) * 1e6;
	st->packets = 0.0;
	st->lost = 0.0;
	st->ooo = 0.0;
	return 0;
}

static int tcp_bidir_loop(int fd, int blklen, uint32_t duration,
	int interval, struct stats_msg *tx_st, struct stats_msg *rx_st)
{
	double t0, now, end, iv_start, next_iv;
	double tx_total = 0.0, rx_total = 0.0;
	double iv_tx = 0.0, iv_rx = 0.0;
	double tx_end_t = 0.0, rx_end_t = 0.0;
	int tx_done = 0, rx_done = 0;

	fill_pattern(tx_buf, blklen);
	if (set_nonblock(fd, 1) < 0)
		return -1;

	t0 = now_sec();
	end = t0 + (double)duration;
	iv_start = t0;
	next_iv = interval > 0 ? t0 + (double)interval : 0.0;

	while (!interrupted && (!tx_done || !rx_done)) {
		fd_set rfds, wfds;
		struct timeval tv;
		int r;

		now = now_sec();
		if (!tx_done && now >= end) {
			shutdown(fd, SHUT_WR);
			tx_done = 1;
			tx_end_t = now;
			if (rx_done)
				break;
		}

		memset(&rfds, 0, sizeof(rfds));
		memset(&wfds, 0, sizeof(wfds));
		if (!rx_done)
			FD_SET(fd, &rfds);
		if (!tx_done)
			FD_SET(fd, &wfds);
		tv.tv_sec = 0;
		tv.tv_usec = 100000L;

		r = select(fd + 1, rx_done ? NULL : &rfds,
			tx_done ? NULL : &wfds, NULL, &tv);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0) {
			if (tx_done && now_sec() - tx_end_t > 10.0)
				break;
			continue;
		}
		if (!rx_done && FD_ISSET(fd, &rfds)) {
			int n = (int)recv(fd, (char *)rx_buf, blklen, 0);

			if (n > 0) {
				rx_total += (double)n;
				iv_rx += (double)n;
			} else if (n == 0) {
				rx_done = 1;
				rx_end_t = now_sec();
			} else if (!is_wouldblock(errno) && errno != EINTR) {
				rx_done = 1;
				rx_end_t = now_sec();
			}
		}
		if (!tx_done && FD_ISSET(fd, &wfds)) {
			int n = (int)send(fd, (const char *)tx_buf, blklen, 0);

			if (n > 0) {
				tx_total += (double)n;
				iv_tx += (double)n;
			} else if (n < 0 && !is_wouldblock(errno) && errno != EINTR) {
				tx_done = 1;
				tx_end_t = now_sec();
			}
		}
		if (interval > 0) {
			now = now_sec();
			if (now >= next_iv) {
				char rt[48], rr[48];

				fmt_rate(iv_tx, now - iv_start, rt, (int)sizeof(rt));
				fmt_rate(iv_rx, now - iv_start, rr, (int)sizeof(rr));
				printf("  [%.2f-%.2f s] TX %s | RX %s\n",
					iv_start - t0, now - t0, rt, rr);
				fflush(stdout);
				iv_tx = 0.0;
				iv_rx = 0.0;
				iv_start = now;
				next_iv = now + (double)interval;
			}
		}
	}
	now = now_sec();
	if (tx_end_t == 0.0)
		tx_end_t = now;
	if (rx_end_t == 0.0)
		rx_end_t = now;
	set_nonblock(fd, 0);

	memset(tx_st, 0, sizeof(*tx_st));
	memset(rx_st, 0, sizeof(*rx_st));
	tx_st->bytes = tx_total;
	tx_st->usec = (tx_end_t - t0) * 1e6;
	rx_st->bytes = rx_total;
	rx_st->usec = (rx_end_t - t0) * 1e6;
	return 0;
}

static int udp_send_loop(int ufd, struct sockaddr_in *peer, int blklen,
	uint32_t duration, uint32_t rate_kbps, struct stats_msg *st)
{
	double t0, now, end;
	double total_bytes = 0.0, total_pkts = 0.0;
	uint32_t seq = 0;

	fill_pattern(tx_buf, blklen);
	tx_buf[0] = 'I'; tx_buf[1] = 'P'; tx_buf[2] = '1'; tx_buf[3] = 'U';
	put_u32(tx_buf + 8, 0UL);

	t0 = now_sec();
	end = t0 + (double)duration;

	while (!interrupted) {
		int n;

		put_u32(tx_buf + 4, seq);
		if (peer) {
			n = (int)sendto(ufd, (const char *)tx_buf, blklen, 0,
				(struct sockaddr *)peer, sizeof(*peer));
		} else {
			n = (int)send(ufd, (const char *)tx_buf, blklen, 0);
		}
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ENOBUFS || is_wouldblock(errno)) {
				usleep(1000L);
				if (now_sec() >= end)
					break;
				continue;
			}
			return -1;
		}
		seq++;
		total_pkts += 1.0;
		total_bytes += (double)n;
		now = now_sec();
		if (now >= end)
			break;
		if (rate_kbps > 0) {
			double target_bps = (double)rate_kbps * 125.0;
			double want_t = total_bytes / target_bps;
			double ahead = want_t - (now - t0);

			if (ahead > 0.001) {
				long slp = (long)(ahead * 1e6);

				if (slp > 50000L)
					slp = 50000L;
				usleep(slp);
				if (now_sec() >= end)
					break;
			}
		}
	}
	now = now_sec();
	st->bytes = total_bytes;
	st->usec = (now - t0) * 1e6;
	st->packets = total_pkts;
	st->lost = 0.0;
	st->ooo = 0.0;
	return 0;
}

/* Receive UDP packets until ctrl_fd signals DONE, then drain for 50 ms. */
static int udp_recv_until_done(int ufd, int ctrl_fd, struct udp_track *tr,
	struct stats_msg *peer_tx_out, int expect_peer_stats)
{
	double t_first = 0.0, t_last = 0.0;
	int ctrl_done = 0;
	int maxfd = (ufd > ctrl_fd ? ufd : ctrl_fd) + 1;

	udp_track_init(tr);

	while (!interrupted) {
		fd_set rfds;
		struct timeval tv;
		int r;

		memset(&rfds, 0, sizeof(rfds));
		FD_SET(ufd, &rfds);
		if (!ctrl_done)
			FD_SET(ctrl_fd, &rfds);
		tv.tv_sec = ctrl_done ? 0 : 1;
		tv.tv_usec = ctrl_done ? 50000L : 0L;

		r = select(maxfd, &rfds, NULL, NULL, &tv);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0) {
			if (ctrl_done)
				break;
			continue;
		}
		if (FD_ISSET(ufd, &rfds)) {
			int n = (int)recv(ufd, (char *)rx_buf, UDP_MAX_BLK, 0);

			if (n >= UDP_MIN_BLK &&
			    rx_buf[0] == 'I' && rx_buf[1] == 'P' &&
			    rx_buf[2] == '1' && rx_buf[3] == 'U') {
				double now = now_sec();
				uint32_t seq = get_u32(rx_buf + 4);

				if (t_first == 0.0)
					t_first = now;
				t_last = now;
				udp_track_pkt(tr, seq, n);
			}
		}
		if (!ctrl_done && FD_ISSET(ctrl_fd, &rfds)) {
			uint8_t tag[CTRL_DONE_LEN];
			int n = recv_all(ctrl_fd, tag, CTRL_DONE_LEN);

			if (n <= 0) {
				ctrl_done = 1;
				break;
			}
			if (expect_peer_stats && peer_tx_out) {
				uint8_t sbuf[STATS_LEN];

				if (recv_all(ctrl_fd, sbuf, STATS_LEN) == STATS_LEN)
					unpack_stats(sbuf, peer_tx_out);
			}
			ctrl_done = 1;
		}
	}
	if (t_first > 0.0 && t_last > t_first)
		return (int)((t_last - t_first) * 1000.0);
	return 0;
}

/* ---- Server ---- */

static int open_udp_socket(uint32_t win_size, uint16_t *out_port,
	uint32_t *actual_snd, uint32_t *actual_rcv)
{
	struct sockaddr_in sa;
	socklen_t slen = (socklen_t)sizeof(sa);
	int ufd;

	ufd = socket(AF_INET, SOCK_DGRAM, 0);
	if (ufd < 0)
		return -1;
	apply_sockopts(ufd, win_size, 0, 0, actual_snd, actual_rcv);
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_ANY);
	sa.sin_port = 0;
	if (bind(ufd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(ufd);
		return -1;
	}
	if (getsockname(ufd, (struct sockaddr *)&sa, &slen) < 0) {
		close(ufd);
		return -1;
	}
	*out_port = ntohs(sa.sin_port);
	return ufd;
}

static void handle_client(int fd, const struct sockaddr_in *peer,
	uint32_t srv_win)
{
	uint8_t rbuf[REQ_LEN], abuf[ACK_LEN], sbuf[STATS_LEN];
	struct req_msg req;
	struct stats_msg st, tx_st, rx_st;
	uint32_t sndbuf = 0, rcvbuf = 0;
	uint16_t udp_port = 0;
	int ufd = -1;
	int nodelay;
	char rate_str[48], bstr[24];

	if (recv_all(fd, rbuf, REQ_LEN) != REQ_LEN)
		return;
	if (unpack_req(rbuf, &req) < 0 || validate_req(&req) < 0) {
		memset(abuf, 0, sizeof(abuf));
		abuf[0] = 'I'; abuf[1] = 'P'; abuf[2] = '1'; abuf[3] = 'H';
		abuf[4] = PROTO_VER;
		abuf[5] = 1;
		send_all(fd, abuf, ACK_LEN);
		return;
	}

	/*
	 * Apply only the server's own -w setting (default: OS default).
	 * Shrinking a host server's SO_RCVBUF to a small 2.11BSD client window
	 * (4-8 KiB) falls below loopback MSS on Linux and stalls in persist.
	 */
	nodelay = (req.flags & FLAG_NODELAY) != 0 || req.mode == MODE_RTT;
	apply_sockopts(fd, srv_win, nodelay, 1, &sndbuf, &rcvbuf);

	if (req.mode == MODE_UDP_TX || req.mode == MODE_UDP_RX) {
		ufd = open_udp_socket(srv_win, &udp_port, &sndbuf, &rcvbuf);
		if (ufd < 0) {
			memset(abuf, 0, sizeof(abuf));
			abuf[0] = 'I'; abuf[1] = 'P'; abuf[2] = '1'; abuf[3] = 'H';
			abuf[4] = PROTO_VER;
			abuf[5] = 2;
			send_all(fd, abuf, ACK_LEN);
			return;
		}
	}

	abuf[0] = 'I'; abuf[1] = 'P'; abuf[2] = '1'; abuf[3] = 'H';
	abuf[4] = PROTO_VER;
	abuf[5] = 0;
	put_u16(abuf + 6, udp_port);
	put_u32(abuf + 8, sndbuf);
	put_u32(abuf + 12, rcvbuf);
	if (send_all(fd, abuf, ACK_LEN) < 0) {
		if (ufd >= 0)
			close(ufd);
		return;
	}

	printf("client %s:%u  mode=%s  blk=%lu  buf=%lu/%lu\n",
		inet_ntoa(peer->sin_addr), (unsigned)ntohs(peer->sin_port),
		mode_name(req.mode), (unsigned long)req.blklen,
		(unsigned long)sndbuf, (unsigned long)rcvbuf);
	fflush(stdout);

	switch (req.mode) {
	case MODE_TCP_TX:
		if (tcp_recv_loop(fd, (int)req.blklen, 0, &st) == 0) {
			pack_stats(&st, sbuf);
			send_all(fd, sbuf, STATS_LEN);
			fmt_bytes(st.bytes, bstr, (int)sizeof(bstr));
			fmt_rate(st.bytes, st.usec * 1e-6, rate_str, (int)sizeof(rate_str));
			printf("  done: RX %s in %.3f s  %s\n",
				bstr, st.usec * 1e-6, rate_str);
		}
		break;

	case MODE_TCP_RX:
		if (tcp_send_loop(fd, (int)req.blklen, req.duration, 0, &st) == 0) {
			shutdown(fd, SHUT_WR);
			if (recv_all(fd, sbuf, STATS_LEN) == STATS_LEN)
				unpack_stats(sbuf, &rx_st);
			fmt_bytes(st.bytes, bstr, (int)sizeof(bstr));
			fmt_rate(st.bytes, st.usec * 1e-6, rate_str, (int)sizeof(rate_str));
			printf("  done: TX %s in %.3f s  %s\n",
				bstr, st.usec * 1e-6, rate_str);
		}
		break;

	case MODE_TCP_BIDIR:
		if (tcp_bidir_loop(fd, (int)req.blklen, req.duration, 0,
				&tx_st, &rx_st) == 0) {
			char rt[48], rr[48];

			fmt_rate(tx_st.bytes, tx_st.usec * 1e-6, rt, (int)sizeof(rt));
			fmt_rate(rx_st.bytes, rx_st.usec * 1e-6, rr, (int)sizeof(rr));
			printf("  done: TX %s | RX %s\n", rt, rr);
		}
		break;

	case MODE_RTT: {
		double ops = 0.0;

		while (!interrupted) {
			int n = recv_all(fd, rx_buf, (int)req.blklen);

			if (n <= 0)
				break;
			if (send_all(fd, rx_buf, (int)req.blklen) < 0)
				break;
			ops += 1.0;
		}
		printf("  done: %.0f round-trips\n", ops);
		break;
	}

	case MODE_UDP_TX: {
		struct udp_track tr;
		double t0 = now_sec(), elapsed;

		udp_recv_until_done(ufd, fd, &tr, NULL, 0);
		elapsed = now_sec() - t0;
		memset(&st, 0, sizeof(st));
		st.bytes = tr.bytes;
		st.usec = elapsed * 1e6;
		st.packets = tr.packets;
		st.lost = tr.lost;
		st.ooo = tr.ooo;
		pack_stats(&st, sbuf);
		send_all(fd, sbuf, STATS_LEN);
		fmt_rate(tr.bytes, elapsed, rate_str, (int)sizeof(rate_str));
		printf("  done: UDP RX %.0f pkts (lost %.0f, ooo %.0f)  %s\n",
			tr.packets, tr.lost, tr.ooo, rate_str);
		break;
	}

	case MODE_UDP_RX: {
		struct sockaddr_in upeer;
		socklen_t ulen = (socklen_t)sizeof(upeer);
		fd_set rfds;
		struct timeval tv;
		int got_hello = 0;

		/* Wait up to 5 s for client UDP hello (punches NAT). */
		memset(&rfds, 0, sizeof(rfds));
		FD_SET(ufd, &rfds);
		tv.tv_sec = 5;
		tv.tv_usec = 0;
		if (select(ufd + 1, &rfds, NULL, NULL, &tv) > 0) {
			int n = (int)recvfrom(ufd, (char *)rx_buf, UDP_MAX_BLK, 0,
				(struct sockaddr *)&upeer, &ulen);

			if (n >= UDP_MIN_BLK &&
			    rx_buf[0] == 'I' && rx_buf[1] == 'P' &&
			    rx_buf[2] == '1' && rx_buf[3] == 'H')
				got_hello = 1;
		}
		if (got_hello) {
			uint8_t done_tag[CTRL_DONE_LEN];

			udp_send_loop(ufd, &upeer, (int)req.blklen,
				req.duration, req.rate_kbps, &st);
			done_tag[0] = 'D'; done_tag[1] = 'O';
			done_tag[2] = 'N'; done_tag[3] = 'E';
			pack_stats(&st, sbuf);
			send_all(fd, done_tag, CTRL_DONE_LEN);
			send_all(fd, sbuf, STATS_LEN);
			fmt_rate(st.bytes, st.usec * 1e-6, rate_str, (int)sizeof(rate_str));
			printf("  done: UDP TX %.0f pkts in %.3f s  %s\n",
				st.packets, st.usec * 1e-6, rate_str);
		} else {
			printf("  error: timed out waiting for UDP hello\n");
		}
		break;
	}
	}

	fflush(stdout);
	if (ufd >= 0)
		close(ufd);
}

static int run_server(uint16_t port, uint32_t win_size, int one_off)
{
	struct sockaddr_in sa, peer;
	socklen_t plen;
	int lfd, opt = 1;

	lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		perror("socket");
		return 1;
	}
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
	if (win_size > 0)
		apply_sockopts(lfd, win_size, 0, 0, NULL, NULL);

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_ANY);
	sa.sin_port = htons(port);
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("bind");
		close(lfd);
		return 1;
	}
	if (listen(lfd, 4) < 0) {
		perror("listen");
		close(lfd);
		return 1;
	}

	printf("iperf1nh server listening on port %u\n", (unsigned)port);
	fflush(stdout);

	while (!interrupted) {
		int cfd;

		plen = (socklen_t)sizeof(peer);
		cfd = accept(lfd, (struct sockaddr *)&peer, &plen);
		if (cfd < 0) {
			if (errno == EINTR)
				continue;
			perror("accept");
			break;
		}
		handle_client(cfd, &peer, win_size);
		close(cfd);
		if (one_off)
			break;
	}
	close(lfd);
	return 0;
}

/* ---- Client ---- */

static int run_client(const char *host, uint16_t port, const struct req_msg *req,
	int interval)
{
	struct sockaddr_in sa;
	uint8_t rbuf[REQ_LEN], abuf[ACK_LEN], sbuf[STATS_LEN];
	struct stats_msg st, peer_st, rx_st;
	uint32_t loc_snd = 0, loc_rcv = 0, rem_snd, rem_rcv;
	uint16_t udp_port;
	int fd, ufd = -1;
	int nodelay;
	char bstr[24], rstr[48];

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	if (resolve_host(host, &sa.sin_addr) < 0) {
		fprintf(stderr, "iperf1nh: cannot resolve %s\n", host);
		return 1;
	}

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}
	nodelay = (req->flags & FLAG_NODELAY) != 0 || req->mode == MODE_RTT;
	apply_sockopts(fd, req->win_size, nodelay, 1, &loc_snd, &loc_rcv);

	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("connect");
		close(fd);
		return 1;
	}

	pack_req(req, rbuf);
	if (send_all(fd, rbuf, REQ_LEN) < 0 ||
	    recv_all(fd, abuf, ACK_LEN) != ACK_LEN) {
		fprintf(stderr, "iperf1nh: handshake failed\n");
		close(fd);
		return 1;
	}
	if (abuf[0] != 'I' || abuf[1] != 'P' || abuf[2] != '1' || abuf[3] != 'H' ||
	    abuf[4] != PROTO_VER || abuf[5] != 0) {
		fprintf(stderr, "iperf1nh: server rejected request (status %u)\n",
			(unsigned)abuf[5]);
		close(fd);
		return 1;
	}
	udp_port = get_u16(abuf + 6);
	rem_snd  = get_u32(abuf + 8);
	rem_rcv  = get_u32(abuf + 12);

	if (req->mode == MODE_UDP_TX || req->mode == MODE_UDP_RX) {
		struct sockaddr_in usa;

		ufd = socket(AF_INET, SOCK_DGRAM, 0);
		if (ufd < 0) {
			perror("socket(UDP)");
			close(fd);
			return 1;
		}
		apply_sockopts(ufd, req->win_size, 0, 0, &loc_snd, &loc_rcv);
		memset(&usa, 0, sizeof(usa));
		usa.sin_family = AF_INET;
		usa.sin_addr = sa.sin_addr;
		usa.sin_port = htons(udp_port);
		if (connect(ufd, (struct sockaddr *)&usa, sizeof(usa)) < 0) {
			perror("connect(UDP)");
			close(ufd);
			close(fd);
			return 1;
		}
	}

	printf("iperf1nh %s -> %s:%u  blk=%lu  local_buf=%lu/%lu  remote_buf=%lu/%lu\n",
		mode_name(req->mode), inet_ntoa(sa.sin_addr), (unsigned)port,
		(unsigned long)req->blklen,
		(unsigned long)loc_snd, (unsigned long)loc_rcv,
		(unsigned long)rem_snd, (unsigned long)rem_rcv);
	fflush(stdout);

	switch (req->mode) {
	case MODE_TCP_TX:
		if (tcp_send_loop(fd, (int)req->blklen, req->duration,
				interval, &st) < 0) {
			perror("send");
			close(fd);
			return 1;
		}
		shutdown(fd, SHUT_WR);
		fmt_bytes(st.bytes, bstr, (int)sizeof(bstr));
		fmt_rate(st.bytes, st.usec * 1e-6, rstr, (int)sizeof(rstr));
		printf("sender:   %s in %.3f s  %s\n", bstr, st.usec * 1e-6, rstr);
		if (recv_all(fd, sbuf, STATS_LEN) == STATS_LEN) {
			unpack_stats(sbuf, &peer_st);
			fmt_bytes(peer_st.bytes, bstr, (int)sizeof(bstr));
			fmt_rate(peer_st.bytes, peer_st.usec * 1e-6, rstr, (int)sizeof(rstr));
			printf("receiver: %s in %.3f s  %s\n",
				bstr, peer_st.usec * 1e-6, rstr);
		}
		break;

	case MODE_TCP_RX:
		if (tcp_recv_loop(fd, (int)req->blklen, interval, &st) < 0) {
			perror("recv");
			close(fd);
			return 1;
		}
		pack_stats(&st, sbuf);
		send_all(fd, sbuf, STATS_LEN);
		fmt_bytes(st.bytes, bstr, (int)sizeof(bstr));
		fmt_rate(st.bytes, st.usec * 1e-6, rstr, (int)sizeof(rstr));
		printf("receiver: %s in %.3f s  %s\n", bstr, st.usec * 1e-6, rstr);
		break;

	case MODE_TCP_BIDIR:
		if (tcp_bidir_loop(fd, (int)req->blklen, req->duration,
				interval, &st, &rx_st) < 0) {
			perror("bidir");
			close(fd);
			return 1;
		}
		fmt_bytes(st.bytes, bstr, (int)sizeof(bstr));
		fmt_rate(st.bytes, st.usec * 1e-6, rstr, (int)sizeof(rstr));
		printf("sender:   %s in %.3f s  %s\n", bstr, st.usec * 1e-6, rstr);
		fmt_bytes(rx_st.bytes, bstr, (int)sizeof(bstr));
		fmt_rate(rx_st.bytes, rx_st.usec * 1e-6, rstr, (int)sizeof(rstr));
		printf("receiver: %s in %.3f s  %s\n", bstr, rx_st.usec * 1e-6, rstr);
		break;

	case MODE_RTT: {
		double t0, now, end, elapsed;
		double ops = 0.0;
		int by_count = (req->flags & FLAG_COUNT) != 0;

		fill_pattern(tx_buf, (int)req->blklen);
		t0 = now_sec();
		end = t0 + (double)req->duration;
		while (!interrupted) {
			if (send_all(fd, tx_buf, (int)req->blklen) < 0) {
				perror("send");
				close(fd);
				return 1;
			}
			if (recv_all(fd, rx_buf, (int)req->blklen) != (int)req->blklen) {
				fprintf(stderr, "iperf1nh: peer closed during RTT test\n");
				close(fd);
				return 1;
			}
			ops += 1.0;
			if (by_count) {
				if (ops >= (double)req->count)
					break;
			} else if (now_sec() >= end) {
				break;
			}
		}
		now = now_sec();
		elapsed = now - t0;
		if (ops > 0.0 && elapsed > 0.0) {
			double rtt_ms = (elapsed * 1000.0) / ops;
			double rtt_us = (elapsed * 1e6) / ops;

			printf("RTT: %.0f round-trips in %.3f s  avg=%.3f ms (%.0f us)  %.1f ops/s\n",
				ops, elapsed, rtt_ms, rtt_us, ops / elapsed);
		} else {
			printf("RTT: %.0f round-trips in %.3f s\n", ops, elapsed);
		}
		break;
	}

	case MODE_UDP_TX: {
		uint8_t done_tag[CTRL_DONE_LEN];
		double elapsed;

		if (udp_send_loop(ufd, NULL, (int)req->blklen,
				req->duration, req->rate_kbps, &st) < 0) {
			perror("send(UDP)");
			close(ufd);
			close(fd);
			return 1;
		}
		done_tag[0] = 'D'; done_tag[1] = 'O';
		done_tag[2] = 'N'; done_tag[3] = 'E';
		send_all(fd, done_tag, CTRL_DONE_LEN);
		elapsed = st.usec * 1e-6;
		fmt_bytes(st.bytes, bstr, (int)sizeof(bstr));
		fmt_rate(st.bytes, elapsed, rstr, (int)sizeof(rstr));
		printf("sender:   %s (%.0f pkts, %.1f pps) in %.3f s  %s\n",
			bstr, st.packets, elapsed > 0.0 ? st.packets / elapsed : 0.0,
			elapsed, rstr);
		if (recv_all(fd, sbuf, STATS_LEN) == STATS_LEN) {
			double loss_pct;

			unpack_stats(sbuf, &peer_st);
			loss_pct = st.packets > 0.0
				? (100.0 * (st.packets - peer_st.packets) / st.packets)
				: 0.0;
			if (loss_pct < 0.0)
				loss_pct = 0.0;
			fmt_bytes(peer_st.bytes, bstr, (int)sizeof(bstr));
			fmt_rate(peer_st.bytes, elapsed, rstr, (int)sizeof(rstr));
			printf("receiver: %s (%.0f/%.0f pkts, loss=%.2f%%, ooo=%.0f)  %s\n",
				bstr, peer_st.packets, st.packets, loss_pct,
				peer_st.ooo, rstr);
		}
		break;
	}

	case MODE_UDP_RX: {
		uint8_t hello[UDP_MIN_BLK];
		struct udp_track tr;
		double elapsed, loss_pct;

		hello[0] = 'I'; hello[1] = 'P'; hello[2] = '1'; hello[3] = 'H';
		put_u32(hello + 4, 0xffffffffUL);
		put_u32(hello + 8, 0UL);
		send(ufd, (const char *)hello, UDP_MIN_BLK, 0);

		memset(&peer_st, 0, sizeof(peer_st));
		udp_recv_until_done(ufd, fd, &tr, &peer_st, 1);
		elapsed = peer_st.usec > 0.0 ? peer_st.usec * 1e-6 : (double)req->duration;
		loss_pct = peer_st.packets > 0.0
			? (100.0 * (peer_st.packets - tr.packets) / peer_st.packets)
			: 0.0;
		if (loss_pct < 0.0)
			loss_pct = 0.0;
		fmt_bytes(peer_st.bytes, bstr, (int)sizeof(bstr));
		fmt_rate(peer_st.bytes, elapsed, rstr, (int)sizeof(rstr));
		printf("sender:   %s (%.0f pkts, %.1f pps) in %.3f s  %s\n",
			bstr, peer_st.packets, elapsed > 0.0 ? peer_st.packets / elapsed : 0.0,
			elapsed, rstr);
		fmt_bytes(tr.bytes, bstr, (int)sizeof(bstr));
		fmt_rate(tr.bytes, elapsed, rstr, (int)sizeof(rstr));
		printf("receiver: %s (%.0f/%.0f pkts, loss=%.2f%%, ooo=%.0f)  %s\n",
			bstr, tr.packets, peer_st.packets, loss_pct, tr.ooo, rstr);
		break;
	}
	}

	if (ufd >= 0)
		close(ufd);
	close(fd);
	return 0;
}

/* ---- Built-in self-test (runs offline under neokb11-exec too) ---- */

static int self_test(void)
{
	uint8_t buf[STATS_LEN];
	struct req_msg r1, r2;
	struct stats_msg s1, s2;
	struct udp_track tr;
	uint32_t sz;
	char out[64];

	/* u16 / u32 wire order */
	put_u16(buf, 0x1234U);
	if (buf[0] != 0x12 || buf[1] != 0x34 || get_u16(buf) != 0x1234U)
		return 1;
	put_u32(buf, 0x89abcdefUL);
	if (buf[0] != 0x89 || buf[3] != 0xef || get_u32(buf) != 0x89abcdefUL)
		return 2;

	/* >32-bit exact integer round-trip via double (5,000,000,123 bytes) */
	dbl_to_u64be(5000000123.0, buf);
	if (u64be_to_dbl(buf) != 5000000123.0)
		return 3;
	dbl_to_u64be(0.0, buf);
	if (u64be_to_dbl(buf) != 0.0)
		return 4;

	/* Request pack/unpack */
	memset(&r1, 0, sizeof(r1));
	r1.mode = MODE_UDP_RX;
	r1.flags = FLAG_NODELAY;
	r1.blklen = 1024;
	r1.duration = 10;
	r1.count = 0;
	r1.win_size = 8192;
	r1.rate_kbps = 2000;
	pack_req(&r1, buf);
	if (unpack_req(buf, &r2) != 0 || validate_req(&r2) != 0)
		return 5;
	if (r2.mode != r1.mode || r2.blklen != r1.blklen ||
	    r2.win_size != r1.win_size || r2.rate_kbps != r1.rate_kbps)
		return 6;

	/* Stats pack/unpack */
	s1.bytes = 12345678901.0;
	s1.usec = 9876543.0;
	s1.packets = 120000.0;
	s1.lost = 17.0;
	s1.ooo = 3.0;
	pack_stats(&s1, buf);
	unpack_stats(buf, &s2);
	if (s2.bytes != s1.bytes || s2.usec != s1.usec ||
	    s2.packets != s1.packets || s2.lost != s1.lost || s2.ooo != s1.ooo)
		return 7;

	/* parse_size */
	if (parse_size("4096", &sz) != 0 || sz != 4096UL)
		return 8;
	if (parse_size("8K", &sz) != 0 || sz != 8192UL)
		return 9;
	if (parse_size("1M", &sz) != 0 || sz != 1048576UL)
		return 10;
	if (parse_size("-1", &sz) == 0 || parse_size("4G", &sz) == 0)
		return 11;

	/* UDP sequence tracking: 0, 1, 3 (gap 2), 2 (late ooo), 5 (gap 4) */
	udp_track_init(&tr);
	udp_track_pkt(&tr, 0, 100);
	udp_track_pkt(&tr, 1, 100);
	udp_track_pkt(&tr, 3, 100);
	udp_track_pkt(&tr, 2, 100);
	udp_track_pkt(&tr, 5, 100);
	if (tr.packets != 5.0 || tr.lost != 1.0 || tr.ooo != 1.0 || tr.bytes != 500.0)
		return 12;

	/* Rate formatting */
	fmt_rate(250000.0, 1.0, out, (int)sizeof(out));
	if (strstr(out, "250.0 KB/s") == NULL)
		return 13;
	fmt_rate(2500000.0, 1.0, out, (int)sizeof(out));
	if (strstr(out, "2.50 MB/s") == NULL)
		return 14;

	printf("iperf1nh self-test: ok\n");
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  iperf1nh -s [-p port] [-w size] [-1]\n"
		"  iperf1nh -c host [-p port] [-t sec] [-l len] [-w size] [-i sec]\n"
		"           [-N] [-R | -b | -u [-R] [-B kbps] | -r [-n count]]\n"
		"  iperf1nh -T\n");
}

int main(int argc, char **argv)
{
	int opt;
	int server = 0, one_off = 0, run_test = 0;
	int reverse = 0, bidir = 0, udp = 0, rtt = 0, nodelay = 0;
	const char *host = NULL;
	uint16_t port = DEFAULT_PORT;
	uint32_t blklen = 0, duration = DEFAULT_DUR, count = 0;
	uint32_t win_size = 0, rate_kbps = 0;
	int interval = 0;
	struct req_msg req;

	while ((opt = getopt(argc, argv, "sc:p:t:l:w:i:n:B:Rburl1NTh")) != -1) {
		uint32_t tmp;

		switch (opt) {
		case 's': server = 1; break;
		case 'c': host = optarg; break;
		case 'p':
			if (parse_size(optarg, &tmp) != 0 || tmp == 0 || tmp > 65535UL) {
				fprintf(stderr, "iperf1nh: bad port %s\n", optarg);
				return 2;
			}
			port = (uint16_t)tmp;
			break;
		case 't':
			if (parse_size(optarg, &duration) != 0 || duration == 0) {
				fprintf(stderr, "iperf1nh: bad duration %s\n", optarg);
				return 2;
			}
			break;
		case 'l':
			if (parse_size(optarg, &blklen) != 0 || blklen == 0) {
				fprintf(stderr, "iperf1nh: bad length %s\n", optarg);
				return 2;
			}
			break;
		case 'w':
			if (parse_size(optarg, &win_size) != 0) {
				fprintf(stderr, "iperf1nh: bad window %s\n", optarg);
				return 2;
			}
			break;
		case 'i':
			if (parse_size(optarg, &tmp) != 0 || tmp > 3600UL) {
				fprintf(stderr, "iperf1nh: bad interval %s\n", optarg);
				return 2;
			}
			interval = (int)tmp;
			break;
		case 'n':
			if (parse_size(optarg, &count) != 0 || count == 0) {
				fprintf(stderr, "iperf1nh: bad count %s\n", optarg);
				return 2;
			}
			break;
		case 'B':
			if (parse_size(optarg, &rate_kbps) != 0) {
				fprintf(stderr, "iperf1nh: bad bitrate %s\n", optarg);
				return 2;
			}
			break;
		case 'R': reverse = 1; break;
		case 'b': bidir = 1; break;
		case 'u': udp = 1; break;
		case 'r': rtt = 1; break;
		case '1': one_off = 1; break;
		case 'N': nodelay = 1; break;
		case 'T': run_test = 1; break;
		case 'h':
		default:
			usage();
			return opt == 'h' ? 0 : 2;
		}
	}

	if (run_test) {
		int rc = self_test();

		if (rc != 0)
			fprintf(stderr, "iperf1nh self-test failed at step %d\n", rc);
		return rc;
	}

	if (server == (host != NULL)) {
		usage();
		return 2;
	}

	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, on_sigint);

	if (server)
		return run_server(port, win_size, one_off);

	if ((bidir + udp + rtt) > 1 || (reverse && (bidir || rtt))) {
		fprintf(stderr, "iperf1nh: conflicting mode flags\n");
		return 2;
	}

	memset(&req, 0, sizeof(req));
	if (rtt)
		req.mode = MODE_RTT;
	else if (udp)
		req.mode = reverse ? MODE_UDP_RX : MODE_UDP_TX;
	else if (bidir)
		req.mode = MODE_TCP_BIDIR;
	else
		req.mode = reverse ? MODE_TCP_RX : MODE_TCP_TX;

	if (nodelay || rtt)
		req.flags |= FLAG_NODELAY;
	if (rtt && count > 0)
		req.flags |= FLAG_COUNT;

	if (blklen == 0) {
		if (udp)
			blklen = DEF_UDP_BLK;
		else if (rtt)
			blklen = DEF_RTT_BLK;
		else
			blklen = DEF_TCP_BLK;
	}
	req.blklen    = blklen;
	req.duration  = duration;
	req.count     = count;
	req.win_size  = win_size;
	req.rate_kbps = rate_kbps;

	if (validate_req(&req) < 0) {
		fprintf(stderr, "iperf1nh: parameter out of range for %s\n",
			mode_name(req.mode));
		return 2;
	}

	return run_client(host, port, &req, interval);
}
