/*
 * ecalc.c - High-precision e calculator for 2.11BSD (PDP-11/70 + FP11) and Unix hosts.
 *
 * Computes e = sum_{k=0}^{n} 1/k! via Steve Wozniak's fixed-point Horner
 * recurrence in a high decimal radix (10^7, 10^8, or 10^9) stored as 32-bit
 * integer limbs inside a tmpmem paged pool:
 *
 *   - Fits up to ~57,000-64,000 decimal digits entirely in 28 KiB of RAM with
 *     zero /tmp I/O, and spills seamlessly to an unlinked /tmp file for larger
 *     computations (hundreds of thousands to millions of digits).
 *   - Groups consecutive divisors F <- (N + F) / D while B * D stays within
 *     exact zero-fixup double precision (2^54 on 56-bit PDP-11 D-float, 2^51
 *     on 53-bit IEEE-754 double).
 *   - Shrinks the active limb prefix by log10((d - 1)!) to halve total work.
 *   - Outputs decimal digits in O(W) linear time with no radix conversion.
 */

#if defined(__FAST_MATH__)
#error "ecalc requires exact floating-point rounding; do not compile with -ffast-math"
#endif

#include <sys/types.h>
#include <sys/time.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <tmpmem.h>

#define ECALC_PAGE       1024  /* Matches 2.11BSD UFS 1 KiB filesystem block */
#define ECALC_MAX_FRAMES 28    /* 28 KiB (< 32767, fits signed 16-bit PDP-11 size) */
#define LIMBS_PER_PAGE   (ECALC_PAGE / 4)  /* 256 int32_t limbs per 1 KiB page */
#define MAX_BATCH        128
#define GUARD_LIMBS      4
#define OUT_BUF_SZ       2048

#define LN10             2.30258509299404568402
#define HALF_LN_2PI      0.91893853320467274178

/* Static storage keeps 2.11BSD data+bss deterministic and avoids malloc. */
static unsigned char tm_room[ECALC_MAX_FRAMES * ECALC_PAGE];
static double        page_f[LIMBS_PER_PAGE];
static double        batch_d[MAX_BATCH];
static double        batch_inv[MAX_BATCH];
static double        batch_rem[MAX_BATCH];
static char          out_buf[OUT_BUF_SZ];

static const char DIGITS_2[201] =
	"0001020304050607080910111213141516171819"
	"2021222324252627282930313233343536373839"
	"4041424344454647484950515253545556575859"
	"6061626364656667686970717273747576777879"
	"8081828384858687888990919293949596979899";

/* ==================== Arithmetic Kernels ==================== */

#ifdef pdp11
/* Implemented in fp11_div.s using hardware MODD and page-level SETL/SETI. */
extern double fp11_div_pass(double *f, int n, double base,
                            double d, double inv, double rem);
extern void   fp11_unpack_i32(const int32_t *src, double *dst, int n);
extern void   fp11_pack_i32(const double *src, int32_t *dst, int n);
#else
static double fp11_div_pass(double *f, int n, double base,
                            double d, double inv, double rem)
{
	int i;

	for (i = 0; i < n; i++) {
		double p = rem * base + f[i];
		double q = floor(p * inv);
		f[i] = q;
		rem = p - q * d;
	}
	return rem;
}

static void fp11_unpack_i32(const int32_t *src, double *dst, int n)
{
	int i;

	for (i = 0; i < n; i++)
		dst[i] = (double)src[i];
}

static void fp11_pack_i32(const double *src, int32_t *dst, int n)
{
	int i;

	for (i = 0; i < n; i++)
		dst[i] = (int32_t)src[i];
}
#endif

