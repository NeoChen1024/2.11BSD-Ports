/ fp11_div.s - FP11-C D-float inner kernels for ecalc (2.11BSD / kas syntax).
/
/ Uses only caller-saved registers (r0, r1, fr0-fr5) where possible so no
/ csv/cret frame overhead is paid. Assumes standard 2.11BSD FP11 default mode
/ (double precision, 16-bit integer) on entry and restores it on exit.

.globl	_fp11_div_pass
.globl	_fp11_unpack_i32
.globl	_fp11_pack_i32

.text
.even

/ double fp11_div_pass(double *f, int n, double base, double d, double inv, double rem)
/
/ Computes, for i = 0 .. n-1:
/   p    = rem * base + f[i]
/   q    = floor(p * inv)        via hardware MODD (59-bit chopped product)
/   f[i] = q
/   rem  = p - q * d
/ Returns the final remainder in fr0.
/
/ Stack on entry (standard 2.11BSD cc / kb11cc ABI):
/   (sp)    return pc
/   2.(sp)  f       (2 bytes)
/   4.(sp)  n       (2 bytes)
/   6.(sp)  base    (8 bytes)
/   14.(sp) d       (8 bytes)
/   22.(sp) inv     (8 bytes)
/   30.(sp) rem     (8 bytes)
_fp11_div_pass:
	mov	2.(sp),r0
	mov	4.(sp),r1
	movf	30.(sp),fr0
	tst	r1
	ble	2f
	movf	6.(sp),fr1
	movf	fr1,fr4		/ fr4 = base
	movf	14.(sp),fr1
	movf	fr1,fr5		/ fr5 = d
	movf	22.(sp),fr3	/ fr3 = inv
1:
	mulf	fr4,fr0		/ fr0 = rem * base
	addf	(r0),fr0	/ fr0 = p = rem * base + f[i]
	movf	fr0,fr2		/ fr2 = p
	modf	fr3,fr0		/ fr1 = integer part of (p * inv) = q
	movf	fr1,(r0)+	/ f[i] = q
	mulf	fr5,fr1		/ fr1 = q * d
	subf	fr1,fr2		/ fr2 = p - q * d = new rem
	movf	fr2,fr0
	sob	r1,1b
2:
	rts	pc

/ void fp11_unpack_i32(const long *src, double *dst, int n)
/ Switches to SETL once for the whole page instead of per-element.
/   4.(sp) src, 6.(sp) dst, 8.(sp) n (after pushing r2)
_fp11_unpack_i32:
	mov	r2,-(sp)
	mov	4.(sp),r0
	mov	6.(sp),r1
	mov	8.(sp),r2
	tst	r2
	ble	2f
	setl
1:
	movif	(r0)+,fr0
	movf	fr0,(r1)+
	sob	r2,1b
	seti
2:
	mov	(sp)+,r2
	rts	pc

/ void fp11_pack_i32(const double *src, long *dst, int n)
/   4.(sp) src, 6.(sp) dst, 8.(sp) n (after pushing r2)
_fp11_pack_i32:
	mov	r2,-(sp)
	mov	4.(sp),r0
	mov	6.(sp),r1
	mov	8.(sp),r2
	tst	r2
	ble	2f
	setl
1:
	movf	(r0)+,fr0
	movfi	fr0,(r1)+
	sob	r2,1b
	seti
2:
	mov	(sp)+,r2
	rts	pc