/* Return the smallest representable double strictly greater than positive x. */
static double nextup_pos(double x)
{
#ifdef pdp11
	/*
	 * PDP-11 D-float layout in memory: four 16-bit words ordered most-
	 * significant first (w[0] holds sign, 8-bit exponent, and top 7
	 * mantissa bits; w[3] holds the lowest 16 mantissa bits). Adding 1
	 * with carry across w[3]..w[0] steps by exactly +1 ULP, including
	 * across exponent boundaries.
	 */
	union {
		double   d;
		uint16_t w[4];
	} u;

	u.d = x;
	if (++u.w[3] == 0)
		if (++u.w[2] == 0)
			if (++u.w[1] == 0)
				u.w[0]++;
	return u.d;
#else
	return nextafter(x, HUGE_VAL);
#endif
}

/* ==================== Precision Helpers ==================== */

/* Natural log of n!, accurate for both small and large n using only log(). */
static double ln_factorial(uint32_t n)
{
	double s, v, inv;
	uint32_t k;

	if (n <= 1)
		return 0.0;
	if (n <= 20) {
		s = 0.0;
		for (k = 2; k <= n; k++)
			s += log((double)k);
		return s;
	}
	v = (double)n;
	inv = 1.0 / v;
	return (v + 0.5) * log(v) - v + HALF_LN_2PI
	       + inv * (1.0 / 12.0 - inv * inv / 360.0);
}

static uint32_t exact_decimal_digits(uint32_t terms)
{
	if (terms <= 1)
		return 0;
	return (uint32_t)floor(ln_factorial(terms) / LN10);
}

/* Smallest term count n whose Taylor sum guarantees at least `digits` digits. */
static uint32_t terms_for_digits(uint32_t digits)
{
	uint32_t lo, hi, mid;

	if (digits == 0)
		return 1;
	lo = 2;
	hi = 8;
	while (exact_decimal_digits(hi) < digits) {
		if (hi > 9000000UL)
			return 18000000UL;
		hi *= 2;
	}
	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		if (exact_decimal_digits(mid) < digits)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/* Choose decimal radix (7, 8, or 9 digits/limb) and matching safe max_D. */
static int select_radix(uint32_t terms, int *base_digits_out,
                        double *base_out, double *max_d_out)
{
#ifdef pdp11
	/* PDP-11 D-float has 56-bit mantissa; MODD is exact for B * D <= 2^54. */
	if (terms <= 13400UL) {
		*base_digits_out = 8;
		*base_out        = 100000000.0;
		*max_d_out       = 180000000.0;
		return 0;
	}
	if (terms <= 42400UL) {
		*base_digits_out = 7;
		*base_out        = 10000000.0;
		*max_d_out       = 1800000000.0;
		return 0;
	}
	if (terms <= 18000000UL) {
		*base_digits_out = 9;
		*base_out        = 1000000000.0;
		*max_d_out       = 18000000.0;
		return 0;
	}
#else
	/* IEEE-754 double has 53-bit mantissa; floor(p * inv) is exact for B * D <= 2^51. */
	if (terms <= 4740UL) {
		*base_digits_out = 8;
		*base_out        = 100000000.0;
		*max_d_out       = 22500000.0;
		return 0;
	}
	if (terms <= 15000UL) {
		*base_digits_out = 7;
		*base_out        = 10000000.0;
		*max_d_out       = 225000000.0;
		return 0;
	}
	if (terms <= 2250000UL) {
		*base_digits_out = 9;
		*base_out        = 1000000000.0;
		*max_d_out       = 2250000.0;
		return 0;
	}
	if (terms <= 22500000UL) {
		*base_digits_out = 8;
		*base_out        = 100000000.0;
		*max_d_out       = 22500000.0;
		return 0;
	}
#endif
	return -1;
}

/* ==================== Core Computation ==================== */

struct calc_stats {
	int      base_digits;
	uint32_t digits;
	uint32_t total_limbs;
	uint32_t total_pages;
	uint32_t groups;
};

static int compute_e(struct tmpmem *tm, uint32_t terms, int batch_cap,
                     struct calc_stats *st)
{
	int base_digits;
	double base, max_d, total_digits_stored;
	uint32_t digits, total_limbs, d;

	if (select_radix(terms, &base_digits, &base, &max_d) < 0) {
		fprintf(stderr, "ecalc: term count %lu exceeds supported limit\n",
		        (unsigned long)terms);
		return -1;
	}

	digits = exact_decimal_digits(terms);
	total_limbs = (digits > 0)
	              ? ((digits + (uint32_t)base_digits - 1) / (uint32_t)base_digits
	                 + GUARD_LIMBS)
	              : 0;

	st->base_digits = base_digits;
	st->digits      = digits;
	st->total_limbs = total_limbs;
	st->total_pages = (total_limbs + LIMBS_PER_PAGE - 1) / LIMBS_PER_PAGE;
	st->groups      = 0;

	if (terms < 2 || total_limbs == 0)
		return 0;

	total_digits_stored = (double)total_limbs * (double)base_digits;
	d = terms;

	while (d >= 2) {
		int cnt = 0;
		uint32_t min_d = d;
		double need_digits;
		uint32_t active_limbs, active_pages, p;

		/* Build up to batch_cap grouped divisors on the fly (no heap). */
		while (d >= 2 && cnt < batch_cap) {
			double D = (double)d;
			double N = 1.0;
			uint32_t cur = d;

			while (cur > 2) {
				uint32_t next = cur - 1;
				double Dn = D * (double)next;
				if (Dn > max_d)
					break;
				N += D;
				D = Dn;
				cur = next;
			}
			batch_d[cnt]   = D;
			batch_inv[cnt] = nextup_pos(1.0 / D);
			batch_rem[cnt] = N;
			min_d = cur;
			cnt++;
			st->groups++;
			d = cur - 1;
		}

		/*
		 * Truncation error at divisor min_d is later divided by (min_d - 1)!,
		 * so limbs past need_digits remain zero and can be skipped.
		 */
		need_digits = total_digits_stored
		              - (ln_factorial(min_d - 1) / LN10) + 20.0;
		if (need_digits < (double)base_digits)
			active_limbs = 1;
		else {
			double lim = ceil(need_digits / (double)base_digits);
			active_limbs = (lim >= (double)total_limbs)
			               ? total_limbs : (uint32_t)lim;
		}
		active_pages = (active_limbs + LIMBS_PER_PAGE - 1) / LIMBS_PER_PAGE;

		for (p = 0; p < active_pages; p++) {
			int32_t *raw;
			int n, k;

			n = (p + 1 == active_pages)
			    ? (int)(active_limbs - p * LIMBS_PER_PAGE)
			    : LIMBS_PER_PAGE;
			raw = (int32_t *)tmpmem_get(tm, (unsigned long)p, 1);
			if (raw == (int32_t *)0) {
				fprintf(stderr, "ecalc: /tmp paging I/O failed\n");
				return -1;
			}

			fp11_unpack_i32(raw, page_f, n);
			for (k = 0; k < cnt; k++) {
				batch_rem[k] = fp11_div_pass(page_f, n, base,
				                             batch_d[k], batch_inv[k],
				                             batch_rem[k]);
			}
			fp11_pack_i32(page_f, raw, n);
		}
	}

	return 0;
}

/* ==================== Linear-Time Decimal Output ==================== */

static void fmt_u32_fixed(char *dst, uint32_t v, int width)
{
	int pos = width;

	while (pos >= 2) {
		uint32_t q = v / 100;
		unsigned int r = (unsigned int)(v - q * 100);
		pos -= 2;
		dst[pos]     = DIGITS_2[r * 2];
		dst[pos + 1] = DIGITS_2[r * 2 + 1];
		v = q;
	}
	if (pos == 1)
		dst[0] = (char)('0' + v);
}

static int print_fraction(struct tmpmem *tm, const struct calc_stats *st, FILE *out)
{
	uint32_t rem_digits = st->digits;
	uint32_t print_limbs, print_pages, p;
	int opos = 0;

	fputs("e = 2.", out);
	if (rem_digits == 0) {
		fputc('\n', out);
		return 0;
	}

	print_limbs = (rem_digits + (uint32_t)st->base_digits - 1)
	              / (uint32_t)st->base_digits;
	print_pages = (print_limbs + LIMBS_PER_PAGE - 1) / LIMBS_PER_PAGE;

	for (p = 0; p < print_pages; p++) {
		const int32_t *raw;
		int n, i;

		n = (p + 1 == print_pages)
		    ? (int)(print_limbs - p * LIMBS_PER_PAGE)
		    : LIMBS_PER_PAGE;
		raw = (const int32_t *)tmpmem_get(tm, (unsigned long)p, 0);
		if (raw == (const int32_t *)0) {
			fprintf(stderr, "ecalc: /tmp read failed during output\n");
			return -1;
		}

		for (i = 0; i < n && rem_digits > 0; i++) {
			char tmp[12];
			int take = (rem_digits < (uint32_t)st->base_digits)
			           ? (int)rem_digits : st->base_digits;

			fmt_u32_fixed(tmp, (uint32_t)raw[i], st->base_digits);
			if (opos + take > OUT_BUF_SZ) {
				if (fwrite(out_buf, 1, (size_t)opos, out) != (size_t)opos)
					return -1;
				opos = 0;
			}
			memcpy(out_buf + opos, tmp, (size_t)take);
			opos += take;
			rem_digits -= (uint32_t)take;
		}
	}

	if (opos > 0) {
		if (fwrite(out_buf, 1, (size_t)opos, out) != (size_t)opos)
			return -1;
	}
	fputc('\n', out);
	if (fflush(out) != 0)
		return -1;
	return 0;
}

/* ==================== Self-Test (-T) ==================== */

static int run_self_test(void)
{
	/* First 100 fractional digits of e = 2.7182818284... */
	static const char REF_100[] =
		"71828182845904523536028747135266249775724709369995"
		"95749669676277240766303535475945713821785251664274";
	struct tmpmem tm;
	struct calc_stats st;
	int32_t *raw;
	unsigned long p;
	char got[120];
	int pos, i, fail = 0;

	/* 1. Test tmpmem RAM + forced /tmp spill, eviction, and dirty writeback. */
	if (tmpmem_init(&tm, tm_room, ECALC_PAGE, 3) < 0) {
		fprintf(stderr, "self-test: tmpmem_init(3) failed\n");
		return 1;
	}
	for (p = 0; p < 8; p++) {
		raw = (int32_t *)tmpmem_get(&tm, p, 1);
		if (!raw) {
			fprintf(stderr, "self-test: tmpmem write page %lu failed\n", p);
			tmpmem_close(&tm);
			return 1;
		}
		raw[0]   = (int32_t)(0x12340000L + (long)p);
		raw[255] = (int32_t)(0x56780000L + (long)(p * 17));
	}
	if (tm.spills == 0) {
		fprintf(stderr, "self-test: expected /tmp spills with 3 frames\n");
		fail = 1;
	}
	for (p = 0; p < 8; p++) {
		raw = (int32_t *)tmpmem_get(&tm, p, 0);
		if (!raw || raw[0] != (int32_t)(0x12340000L + (long)p)
		    || raw[255] != (int32_t)(0x56780000L + (long)(p * 17))) {
			fprintf(stderr, "self-test: tmpmem verify page %lu mismatch\n", p);
			fail = 1;
			break;
		}
	}
	tmpmem_close(&tm);
	if (fail)
		return 1;

	/* 2. Test fp11_unpack_i32 / fp11_div_pass / fp11_pack_i32 on 1/7. */
	{
		int32_t iv[4];
		double fv[4];
		double inv = nextup_pos(1.0 / 7.0);
		double rem;

		iv[0] = 0; iv[1] = 0; iv[2] = 0; iv[3] = 0;
		fp11_unpack_i32(iv, fv, 4);
		rem = fp11_div_pass(fv, 4, 100000000.0, 7.0, inv, 1.0);
		fp11_pack_i32(fv, iv, 4);
		if (iv[0] != 14285714L || iv[1] != 28571428L
		    || iv[2] != 57142857L || iv[3] != 14285714L || rem != 2.0) {
			fprintf(stderr, "self-test: 1/7 kernel mismatch\n");
			return 1;
		}
	}

	/* 3. Compute e for 100 terms in RAM mode and check first 100 digits. */
	if (tmpmem_init(&tm, tm_room, ECALC_PAGE, 8) < 0) {
		fprintf(stderr, "self-test: tmpmem_init(8) failed\n");
		return 1;
	}
	if (compute_e(&tm, 100, 64, &st) != 0) {
		tmpmem_close(&tm);
		return 1;
	}
	raw = (int32_t *)tmpmem_get(&tm, 0, 0);
	pos = 0;
	for (i = 0; pos < 100; i++) {
		char tmp[12];
		int take = (100 - pos < st.base_digits) ? (100 - pos) : st.base_digits;
		fmt_u32_fixed(tmp, (uint32_t)raw[i], st.base_digits);
		memcpy(got + pos, tmp, (size_t)take);
		pos += take;
	}
	got[100] = '\0';
	tmpmem_close(&tm);
	if (memcmp(got, REF_100, 100) != 0) {
		fprintf(stderr, "self-test: e(100) mismatch\n  got: %.100s\n  ref: %.100s\n",
		        got, REF_100);
		return 1;
	}

	/* 4. Compute e for 2000 terms (~5735 digits = 3 pages) forced into 2 frames. */
	if (tmpmem_init(&tm, tm_room, ECALC_PAGE, 2) < 0) {
		fprintf(stderr, "self-test: tmpmem_init(2) failed\n");
		return 1;
	}
	if (compute_e(&tm, 2000, 64, &st) != 0) {
		tmpmem_close(&tm);
		return 1;
	}
	if (tm.spills == 0 || tm.loads == 0) {
		fprintf(stderr, "self-test: expected spills and loads at 2000 terms / 2 frames\n");
		tmpmem_close(&tm);
		return 1;
	}
	raw = (int32_t *)tmpmem_get(&tm, 0, 0);
	pos = 0;
	for (i = 0; pos < 100; i++) {
		char tmp[12];
		int take = (100 - pos < st.base_digits) ? (100 - pos) : st.base_digits;
		fmt_u32_fixed(tmp, (uint32_t)raw[i], st.base_digits);
		memcpy(got + pos, tmp, (size_t)take);
		pos += take;
	}
	tmpmem_close(&tm);
	if (memcmp(got, REF_100, 100) != 0) {
		fprintf(stderr, "self-test: paged e(2000) mismatch\n");
		return 1;
	}

	printf("self-test: ok\n");
	return 0;
}

/* ==================== CLI & Main ==================== */

static int parse_u32(const char *s, uint32_t *out)
{
	char *end = (char *)0;
	unsigned long v;

	if (!s || s[0] == '\0' || s[0] == '-' || s[0] == '+')
		return 0;
	errno = 0;
	v = strtoul(s, &end, 10);
	if (errno == ERANGE || end == s || *end != '\0' || v > 0xffffffffUL)
		return 0;
	*out = (uint32_t)v;
	return 1;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-t terms | -d digits] [-b batch] [-m frames] [-o file] [-q] [-v]\n"
		"       %s -T | -h\n"
		"  -t terms   Taylor terms (default: 1000)\n"
		"  -d digits  Target fractional decimal digits\n"
		"  -b batch   Grouped divisors per page sweep (1..%d, default: %d)\n"
		"  -m frames  Resident 1 KiB tmpmem frames (2..%d, default: %d)\n"
		"  -o file    Write output to file instead of stdout\n"
		"  -q         Quiet (suppress stderr summary)\n"
		"  -v         Verbose (include radix and /tmp paging stats)\n"
		"  -T         Run built-in self-test and exit\n"
		"  -h         Show this help\n",
		prog, prog, MAX_BATCH, MAX_BATCH,
		ECALC_MAX_FRAMES, ECALC_MAX_FRAMES);
}

int main(int argc, char **argv)
{
	uint32_t terms = 1000;
	uint32_t req_digits = 0;
	int have_terms = 0;
	int have_digits = 0;
	int batch = MAX_BATCH;
	int frames = ECALC_MAX_FRAMES;
	int quiet = 0;
	int verbose = 0;
	const char *out_path = (const char *)0;
	int ch;
	struct tmpmem tm;
	struct calc_stats st;
	struct timeval tv0, tv1;
	FILE *out = stdout;
	uint32_t tmp_val;

	while ((ch = getopt(argc, argv, "t:d:b:m:o:qvTh")) != -1) {
		switch (ch) {
		case 't':
			if (!parse_u32(optarg, &terms) || terms == 0) {
				fprintf(stderr, "ecalc: invalid terms '%s'\n", optarg);
				return 2;
			}
			have_terms = 1;
			break;
		case 'd':
			if (!parse_u32(optarg, &req_digits)) {
				fprintf(stderr, "ecalc: invalid digits '%s'\n", optarg);
				return 2;
			}
			have_digits = 1;
			break;
		case 'b':
			if (!parse_u32(optarg, &tmp_val) || tmp_val < 1
			    || tmp_val > MAX_BATCH) {
				fprintf(stderr, "ecalc: batch must be 1..%d\n", MAX_BATCH);
				return 2;
			}
			batch = (int)tmp_val;
			break;
		case 'm':
			if (!parse_u32(optarg, &tmp_val) || tmp_val < 2
			    || tmp_val > ECALC_MAX_FRAMES) {
				fprintf(stderr, "ecalc: frames must be 2..%d\n",
				        ECALC_MAX_FRAMES);
				return 2;
			}
			frames = (int)tmp_val;
			break;
		case 'o':
			out_path = optarg;
			break;
		case 'q':
			quiet = 1;
			break;
		case 'v':
			verbose = 1;
			break;
		case 'T':
			return run_self_test();
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 2;
		}
	}

	if (optind < argc) {
		usage(argv[0]);
		return 2;
	}
	if (have_terms && have_digits) {
		fprintf(stderr, "ecalc: specify either -t or -d, not both\n");
		return 2;
	}
	if (have_digits)
		terms = terms_for_digits(req_digits);

	if (out_path) {
		out = fopen(out_path, "w");
		if (!out) {
			perror(out_path);
			return 1;
		}
	}

	if (tmpmem_init(&tm, tm_room, ECALC_PAGE, frames) < 0) {
		fprintf(stderr, "ecalc: tmpmem_init failed\n");
		if (out_path)
			fclose(out);
		return 1;
	}
	gettimeofday(&tv0, (struct timezone *)0);

	if (compute_e(&tm, terms, batch, &st) != 0) {
		tmpmem_close(&tm);
		if (out_path)
			fclose(out);
		return 1;
	}

	if (have_digits && req_digits < st.digits)
		st.digits = req_digits;

	if (print_fraction(&tm, &st, out) != 0) {
		tmpmem_close(&tm);
		if (out_path)
			fclose(out);
		return 1;
	}

	gettimeofday(&tv1, (struct timezone *)0);
	tmpmem_close(&tm);
	if (out_path && fclose(out) != 0) {
		perror(out_path);
		return 1;
	}

	if (!quiet) {
		double elapsed = (double)(tv1.tv_sec - tv0.tv_sec)
		                 + (double)(tv1.tv_usec - tv0.tv_usec) * 1e-6;
		fprintf(stderr, "ecalc: %lu terms -> %lu digits in %.2f s\n",
		        (unsigned long)terms, (unsigned long)st.digits, elapsed);
		if (verbose) {
			fprintf(stderr,
			        "ecalc: base=10^%d limbs=%lu pages=%lu groups=%lu "
			        "frames=%d tmp_spills=%lu tmp_loads=%lu\n",
			        st.base_digits,
			        (unsigned long)st.total_limbs,
			        (unsigned long)st.total_pages,
			        (unsigned long)st.groups,
			        frames,
			        tm.spills,
			        tm.loads);
		}
	}

	return 0;
}
