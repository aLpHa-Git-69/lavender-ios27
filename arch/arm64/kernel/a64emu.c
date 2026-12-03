/*
 * The instructions of arm64e user code that a Cortex-A78/A55 (ARMv8.2) does not have, done
 * here when one of them traps (undefined instruction from EL0).
 *
 * Darwin 26 user space is arm64e only. arch/arm64/tools/pacstrip rewrites the code sections of the dyld
 * shared cache and of the programs we ship so that pointer authentication is the identity: a
 * signature is never made and never checked (RETAB -> RET, BLRAA -> BLR, PACIA/AUTIA -> NOP,
 * PACGA -> EOR, ...). What it could not rewrite, or does not know about (code outside the sections
 * it walks, code generated at run time), arrives here, and gets the same meaning:
 *
 *   RETAA/RETAB                        return through x30
 *   BRAA/BRAB/BRAAZ/BRABZ              branch to Xn
 *   BLRAA/BLRAB/BLRAAZ/BLRABZ          call Xn
 *   PAC* / AUT* (register forms), XPACI/XPACD    nothing (the pointer stays as it is)
 *   PACGA Xd, Xn, Xm                   Xd = Xn ^ Xm (register 31 the zero register, as pacstrip's EOR)
 *   LDRAA/LDRAB                        LDR of 64 bits, with the pre-index writeback
 *   LDAPUR, LDAPURS, STLUR (RCPC2)     the access, with a barrier for the acquire or release order
 *   FJCVTZS (JSCVT)                    JavaScript's double -> int32, Z when exact
 *   SB                                 nothing (the exception return is a context synchronization)
 *
 * Anything else stays an undefined instruction (EXC_BAD_INSTRUCTION), as before. The first few
 * emulations of each kind are logged with the process and the address.
 */
#include <mach/mach_types.h>
#include <mach/arm/thread_status.h>
#include <kern/task.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>

bool hakios_a64emu(arm_context_t *context);

enum {
	EMU_RET, EMU_BR, EMU_BLR, EMU_PAC, EMU_PACGA, EMU_LDRA, EMU_RCPC2, EMU_FJCVTZS, EMU_SB,
	EMU_CAS, EMU_CASP, EMU_LDOP, EMU_LDAPR, EMU_DCCVAP,
	EMU_FP16, EMU_RDM, EMU_DOTPROD, EMU_FCMA, EMU_FLAGM, EMU_KINDS
};
static const char *const emu_names[EMU_KINDS] = {
	"RETAA/RETAB", "BRAA*", "BLRAA*", "PAC/AUT", "PACGA", "LDRAA/LDRAB", "LDAPUR/STLUR", "FJCVTZS", "SB",
	"CAS*", "CASP*", "LD*/SWP*", "LDAPR*", "DC CVAP/CVADP",
	"FP16", "SQRDMLAH/SH", "SDOT/UDOT", "FCMLA/FCADD", "FlagM"
};
static uint64_t emu_count[EMU_KINDS];
static LCK_GRP_DECLARE(a64emu_lck_grp, "a64emu");
static LCK_MTX_DECLARE(a64emu_lse_mtx, &a64emu_lck_grp);

static uint64_t
xreg(arm_saved_state_t *ss, unsigned n, bool sp)
{
	if (n == 31) {
		return sp ? get_saved_state_sp(ss) : 0;
	}
	return get_saved_state_reg(ss, n);
}

static void
set_xreg(arm_saved_state_t *ss, unsigned n, uint64_t value, bool sp)
{
	if (n == 31) {
		if (sp) {
			set_saved_state_sp(ss, value);
		}
		return;
	}
	set_saved_state_reg(ss, n, value);
}

/*
 * The emulated loads and stores. An access of 4 or 8 bytes at an address that is a multiple of its size is one
 * access, as the instruction's own would be: copyin() and copyout() go a byte at a time under 16 bytes, and another
 * thread would see, or make, a value half old and half new -- a pointer or a counter of a lock-free structure torn.
 * (A load of 2 bytes reads the word they are in; a store of 2 bytes, or anything not so aligned, is a plain copy.)
 */
static int
user_load(user_addr_t address, uint64_t *value, unsigned size)
{
	uint32_t word;
	int error;

	*value = 0;
	if (size == 8 && (address & 7) == 0) {
		return copyin_atomic64(address, value);
	}
	if ((size == 4 && (address & 3) == 0) || (size == 2 && (address & 1) == 0)) {
		error = copyin_atomic32(address & ~(user_addr_t)3, &word);
		if (error == 0) {
			*value = size == 4 ? word : (word >> ((address & 2) * 8)) & 0xffff;
		}
		return error;
	}
	return copyin(address, value, size);
}

static int
user_store(user_addr_t address, uint64_t value, unsigned size)
{
	if (size == 8 && (address & 7) == 0) {
		return copyout_atomic64(value, address);
	}
	if (size == 4 && (address & 3) == 0) {
		return copyout_atomic32((uint32_t)value, address);
	}
	return copyout(&value, address, size);
}

/* JavaScript's ToInt32 of a double, as FJCVTZS: the result modulo 2^32, and whether it was exact */
static uint32_t
js_int32(uint64_t bits, bool *exact)
{
	bool negative = (bits >> 63) != 0;
	int exponent = (int)((bits >> 52) & 0x7ff);
	uint64_t fraction = bits & ((1ULL << 52) - 1);
	uint64_t mantissa = fraction | (1ULL << 52), integer;
	uint32_t result;
	bool inexact, overflow;

	if (exponent == 0x7ff) {                        /* infinity, NaN */
		*exact = false;
		return 0;
	}
	if (exponent == 0) {                            /* zero, subnormal */
		*exact = fraction == 0 && !negative;    /* (-0 is not exact) */
		return 0;
	}
	int shift = exponent - 1075;
	if (shift >= 0) {                               /* |value| >= 2^52: an integer, out of range */
		result = shift < 32 ? (uint32_t)(mantissa << shift) : 0;
		*exact = false;
		return negative ? (uint32_t)-result : result;
	}
	if (-shift >= 64) {
		integer = 0;
		inexact = true;
	} else {
		integer = mantissa >> -shift;
		inexact = (mantissa & ((1ULL << -shift) - 1)) != 0;
	}
	overflow = integer > (negative ? 0x80000000ULL : 0x7fffffffULL);
	result = (uint32_t)integer;
	*exact = !inexact && !overflow && !(negative && integer == 0);
	return negative ? (uint32_t)-result : result;
}

/* ---- Pure-integer IEEE-754 binary16 (FP16) & SIMD helpers (EL1 -mgeneral-regs-only safe) ---- */

static inline bool
a64_cond_holds(uint32_t cpsr, unsigned cond)
{
	bool n = (cpsr >> 31) & 1, z = (cpsr >> 30) & 1, c = (cpsr >> 29) & 1, v = (cpsr >> 28) & 1;
	bool res;

	switch (cond >> 1) {
	case 0: res = z; break;
	case 1: res = c; break;
	case 2: res = n; break;
	case 3: res = v; break;
	case 4: res = c && !z; break;
	case 5: res = (n == v); break;
	case 6: res = (n == v) && !z; break;
	default: res = true; break;
	}
	return ((cond & 1) && (cond < 14)) ? !res : res;
}

static inline void
vreg_read_h(const arm_context_t *ctx, unsigned r, uint16_t out[8])
{
	__builtin_memcpy(out, &ctx->ns.ns_64.v.q[r], 16);
}

static inline void
vreg_write_h(arm_context_t *ctx, unsigned r, const uint16_t in[8], unsigned lanes)
{
	uint16_t tmp[8] = { 0 };

	for (unsigned i = 0; i < lanes; i++) {
		tmp[i] = in[i];
	}
	__builtin_memcpy(&ctx->ns.ns_64.v.q[r], tmp, 16);
}

static inline uint16_t
hreg_get(const arm_context_t *ctx, unsigned r)
{
	uint16_t h[8];

	vreg_read_h(ctx, r, h);
	return h[0];
}

static inline void
hreg_set(arm_context_t *ctx, unsigned r, uint16_t val)
{
	uint16_t h[8] = { val, 0, 0, 0, 0, 0, 0, 0 };

	__builtin_memcpy(&ctx->ns.ns_64.v.q[r], h, 16);
}

static inline void
vreg_read_s(const arm_context_t *ctx, unsigned r, uint32_t out[4])
{
	__builtin_memcpy(out, &ctx->ns.ns_64.v.q[r], 16);
}

static inline void
vreg_write_s(arm_context_t *ctx, unsigned r, const uint32_t in[4], unsigned lanes)
{
	uint32_t tmp[4] = { 0 };

	for (unsigned i = 0; i < lanes; i++) {
		tmp[i] = in[i];
	}
	__builtin_memcpy(&ctx->ns.ns_64.v.q[r], tmp, 16);
}

static inline void
vreg_read_b(const arm_context_t *ctx, unsigned r, uint8_t out[16])
{
	__builtin_memcpy(out, &ctx->ns.ns_64.v.q[r], 16);
}

#define FP16_QNAN 0x7e00U
#define FP16_PINF 0x7c00U
#define FP16_ONE  0x3c00U

static inline bool fp16_is_nan(uint16_t h) { return (h & 0x7fffU) > 0x7c00U; }
static inline bool fp16_is_inf(uint16_t h) { return (h & 0x7fffU) == 0x7c00U; }
static inline bool fp16_is_zero(uint16_t h) { return (h & 0x7fffU) == 0; }
static inline uint16_t fp16_qnan_of(uint16_t h) { return (uint16_t)(h | 0x0200U); }
static inline uint16_t fp16_abs(uint16_t h) { return (uint16_t)(h & 0x7fffU); }
static inline uint16_t fp16_neg(uint16_t h) { return (uint16_t)(h ^ 0x8000U); }

static inline uint16_t
fp16_expand_imm8(uint8_t imm8)
{
	uint16_t s = (uint16_t)((imm8 >> 7) & 1U) << 15;
	uint16_t b = (uint16_t)((imm8 >> 6) & 1U);
	uint16_t exp = (uint16_t)((((b ^ 1U) << 4) | (b ? 0x0cU : 0U) | ((imm8 >> 4) & 3U)) << 10);
	uint16_t frac = (uint16_t)((imm8 & 0x0fU) << 6);

	return (uint16_t)(s | exp | frac);
}

/* Unpack finite non-zero fp16: value = (-1)^sign * sig * 2^(exp - 10), with sig in [1024..2047]. */
static inline void
fp16_unpack(uint16_t h, int *sign, int *exp, uint32_t *sig)
{
	unsigned e = (h >> 10) & 0x1fU;
	uint32_t m = h & 0x3ffU;

	*sign = (h >> 15) & 1;
	if (e == 0) {
		int ex = -14;
		while ((m & 0x400U) == 0) {
			m <<= 1;
			ex--;
		}
		*exp = ex;
		*sig = m;
	} else {
		*exp = (int)e - 15;
		*sig = m | 0x400U;
	}
}

/*
 * Pack signed value (-1)^sign * (sig * 2^-3) * 2^(exp - 10) into IEEE-754 binary16 (round-to-nearest-even).
 * Caller supplies sig normalized so bit 13 (0x2000) is the leading 1 (11 sig bits in [13:3], GRS in [2:0]),
 * or sig == 0.
 */
static uint16_t
fp16_pack_grs(int sign, int exp, uint32_t sig)
{
	uint16_t sbit = (uint16_t)(sign ? 0x8000U : 0U);

	if (sig == 0) {
		return sbit;
	}
	while (sig >= (1U << 14)) {
		uint32_t sticky = sig & 1U;
		sig = (sig >> 1) | sticky;
		exp++;
	}
	while (sig < (1U << 13)) {
		sig <<= 1;
		exp--;
	}
	/* Now bit 13 is 1, value = sig * 2^(exp - 13). Subnormal threshold: exp < -14. */
	if (exp < -14) {
		int shift = -14 - exp;
		if (shift >= 15) {
			sig = (sig != 0) ? 1U : 0U;
		} else {
			uint32_t lost_mask = (1U << shift) - 1U;
			uint32_t sticky = (sig & lost_mask) != 0 ? 1U : 0U;
			sig = (sig >> shift) | sticky;
		}
		exp = -15;
	}
	/* Round to nearest even on low 3 bits (G=bit2, R=bit1, S=bit0). */
	uint32_t grs = sig & 7U;
	uint32_t mant = sig >> 3;
	if (grs > 4U || (grs == 4U && (mant & 1U) != 0)) {
		mant++;
		if (exp == -15 && mant == 0x400U) {
			exp = -14;
		} else if (mant == 0x800U) {
			mant >>= 1;
			exp++;
		}
	}
	if (exp > 15) {
		return (uint16_t)(sbit | FP16_PINF);
	}
	if (exp == -15) {
		return (uint16_t)(sbit | (mant & 0x3ffU));
	}
	return (uint16_t)(sbit | ((uint16_t)(exp + 15) << 10) | (mant & 0x3ffU));
}

static uint16_t
fp16_nan2(uint16_t a, uint16_t b)
{
	/* ARMv8: if either is SNaN, prefer first SNaN; else first QNaN. */
	bool a_nan = fp16_is_nan(a), b_nan = fp16_is_nan(b);
	if (a_nan && (a & 0x0200U) == 0) {
		return fp16_qnan_of(a);
	}
	if (b_nan && (b & 0x0200U) == 0) {
		return fp16_qnan_of(b);
	}
	return a_nan ? fp16_qnan_of(a) : fp16_qnan_of(b);
}

static uint16_t
fp16_add(uint16_t a, uint16_t b)
{
	int sa, sb, ea, eb;
	uint32_t ma, mb;

	if (fp16_is_nan(a) || fp16_is_nan(b)) {
		return fp16_nan2(a, b);
	}
	if (fp16_is_inf(a) || fp16_is_inf(b)) {
		if (fp16_is_inf(a) && fp16_is_inf(b) && ((a ^ b) & 0x8000U)) {
			return FP16_QNAN;
		}
		return fp16_is_inf(a) ? a : b;
	}
	if (fp16_is_zero(a)) {
		if (fp16_is_zero(b)) {
			return (a & b) & 0x8000U;
		}
		return b;
	}
	if (fp16_is_zero(b)) {
		return a;
	}
	fp16_unpack(a, &sa, &ea, &ma);
	fp16_unpack(b, &sb, &eb, &mb);
	if (ea < eb || (ea == eb && ma < mb)) {
		int ts = sa, te = ea;
		uint32_t tm = ma;
		sa = sb; ea = eb; ma = mb;
		sb = ts; eb = te; mb = tm;
	}
	ma <<= 3;
	mb <<= 3;
	int diff = ea - eb;
	if (diff >= 16) {
		mb = (mb != 0) ? 1U : 0U;
	} else if (diff > 0) {
		uint32_t sticky = (mb & ((1U << diff) - 1U)) != 0 ? 1U : 0U;
		mb = (mb >> diff) | sticky;
	}
	uint32_t res = (sa == sb) ? (ma + mb) : (ma - mb);
	if (res == 0) {
		return 0; /* +0.0 in round-to-nearest */
	}
	return fp16_pack_grs(sa, ea, res);
}

static inline uint16_t
fp16_sub(uint16_t a, uint16_t b)
{
	return fp16_add(a, fp16_neg(b));
}

static uint16_t
fp16_mul_ex(uint16_t a, uint16_t b, bool mulx)
{
	int sa, sb, ea, eb, sign;
	uint32_t ma, mb;

	if (fp16_is_nan(a) || fp16_is_nan(b)) {
		return fp16_nan2(a, b);
	}
	sign = ((a ^ b) >> 15) & 1;
	if ((fp16_is_inf(a) && fp16_is_zero(b)) || (fp16_is_zero(a) && fp16_is_inf(b))) {
		return mulx ? (uint16_t)((sign << 15) | 0x4000U) : FP16_QNAN;
	}
	if (fp16_is_inf(a) || fp16_is_inf(b)) {
		return (uint16_t)((sign << 15) | FP16_PINF);
	}
	if (fp16_is_zero(a) || fp16_is_zero(b)) {
		return (uint16_t)(sign << 15);
	}
	fp16_unpack(a, &sa, &ea, &ma);
	fp16_unpack(b, &sb, &eb, &mb);
	uint32_t prod = ma * mb; /* bit 20 or 21 is leading 1; value = prod * 2^(ea + eb - 20) */
	int exp = ea + eb;
	if (prod & (1U << 21)) {
		uint32_t sticky = (prod & 0xffU) != 0 ? 1U : 0U;
		prod = (prod >> 8) | sticky;
		exp++;
	} else {
		uint32_t sticky = (prod & 0x7fU) != 0 ? 1U : 0U;
		prod = (prod >> 7) | sticky;
	}
	return fp16_pack_grs(sign, exp, prod);
}

static inline uint16_t
fp16_mul(uint16_t a, uint16_t b)
{
	return fp16_mul_ex(a, b, false);
}

static uint16_t
fp16_div(uint16_t a, uint16_t b)
{
	int sa, sb, ea, eb, sign;
	uint32_t ma, mb;

	if (fp16_is_nan(a) || fp16_is_nan(b)) {
		return fp16_nan2(a, b);
	}
	sign = ((a ^ b) >> 15) & 1;
	if ((fp16_is_inf(a) && fp16_is_inf(b)) || (fp16_is_zero(a) && fp16_is_zero(b))) {
		return FP16_QNAN;
	}
	if (fp16_is_inf(a) || fp16_is_zero(b)) {
		return (uint16_t)((sign << 15) | FP16_PINF);
	}
	if (fp16_is_zero(a) || fp16_is_inf(b)) {
		return (uint16_t)(sign << 15);
	}
	fp16_unpack(a, &sa, &ea, &ma);
	fp16_unpack(b, &sb, &eb, &mb);
	int exp = ea - eb;
	if (ma < mb) {
		ma <<= 1;
		exp--;
	}
	uint32_t num = ma << 13;
	uint32_t q = num / mb;
	uint32_t r = num % mb;
	if (r != 0) {
		q |= 1U;
	}
	return fp16_pack_grs(sign, exp, q);
}

/* Exact fused multiply-add: a * b + c with single rounding. */
static uint16_t
fp16_fma(uint16_t a, uint16_t b, uint16_t c)
{
	int sa, sb, sc, ea, eb, ec, sp;
	uint32_t ma, mb, mc;

	if (fp16_is_nan(a) || fp16_is_nan(b) || fp16_is_nan(c)) {
		if (fp16_is_nan(a) && (a & 0x0200U) == 0) return fp16_qnan_of(a);
		if (fp16_is_nan(b) && (b & 0x0200U) == 0) return fp16_qnan_of(b);
		if (fp16_is_nan(c) && (c & 0x0200U) == 0) return fp16_qnan_of(c);
		if (fp16_is_nan(a)) return fp16_qnan_of(a);
		if (fp16_is_nan(b)) return fp16_qnan_of(b);
		return fp16_qnan_of(c);
	}
	sp = ((a ^ b) >> 15) & 1;
	if ((fp16_is_inf(a) && fp16_is_zero(b)) || (fp16_is_zero(a) && fp16_is_inf(b))) {
		return FP16_QNAN;
	}
	if (fp16_is_inf(a) || fp16_is_inf(b)) {
		if (fp16_is_inf(c) && (sp != ((c >> 15) & 1))) {
			return FP16_QNAN;
		}
		return (uint16_t)((sp << 15) | FP16_PINF);
	}
	if (fp16_is_inf(c)) {
		return c;
	}
	if (fp16_is_zero(a) || fp16_is_zero(b)) {
		if (fp16_is_zero(c)) {
			return (uint16_t)((sp & ((c >> 15) & 1)) << 15);
		}
		return c;
	}
	if (fp16_is_zero(c)) {
		return fp16_mul(a, b);
	}
	fp16_unpack(a, &sa, &ea, &ma);
	fp16_unpack(b, &sb, &eb, &mb);
	fp16_unpack(c, &sc, &ec, &mc);
	/* Product: prod * 2^(ep - 20), bit 20 or 21 set. Shift into bit 40..41 of uint64_t so we have plenty of room. */
	uint64_t prod = (uint64_t)ma * (uint64_t)mb;
	int ep = ea + eb;
	if (prod & (1ULL << 21)) {
		ep++;
		prod <<= 19; /* bit 40 set; value = prod * 2^(ep - 40) */
	} else {
		prod <<= 20; /* bit 40 set */
	}
	uint64_t cval = (uint64_t)mc << 30; /* bit 40 set; value = cval * 2^(ec - 40) */
	int top_e;
	uint64_t hi, lo;
	int sh, sl;

	if (ep > ec || (ep == ec && prod >= cval)) {
		top_e = ep; hi = prod; sh = sp; lo = cval; sl = sc;
	} else {
		top_e = ec; hi = cval; sh = sc; lo = prod; sl = sp;
	}
	int diff = top_e - ((ep > ec || (ep == ec && prod >= cval)) ? ec : ep);
	if (diff >= 50) {
		lo = (lo != 0) ? 1ULL : 0ULL;
	} else if (diff > 0) {
		uint64_t sticky = (lo & ((1ULL << diff) - 1ULL)) != 0 ? 1ULL : 0ULL;
		lo = (lo >> diff) | sticky;
	}
	uint64_t res = (sh == sl) ? (hi + lo) : (hi - lo);
	if (res == 0) {
		return 0;
	}
	/* Normalize res so leading 1 is at bit 40, then condense to bit 13 with sticky bit. */
	while (res >= (1ULL << 41)) {
		uint64_t st = res & 1ULL;
		res = (res >> 1) | st;
		top_e++;
	}
	while (res < (1ULL << 40)) {
		res <<= 1;
		top_e--;
	}
	uint32_t sticky = (res & ((1ULL << 27) - 1ULL)) != 0 ? 1U : 0U;
	uint32_t sig = (uint32_t)(res >> 27) | sticky;
	return fp16_pack_grs(sh, top_e, sig);
}

static uint16_t
fp16_sqrt(uint16_t a)
{
	int sa, ea;
	uint32_t ma;

	if (fp16_is_nan(a)) {
		return fp16_qnan_of(a);
	}
	if (fp16_is_zero(a)) {
		return a;
	}
	if (a & 0x8000U) {
		return FP16_QNAN;
	}
	if (fp16_is_inf(a)) {
		return FP16_PINF;
	}
	fp16_unpack(a, &sa, &ea, &ma);
	/* Want sqrt(ma * 2^(ea - 10)). Make (ea) even: if odd, ma <<= 1 and ea -= 1. */
	if (ea & 1) {
		ma <<= 1;
		ea--;
	}
	int exp = ea >> 1;
	/* Scale ma (11 or 12 bits) by 2^16 -> 27..28 bits; integer sqrt has bit 13 set (14 bits). */
	uint64_t rad = (uint64_t)ma << 16;
	uint64_t root = 0;
	for (int bit = 14; bit >= 0; bit--) {
		uint64_t cand = root | (1ULL << bit);
		if (cand * cand <= rad) {
			root = cand;
		}
	}
	if (root * root < rad) {
		root |= 1ULL; /* sticky bit for exactness */
	}
	return fp16_pack_grs(0, exp, (uint32_t)root);
}

/* rmode: 0=N (nearest even), 1=P (+inf), 2=M (-inf), 3=Z (zero), 4=A (nearest away) */
static uint16_t
fp16_rint(uint16_t a, unsigned rmode)
{
	int sa, ea;
	uint32_t ma;

	if (fp16_is_nan(a)) {
		return fp16_qnan_of(a);
	}
	if (fp16_is_inf(a) || fp16_is_zero(a)) {
		return a;
	}
	fp16_unpack(a, &sa, &ea, &ma);
	if (ea >= 10) {
		return a; /* already an exact integer */
	}
	uint16_t sbit = (uint16_t)(sa ? 0x8000U : 0U);
	uint32_t int_part = 0;
	bool frac_nz = false, half = false, gt_half = false;

	if (ea < 0) {
		int_part = 0;
		frac_nz = true;
		if (ea == -1) {
			half = (ma == 0x400U);
			gt_half = (ma > 0x400U);
		}
	} else {
		unsigned fbits = (unsigned)(10 - ea);
		uint32_t fmask = (1U << fbits) - 1U;
		uint32_t frac = ma & fmask;
		uint32_t half_val = 1U << (fbits - 1);
		int_part = ma >> fbits;
		frac_nz = (frac != 0);
		half = (frac == half_val);
		gt_half = (frac > half_val);
	}
	bool inc = false;
	switch (rmode) {
	case 0: inc = gt_half || (half && (int_part & 1U) != 0); break;
	case 1: inc = !sa && frac_nz; break;
	case 2: inc = sa && frac_nz; break;
	case 3: inc = false; break;
	case 4: inc = gt_half || half; break;
	}
	int_part += inc ? 1U : 0U;
	if (int_part == 0) {
		return sbit;
	}
	int nexp = 0;
	uint32_t sig = int_part;
	while (sig < (1U << 13)) {
		sig <<= 1;
		nexp++;
	}
	/* value = int_part = sig * 2^-nexp, so exponent = 13 - nexp */
	return fp16_pack_grs(sa, 13 - nexp, sig);
}

/* Convert fp16 (scaled by 2^fbits) to signed or unsigned integer of width (16, 32, or 64) with rmode. */
static uint64_t
fp16_to_int(uint16_t a, unsigned width, bool is_signed, unsigned rmode, unsigned fbits)
{
	uint64_t max_u = (width == 64) ? ~0ULL : ((1ULL << width) - 1ULL);
	int64_t max_s = (int64_t)(max_u >> 1);
	int64_t min_s = -max_s - 1LL;

	if (fp16_is_nan(a) || fp16_is_zero(a)) {
		return 0;
	}
	int sa = (a >> 15) & 1;
	if (fp16_is_inf(a)) {
		if (!is_signed) {
			return sa ? 0ULL : max_u;
		}
		return sa ? (uint64_t)min_s : (uint64_t)max_s;
	}
	int ea;
	uint32_t ma;
	fp16_unpack(a, &sa, &ea, &ma);
	/* Scaled value = (-1)^sa * ma * 2^(ea + fbits - 10). */
	int shift = ea + (int)fbits - 10;
	uint64_t mag = 0;
	bool frac_nz = false, half = false, gt_half = false;

	if (shift >= 0) {
		if (shift >= 53) {
			/* Overflow */
			if (!is_signed) return sa ? 0ULL : max_u;
			return sa ? (uint64_t)min_s : (uint64_t)max_s;
		}
		mag = (uint64_t)ma << shift;
	} else {
		int rsh = -shift;
		if (rsh > 11) {
			mag = 0;
			frac_nz = true;
		} else if (rsh == 11) {
			mag = 0;
			frac_nz = true;
			half = (ma == 0x400U);
			gt_half = (ma > 0x400U);
		} else {
			uint32_t fmask = (1U << rsh) - 1U;
			uint32_t frac = ma & fmask;
			uint32_t hval = 1U << (rsh - 1);
			mag = ma >> rsh;
			frac_nz = (frac != 0);
			half = (frac == hval);
			gt_half = (frac > hval);
		}
	}
	bool inc = false;
	switch (rmode) {
	case 0: inc = gt_half || (half && (mag & 1ULL) != 0); break;
	case 1: inc = !sa && frac_nz; break;
	case 2: inc = sa && frac_nz; break;
	case 3: inc = false; break;
	case 4: inc = gt_half || half; break;
	}
	mag += inc ? 1ULL : 0ULL;
	if (!is_signed) {
		if (sa) return 0ULL;
		return (mag > max_u) ? max_u : mag;
	}
	if (sa) {
		uint64_t limit = (uint64_t)max_s + 1ULL;
		if (mag >= limit) return (uint64_t)min_s;
		return (uint64_t)(-(int64_t)mag);
	}
	if (mag > (uint64_t)max_s) return (uint64_t)max_s;
	return mag;
}

/* Convert signed/unsigned integer (width 16, 32, or 64) divided by 2^fbits to fp16. */
static uint16_t
int_to_fp16(uint64_t raw, unsigned width, bool is_signed, unsigned fbits)
{
	uint64_t mask = (width == 64) ? ~0ULL : ((1ULL << width) - 1ULL);
	uint64_t uval = raw & mask;
	int sign = 0;

	if (is_signed && (uval & (1ULL << (width - 1)))) {
		sign = 1;
		uval = ((~uval) + 1ULL) & mask;
	}
	if (uval == 0) {
		return 0;
	}
	int msb = 63 - __builtin_clzll(uval);
	int exp = msb - (int)fbits;
	uint32_t sig;
	if (msb > 13) {
		int rsh = msb - 13;
		uint64_t sticky = (uval & ((1ULL << rsh) - 1ULL)) != 0 ? 1ULL : 0ULL;
		sig = (uint32_t)((uval >> rsh) | sticky);
	} else {
		sig = (uint32_t)(uval << (13 - msb));
	}
	return fp16_pack_grs(sign, exp, sig);
}

static uint32_t
fp16_cmp_nzcv(uint16_t a, uint16_t b)
{
	if (fp16_is_nan(a) || fp16_is_nan(b)) {
		return 0x30000000U; /* N=0 Z=0 C=1 V=1 */
	}
	if (fp16_is_zero(a) && fp16_is_zero(b)) {
		return 0x60000000U; /* N=0 Z=1 C=1 V=0 */
	}
	int sa = (a >> 15) & 1, sb = (b >> 15) & 1;
	if (a == b) {
		return 0x60000000U;
	}
	bool lt;
	if (sa != sb) {
		lt = (sa != 0);
	} else if (sa == 0) {
		lt = (a < b);
	} else {
		lt = (a > b);
	}
	return lt ? 0x80000000U : 0x20000000U;
}

static uint16_t
fp16_minmax(uint16_t a, uint16_t b, bool is_min, bool is_num)
{
	if (fp16_is_nan(a) || fp16_is_nan(b)) {
		if (is_num) {
			bool a_snan = fp16_is_nan(a) && (a & 0x0200U) == 0;
			bool b_snan = fp16_is_nan(b) && (b & 0x0200U) == 0;
			if (!a_snan && !b_snan) {
				if (!fp16_is_nan(a)) return a;
				if (!fp16_is_nan(b)) return b;
			}
		}
		return fp16_nan2(a, b);
	}
	if (fp16_is_zero(a) && fp16_is_zero(b)) {
		/* -0.0 < +0.0 */
		return is_min ? (uint16_t)(a | b) : (uint16_t)(a & b);
	}
	uint32_t nzcv = fp16_cmp_nzcv(a, b);
	bool a_lt_b = (nzcv == 0x80000000U);
	return (is_min ? a_lt_b : !a_lt_b) ? a : b;
}

static uint16_t
fp16_recpx(uint16_t a)
{
	uint16_t s = a & 0x8000U;
	unsigned e = (a >> 10) & 0x1fU;

	if (fp16_is_nan(a)) return fp16_qnan_of(a);
	if (e == 0) return (uint16_t)(s | (29U << 10));
	if (e == 31) return s;
	int ne = 30 - (int)e;
	if (ne <= 0) return s;
	return (uint16_t)(s | ((uint16_t)ne << 10));
}

static int64_t
sqrdmlh_lane(int64_t acc, int64_t a, int64_t b, unsigned bits, bool is_sub)
{
	__int128 prod = (__int128)a * (__int128)b * 2;
	__int128 sum = is_sub ? (((__int128)acc << bits) - prod) : (((__int128)acc << bits) + prod);
	__int128 rounded = (sum + ((__int128)1 << (bits - 1))) >> bits;
	__int128 maxv = ((__int128)1 << (bits - 1)) - 1;
	__int128 minv = -((__int128)1 << (bits - 1));

	if (rounded > maxv) return (int64_t)maxv;
	if (rounded < minv) return (int64_t)minv;
	return (int64_t)rounded;
}

static bool
emulate_fp16(arm_context_t *context, uint32_t instr, unsigned *kind)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc = get_saved_state_pc(ss);
	unsigned rd = instr & 31, rn = (instr >> 5) & 31, rm = (instr >> 16) & 31;

	/* ---- Scalar FP16 (ftype == 0b11, bits [23:22] == 11) ---- */
	if ((instr & 0xffe01fe0U) == 0x1ee01000U) {                     /* FMOV Hd, #imm8 */
		*kind = EMU_FP16;
		hreg_set(context, rd, fp16_expand_imm8((uint8_t)((instr >> 13) & 0xffU)));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffe07c00U) == 0x1ee04000U) {                     /* Scalar FP16 1-source */
		unsigned opc = (instr >> 15) & 0x3fU;
		uint16_t a = hreg_get(context, rn), res;

		switch (opc) {
		case 0: res = a; break;                                 /* FMOV Hd, Hn */
		case 1: res = fp16_abs(a); break;                       /* FABS */
		case 2: res = fp16_neg(a); break;                       /* FNEG */
		case 3: res = fp16_sqrt(a); break;                      /* FSQRT */
		case 8: res = fp16_rint(a, 0); break;                   /* FRINTN */
		case 9: res = fp16_rint(a, 1); break;                   /* FRINTP */
		case 10: res = fp16_rint(a, 2); break;                  /* FRINTM */
		case 11: res = fp16_rint(a, 3); break;                  /* FRINTZ */
		case 12: res = fp16_rint(a, 4); break;                  /* FRINTA */
		case 14: case 15: res = fp16_rint(a, 0); break;         /* FRINTX / FRINTI */
		default: return false;                                  /* (4/5/7 are FCVT H<->S/D, ARMv8.0) */
		}
		*kind = EMU_FP16;
		hreg_set(context, rd, res);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x7fe0fc00U) == 0x1ee00000U) {                     /* Scalar FP16 <-> Int / FMOV GP<->H */
		unsigned sf = (instr >> 31) & 1U;
		unsigned rmode = (instr >> 19) & 3U;
		unsigned opc = (instr >> 16) & 7U;
		unsigned width = sf ? 64U : 32U;

		*kind = EMU_FP16;
		if (rmode == 0 && opc == 6) {                           /* FMOV Wd/Xd, Hn */
			set_xreg(ss, rd, (uint64_t)hreg_get(context, rn), false);
		} else if (rmode == 0 && opc == 7) {                    /* FMOV Hd, Wn/Xn */
			hreg_set(context, rd, (uint16_t)(xreg(ss, rn, false) & 0xffffU));
		} else if (rmode == 0 && (opc == 2 || opc == 3)) {      /* SCVTF / UCVTF Hd, Wn/Xn */
			hreg_set(context, rd, int_to_fp16(xreg(ss, rn, false), width, opc == 2, 0));
		} else if (opc == 0 || opc == 1) {                      /* FCVT{NS,NU,PS,PU,MS,MU,ZS,ZU} Wd/Xd, Hn */
			uint64_t v = fp16_to_int(hreg_get(context, rn), width, opc == 0, rmode, 0);
			set_xreg(ss, rd, sf ? v : (v & 0xffffffffULL), false);
		} else if (rmode == 0 && (opc == 4 || opc == 5)) {      /* FCVT{AS,AU} Wd/Xd, Hn */
			uint64_t v = fp16_to_int(hreg_get(context, rn), width, opc == 4, 4, 0);
			set_xreg(ss, rd, sf ? v : (v & 0xffffffffULL), false);
		} else {
			return false;
		}
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x7fe00000U) == 0x1ec00000U) {                     /* Scalar FP16 fixed-point SCVTF/UCVTF/FCVTZS/FCVTZU */
		unsigned sf = (instr >> 31) & 1U;
		unsigned rmode = (instr >> 19) & 3U;
		unsigned opc = (instr >> 16) & 7U;
		unsigned scale = (instr >> 10) & 0x3fU;
		unsigned fbits = 64U - scale;
		unsigned width = sf ? 64U : 32U;

		if (rmode == 0 && (opc == 2 || opc == 3)) {             /* SCVTF / UCVTF Hd, Wn/Xn, #fbits */
			*kind = EMU_FP16;
			hreg_set(context, rd, int_to_fp16(xreg(ss, rn, false), width, opc == 2, fbits));
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		if (rmode == 3 && (opc == 0 || opc == 1)) {             /* FCVTZS / FCVTZU Wd/Xd, Hn, #fbits */
			uint64_t v = fp16_to_int(hreg_get(context, rn), width, opc == 0, 3, fbits);
			*kind = EMU_FP16;
			set_xreg(ss, rd, sf ? v : (v & 0xffffffffULL), false);
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
		return false;
	}
	if ((instr & 0xffe0fc07U) == 0x1ee02000U) {                     /* FCMP / FCMPE Hn, Hm|#0.0 */
		uint16_t a = hreg_get(context, rn);
		uint16_t b = (instr & (1U << 3)) ? 0 : hreg_get(context, rm);

		*kind = EMU_FP16;
		set_saved_state_cpsr(ss, (get_saved_state_cpsr(ss) & ~0xf0000000U) | fp16_cmp_nzcv(a, b));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffe00c00U) == 0x1ee00400U) {                     /* FCCMP / FCCMPE Hn, Hm, #nzcv, cond */
		unsigned cond = (instr >> 12) & 0xfU;
		uint32_t cpsr = get_saved_state_cpsr(ss);
		uint32_t flags = a64_cond_holds(cpsr, cond) ?
		    fp16_cmp_nzcv(hreg_get(context, rn), hreg_get(context, rm)) :
		    ((instr & 0xfU) << 28);

		*kind = EMU_FP16;
		set_saved_state_cpsr(ss, (cpsr & ~0xf0000000U) | flags);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffe00c00U) == 0x1ee00c00U) {                     /* FCSEL Hd, Hn, Hm, cond */
		unsigned cond = (instr >> 12) & 0xfU;
		uint16_t res = a64_cond_holds(get_saved_state_cpsr(ss), cond) ?
		    hreg_get(context, rn) : hreg_get(context, rm);

		*kind = EMU_FP16;
		hreg_set(context, rd, res);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffe00c00U) == 0x1ee00800U) {                     /* Scalar FP16 2-source */
		unsigned opc = (instr >> 12) & 0xfU;
		uint16_t a = hreg_get(context, rn), b = hreg_get(context, rm), res;

		switch (opc) {
		case 0: res = fp16_mul(a, b); break;
		case 1: res = fp16_div(a, b); break;
		case 2: res = fp16_add(a, b); break;
		case 3: res = fp16_sub(a, b); break;
		case 4: res = fp16_minmax(a, b, false, false); break;
		case 5: res = fp16_minmax(a, b, true, false); break;
		case 6: res = fp16_minmax(a, b, false, true); break;
		case 7: res = fp16_minmax(a, b, true, true); break;
		case 8: res = fp16_neg(fp16_mul(a, b)); break;          /* FNMUL */
		default: return false;
		}
		*kind = EMU_FP16;
		hreg_set(context, rd, res);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffc00000U) == 0x1fc00000U) {                     /* Scalar FP16 3-source FMADD/FMSUB/FNMADD/FNMSUB */
		unsigned o1 = (instr >> 21) & 1U, o0 = (instr >> 15) & 1U, ra = (instr >> 10) & 31U;
		uint16_t a = hreg_get(context, rn), b = hreg_get(context, rm), c = hreg_get(context, ra);

		if (o1) {
			c = fp16_neg(c);
		}
		if (o1 ^ o0) {
			a = fp16_neg(a);
		}
		*kind = EMU_FP16;
		hreg_set(context, rd, fp16_fma(a, b, c));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* ---- SIMD Modified Immediate FMOV Vd.4h/8h, #imm8 ---- */
	if ((instr & 0xbff8fc00U) == 0x0f00fc00U) {
		unsigned lanes = (instr & (1U << 30)) ? 8U : 4U;
		uint8_t imm8 = (uint8_t)((((instr >> 16) & 7U) << 5) | ((instr >> 5) & 0x1fU));
		uint16_t v = fp16_expand_imm8(imm8), out[8];

		for (unsigned i = 0; i < lanes; i++) {
			out[i] = v;
		}
		*kind = EMU_FP16;
		vreg_write_h(context, rd, out, lanes);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* ---- SIMD Vector & Scalar 3-same FP16 ---- */
	if ((instr & 0x9f600400U) == 0x0e400400U || (instr & 0xdf600400U) == 0x5e400400U) {
		bool is_scalar = ((instr >> 28) & 1U) != 0;
		unsigned u = (instr >> 29) & 1U;
		unsigned a_bit = (instr >> 23) & 1U;
		unsigned opc = (instr >> 11) & 0x1fU;
		/* Only match genuine FP16 3-same encodings (bits [23:21] == a_bit:1:0, bit 10 == 1): */
		if (((instr >> 21) & 3U) == 2U && ((instr >> 10) & 1U) == 1U) {
			unsigned lanes = is_scalar ? 1U : ((instr & (1U << 30)) ? 8U : 4U);
			uint16_t vn[8], vm[8], vd[8], out[8] = { 0 };
			bool ok = true;

			vreg_read_h(context, rn, vn);
			vreg_read_h(context, rm, vm);
			vreg_read_h(context, rd, vd);
			/* Pairwise vector ops (u=1, opc=0x00/0x02(a=0)/0x06): */
			if (!is_scalar && u == 1 && (opc == 0x00 || (opc == 0x02 && a_bit == 0) || opc == 0x06)) {
				unsigned half = lanes / 2;
				for (unsigned i = 0; i < lanes; i++) {
					uint16_t x = (i < half) ? vn[2 * i] : vm[2 * (i - half)];
					uint16_t y = (i < half) ? vn[2 * i + 1] : vm[2 * (i - half) + 1];
					if (opc == 0x02 && a_bit == 0) out[i] = fp16_add(x, y);          /* FADDP */
					else if (opc == 0x06) out[i] = fp16_minmax(x, y, a_bit != 0, false); /* FMAXP/FMINP */
					else if (opc == 0x00) out[i] = fp16_minmax(x, y, a_bit != 0, true);  /* FMAXNMP/FMINNMP */
					else { ok = false; break; }
				}
			} else {
				for (unsigned i = 0; i < lanes; i++) {
					uint16_t x = vn[i], y = vm[i], d = vd[i];
					if (u == 0 && opc == 0x02 && !is_scalar) {                      /* FADD / FSUB */
						out[i] = a_bit ? fp16_sub(x, y) : fp16_add(x, y);
					} else if (u == 1 && opc == 0x03 && a_bit == 0 && !is_scalar) { /* FMUL */
						out[i] = fp16_mul(x, y);
					} else if (u == 1 && opc == 0x07 && a_bit == 0 && !is_scalar) { /* FDIV */
						out[i] = fp16_div(x, y);
					} else if (u == 0 && opc == 0x01 && !is_scalar) {               /* FMLA / FMLS */
						out[i] = fp16_fma(a_bit ? fp16_neg(x) : x, y, d);
					} else if (u == 0 && opc == 0x03 && a_bit == 0) {               /* FMULX */
						out[i] = fp16_mul_ex(x, y, true);
					} else if (u == 0 && opc == 0x06 && !is_scalar) {               /* FMAX / FMIN */
						out[i] = fp16_minmax(x, y, a_bit != 0, false);
					} else if (u == 0 && opc == 0x00 && !is_scalar) {               /* FMAXNM / FMINNM */
						out[i] = fp16_minmax(x, y, a_bit != 0, true);
					} else if (u == 1 && opc == 0x02 && a_bit == 1) {               /* FABD */
						out[i] = fp16_abs(fp16_sub(x, y));
					} else if (u == 0 && opc == 0x04 && a_bit == 0) {               /* FCMEQ */
						out[i] = (fp16_cmp_nzcv(x, y) == 0x60000000U) ? 0xffffU : 0U;
					} else if (u == 1 && opc == 0x04) {                             /* FCMGE / FCMGT */
						uint32_t f = fp16_cmp_nzcv(x, y);
						bool hit = a_bit ? (f == 0x20000000U) : (f == 0x20000000U || f == 0x60000000U);
						out[i] = hit ? 0xffffU : 0U;
					} else if (u == 1 && opc == 0x05) {                             /* FACGE / FACGT */
						uint32_t f = fp16_cmp_nzcv(fp16_abs(x), fp16_abs(y));
						bool hit = a_bit ? (f == 0x20000000U) : (f == 0x20000000U || f == 0x60000000U);
						out[i] = hit ? 0xffffU : 0U;
					} else if (u == 0 && opc == 0x07) {                             /* FRECPS / FRSQRTS */
						if (a_bit == 0) {
							out[i] = ((fp16_is_inf(x) && fp16_is_zero(y)) || (fp16_is_zero(x) && fp16_is_inf(y))) ?
							    0x4000U : fp16_fma(fp16_neg(x), y, 0x4000U);
						} else {
							out[i] = ((fp16_is_inf(x) && fp16_is_zero(y)) || (fp16_is_zero(x) && fp16_is_inf(y))) ?
							    0x3e00U : fp16_mul(fp16_fma(fp16_neg(x), y, 0x4200U), 0x3800U);
						}
					} else {
						ok = false;
						break;
					}
				}
			}
			if (ok) {
				*kind = EMU_FP16;
				vreg_write_h(context, rd, out, lanes);
				set_saved_state_pc(ss, pc + 4);
				return true;
			}
		}
	}

	/* ---- SIMD Vector & Scalar 2-reg misc FP16 ---- */
	if ((instr & 0x9f7e0c00U) == 0x0e780800U || (instr & 0xdf7e0c00U) == 0x5e780800U) {
		bool is_scalar = ((instr >> 28) & 1U) != 0;
		unsigned u = (instr >> 29) & 1U;
		unsigned a_bit = (instr >> 23) & 1U;
		unsigned op = (instr >> 12) & 0xfU;
		unsigned bit16 = (instr >> 16) & 1U;
		unsigned lanes = is_scalar ? 1U : ((instr & (1U << 30)) ? 8U : 4U);
		uint16_t vn[8], out[8] = { 0 };
		bool ok = true;

		vreg_read_h(context, rn, vn);
		for (unsigned i = 0; i < lanes; i++) {
			uint16_t x = vn[i];
			if (bit16 == 0) {
				if (a_bit == 1 && op == 0x0f && !is_scalar) {                           /* FABS / FNEG */
					out[i] = u ? fp16_neg(x) : fp16_abs(x);
				} else if (a_bit == 1 && op == 0x0c) {                                  /* FCMGT / FCMGE #0 */
					uint32_t f = fp16_cmp_nzcv(x, 0);
					bool hit = u ? (f == 0x20000000U || f == 0x60000000U) : (f == 0x20000000U);
					out[i] = hit ? 0xffffU : 0U;
				} else if (a_bit == 1 && op == 0x0d) {                                  /* FCMEQ / FCMLE #0 */
					uint32_t f = fp16_cmp_nzcv(x, 0);
					bool hit = u ? (f == 0x80000000U || f == 0x60000000U) : (f == 0x60000000U);
					out[i] = hit ? 0xffffU : 0U;
				} else if (a_bit == 1 && u == 0 && op == 0x0e) {                        /* FCMLT #0 */
					out[i] = (fp16_cmp_nzcv(x, 0) == 0x80000000U) ? 0xffffU : 0U;
				} else {
					ok = false; break;
				}
			} else {
				if (a_bit == 1 && u == 1 && op == 0x0f && !is_scalar) {                 /* FSQRT */
					out[i] = fp16_sqrt(x);
				} else if (a_bit == 0 && op == 0x08 && !is_scalar) {                    /* FRINTN / FRINTA */
					out[i] = fp16_rint(x, u ? 4 : 0);
				} else if (a_bit == 1 && u == 0 && op == 0x08 && !is_scalar) {          /* FRINTP */
					out[i] = fp16_rint(x, 1);
				} else if (a_bit == 0 && op == 0x09 && !is_scalar) {                    /* FRINTM / FRINTX */
					out[i] = fp16_rint(x, u ? 0 : 2);
				} else if (a_bit == 1 && op == 0x09 && !is_scalar) {                    /* FRINTZ / FRINTI */
					out[i] = fp16_rint(x, u ? 0 : 3);
				} else if (a_bit == 0 && op == 0x0d) {                                  /* SCVTF / UCVTF */
					out[i] = int_to_fp16(x, 16, u == 0, 0);
				} else if (a_bit == 1 && op == 0x0b) {                                  /* FCVTZS / FCVTZU */
					out[i] = (uint16_t)fp16_to_int(x, 16, u == 0, 3, 0);
				} else if (a_bit == 0 && op == 0x0a) {                                  /* FCVTNS / FCVTNU */
					out[i] = (uint16_t)fp16_to_int(x, 16, u == 0, 0, 0);
				} else if (a_bit == 1 && op == 0x0a) {                                  /* FCVTPS / FCVTPU */
					out[i] = (uint16_t)fp16_to_int(x, 16, u == 0, 1, 0);
				} else if (a_bit == 0 && op == 0x0b) {                                  /* FCVTMS / FCVTMU */
					out[i] = (uint16_t)fp16_to_int(x, 16, u == 0, 2, 0);
				} else if (a_bit == 0 && op == 0x0c) {                                  /* FCVTAS / FCVTAU */
					out[i] = (uint16_t)fp16_to_int(x, 16, u == 0, 4, 0);
				} else if (a_bit == 1 && op == 0x0d) {                                  /* FRECPE / FRSQRTE */
					out[i] = u ? fp16_div(FP16_ONE, fp16_sqrt(x)) : fp16_div(FP16_ONE, x);
				} else if (is_scalar && a_bit == 1 && u == 0 && op == 0x0f) {           /* FRECPX */
					out[i] = fp16_recpx(x);
				} else {
					ok = false; break;
				}
			}
		}
		if (ok) {
			*kind = EMU_FP16;
			vreg_write_h(context, rd, out, lanes);
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
	}

	/* ---- SIMD Vector & Scalar Indexed Element FP16 (FMUL/FMLA/FMLS/FMULX by Vm.H[idx]) ---- */
	if ((instr & 0x9fc01400U) == 0x0f001000U || (instr & 0xdfc01400U) == 0x5f001000U) {
		bool is_scalar = ((instr >> 28) & 1U) != 0;
		unsigned u = (instr >> 29) & 1U;
		unsigned opc = (instr >> 12) & 0xfU;
		unsigned h_bit = (instr >> 11) & 1U;
		unsigned l_bit = (instr >> 21) & 1U;
		unsigned m_bit = (instr >> 20) & 1U;
		unsigned idx = (h_bit << 2) | (l_bit << 1) | m_bit;
		unsigned vm_reg = (instr >> 16) & 0xfU;

		if ((u == 0 && (opc == 1 || opc == 5 || opc == 9)) || (u == 1 && opc == 9)) {
			unsigned lanes = is_scalar ? 1U : ((instr & (1U << 30)) ? 8U : 4U);
			uint16_t vn[8], vm[8], vd[8], out[8] = { 0 };
			vreg_read_h(context, rn, vn);
			vreg_read_h(context, vm_reg, vm);
			vreg_read_h(context, rd, vd);
			uint16_t elem = vm[idx];
			for (unsigned i = 0; i < lanes; i++) {
				if (opc == 9) out[i] = fp16_mul_ex(vn[i], elem, u != 0);        /* FMUL / FMULX */
				else if (opc == 1) out[i] = fp16_fma(vn[i], elem, vd[i]);       /* FMLA */
				else out[i] = fp16_fma(fp16_neg(vn[i]), elem, vd[i]);           /* FMLS */
			}
			*kind = EMU_FP16;
			vreg_write_h(context, rd, out, lanes);
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
	}

	/* ---- SIMD Across Lanes FP16 (FMAXV/FMINV/FMAXNMV/FMINNMV) & Scalar Pairwise FP16 ---- */
	if ((instr & 0xbf7fcc00U) == 0x0e30c800U) {                                         /* FMAXV/FMINV/FMAXNMV/FMINNMV */
		unsigned op = (instr >> 12) & 0xfU;
		if (op == 0x0c || op == 0x0f) {
			unsigned lanes = (instr & (1U << 30)) ? 8U : 4U;
			bool is_min = ((instr >> 23) & 1U) != 0;
			bool is_num = (op == 0x0c);
			uint16_t vn[8];
			vreg_read_h(context, rn, vn);
			uint16_t acc = vn[0];
			for (unsigned i = 1; i < lanes; i++) {
				acc = fp16_minmax(acc, vn[i], is_min, is_num);
			}
			*kind = EMU_FP16;
			hreg_set(context, rd, acc);
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
	}
	if ((instr & 0xff7fcc00U) == 0x5e30c800U) {                                         /* Scalar Pairwise FP16 */
		unsigned op = (instr >> 12) & 0xfU;
		bool a_bit = ((instr >> 23) & 1U) != 0;
		uint16_t vn[8], res;

		vreg_read_h(context, rn, vn);
		if (op == 0x0d && !a_bit) res = fp16_add(vn[0], vn[1]);                         /* FADDP Hd, Vn.2H */
		else if (op == 0x0f) res = fp16_minmax(vn[0], vn[1], a_bit, false);             /* FMAXP/FMINP */
		else if (op == 0x0c) res = fp16_minmax(vn[0], vn[1], a_bit, true);              /* FMAXNMP/FMINNMP */
		else return false;
		*kind = EMU_FP16;
		hreg_set(context, rd, res);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* ---- SIMD Shift-Immediate FP16 (SCVTF/UCVTF/FCVTZS/FCVTZU with immh = 001x) ---- */
	if (((instr & 0x9ff0e400U) == 0x0f10e400U) || ((instr & 0xdff0e400U) == 0x5f10e400U)) {
		bool is_scalar = ((instr >> 28) & 1U) != 0;
		unsigned u = (instr >> 29) & 1U;
		unsigned opc = (instr >> 11) & 0x1fU;
		unsigned imm = (instr >> 16) & 0x7fU; /* immh:immb, immh=001x -> fbits = 32 - imm */
		if ((imm >> 4) == 1U && (opc == 0x1c || opc == 0x1f)) {
			unsigned fbits = 32U - imm;
			unsigned lanes = is_scalar ? 1U : ((instr & (1U << 30)) ? 8U : 4U);
			uint16_t vn[8], out[8] = { 0 };
			vreg_read_h(context, rn, vn);
			for (unsigned i = 0; i < lanes; i++) {
				out[i] = (opc == 0x1c) ? int_to_fp16(vn[i], 16, u == 0, fbits) :
				    (uint16_t)fp16_to_int(vn[i], 16, u == 0, 3, fbits);
			}
			*kind = EMU_FP16;
			vreg_write_h(context, rd, out, lanes);
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
	}

	return false;
}

static bool
emulate_v81_v84_simd(arm_context_t *context, uint32_t instr, unsigned *kind)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc = get_saved_state_pc(ss);
	unsigned rd = instr & 31, rn = (instr >> 5) & 31, rm = (instr >> 16) & 31;

	/* ---- FEAT_RDM: SQRDMLAH / SQRDMLSH (3-same, vector + scalar) ---- */
	if ((instr & 0xbf20f400U) == 0x2e008400U || (instr & 0xff20f400U) == 0x7e008400U) {
		bool is_scalar = ((instr >> 28) & 1U) != 0;
		unsigned size = (instr >> 22) & 3U;
		bool is_sub = ((instr >> 11) & 1U) != 0;
		if (size == 1U || size == 2U) {
			*kind = EMU_RDM;
			if (size == 1U) {
				unsigned lanes = is_scalar ? 1U : ((instr & (1U << 30)) ? 8U : 4U);
				uint16_t vn[8], vm[8], vd[8], out[8] = { 0 };
				vreg_read_h(context, rn, vn);
				vreg_read_h(context, rm, vm);
				vreg_read_h(context, rd, vd);
				for (unsigned i = 0; i < lanes; i++) {
					out[i] = (uint16_t)sqrdmlh_lane((int16_t)vd[i], (int16_t)vn[i], (int16_t)vm[i], 16, is_sub);
				}
				vreg_write_h(context, rd, out, lanes);
			} else {
				unsigned lanes = is_scalar ? 1U : ((instr & (1U << 30)) ? 4U : 2U);
				uint32_t vn[4], vm[4], vd[4], out[4] = { 0 };
				vreg_read_s(context, rn, vn);
				vreg_read_s(context, rm, vm);
				vreg_read_s(context, rd, vd);
				for (unsigned i = 0; i < lanes; i++) {
					out[i] = (uint32_t)sqrdmlh_lane((int32_t)vd[i], (int32_t)vn[i], (int32_t)vm[i], 32, is_sub);
				}
				vreg_write_s(context, rd, out, lanes);
			}
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
	}

	/* ---- FEAT_RDM: SQRDMLAH / SQRDMLSH (indexed element, vector + scalar) ---- */
	if ((instr & 0xbf00d400U) == 0x2f00d000U || (instr & 0xff00d400U) == 0x7f00d000U) {
		bool is_scalar = ((instr >> 28) & 1U) != 0;
		unsigned size = (instr >> 22) & 3U;
		bool is_sub = ((instr >> 13) & 1U) != 0;
		unsigned h_bit = (instr >> 11) & 1U, l_bit = (instr >> 21) & 1U, m_bit = (instr >> 20) & 1U;

		if (size == 1U || size == 2U) {
			*kind = EMU_RDM;
			if (size == 1U) {
				unsigned lanes = is_scalar ? 1U : ((instr & (1U << 30)) ? 8U : 4U);
				unsigned idx = (h_bit << 2) | (l_bit << 1) | m_bit;
				uint16_t vn[8], vm[8], vd[8], out[8] = { 0 };
				vreg_read_h(context, rn, vn);
				vreg_read_h(context, (instr >> 16) & 0xfU, vm);
				vreg_read_h(context, rd, vd);
				for (unsigned i = 0; i < lanes; i++) {
					out[i] = (uint16_t)sqrdmlh_lane((int16_t)vd[i], (int16_t)vn[i], (int16_t)vm[idx], 16, is_sub);
				}
				vreg_write_h(context, rd, out, lanes);
			} else {
				unsigned lanes = is_scalar ? 1U : ((instr & (1U << 30)) ? 4U : 2U);
				unsigned idx = (h_bit << 1) | l_bit;
				uint32_t vn[4], vm[4], vd[4], out[4] = { 0 };
				vreg_read_s(context, rn, vn);
				vreg_read_s(context, (instr >> 16) & 0x1fU, vm);
				vreg_read_s(context, rd, vd);
				for (unsigned i = 0; i < lanes; i++) {
					out[i] = (uint32_t)sqrdmlh_lane((int32_t)vd[i], (int32_t)vn[i], (int32_t)vm[idx], 32, is_sub);
				}
				vreg_write_s(context, rd, out, lanes);
			}
			set_saved_state_pc(ss, pc + 4);
			return true;
		}
	}

	/* ---- FEAT_DotProd: SDOT / UDOT (vector 3-same & indexed) ---- */
	if ((instr & 0x9fe0fc00U) == 0x0e809400U) {
		bool is_unsigned = ((instr >> 29) & 1U) != 0;
		unsigned lanes = (instr & (1U << 30)) ? 4U : 2U;
		uint8_t bn[16], bm[16];
		uint32_t vd[4], out[4] = { 0 };

		vreg_read_b(context, rn, bn);
		vreg_read_b(context, rm, bm);
		vreg_read_s(context, rd, vd);
		for (unsigned i = 0; i < lanes; i++) {
			uint32_t acc = vd[i];
			for (unsigned k = 0; k < 4; k++) {
				if (is_unsigned) {
					acc += (uint32_t)bn[4 * i + k] * (uint32_t)bm[4 * i + k];
				} else {
					acc += (uint32_t)((int32_t)(int8_t)bn[4 * i + k] * (int32_t)(int8_t)bm[4 * i + k]);
				}
			}
			out[i] = acc;
		}
		*kind = EMU_DOTPROD;
		vreg_write_s(context, rd, out, lanes);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x9fc0f400U) == 0x0f80e000U) {
		bool is_unsigned = ((instr >> 29) & 1U) != 0;
		unsigned lanes = (instr & (1U << 30)) ? 4U : 2U;
		unsigned idx = (((instr >> 11) & 1U) << 1) | ((instr >> 21) & 1U);
		uint8_t bn[16], bm[16];
		uint32_t vd[4], out[4] = { 0 };

		vreg_read_b(context, rn, bn);
		vreg_read_b(context, (instr >> 16) & 0x1fU, bm);
		vreg_read_s(context, rd, vd);
		for (unsigned i = 0; i < lanes; i++) {
			uint32_t acc = vd[i];
			for (unsigned k = 0; k < 4; k++) {
				if (is_unsigned) {
					acc += (uint32_t)bn[4 * i + k] * (uint32_t)bm[4 * idx + k];
				} else {
					acc += (uint32_t)((int32_t)(int8_t)bn[4 * i + k] * (int32_t)(int8_t)bm[4 * idx + k]);
				}
			}
			out[i] = acc;
		}
		*kind = EMU_DOTPROD;
		vreg_write_s(context, rd, out, lanes);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* ---- FEAT_FCMA: FCMLA / FCADD (FP16 vector & indexed) ---- */
	if ((instr & 0xbf60e400U) == 0x2e40c400U && ((instr >> 22) & 3U) == 1U) {
		unsigned lanes = (instr & (1U << 30)) ? 8U : 4U;
		unsigned rot = (instr >> 11) & 3U;
		uint16_t vn[8], vm[8], vd[8], out[8] = { 0 };

		vreg_read_h(context, rn, vn);
		vreg_read_h(context, rm, vm);
		vreg_read_h(context, rd, vd);
		for (unsigned i = 0; i < lanes; i += 2) {
			uint16_t a0 = (rot & 1U) ? vn[i + 1] : vn[i];
			uint16_t b0 = (rot & 1U) ? vm[i + 1] : vm[i];
			uint16_t b1 = (rot & 1U) ? vm[i] : vm[i + 1];
			if (rot == 1U || rot == 2U) b0 = fp16_neg(b0);
			if (rot == 2U || rot == 3U) b1 = fp16_neg(b1);
			out[i] = fp16_fma(a0, b0, vd[i]);
			out[i + 1] = fp16_fma(a0, b1, vd[i + 1]);
		}
		*kind = EMU_FCMA;
		vreg_write_h(context, rd, out, lanes);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xbf60ec00U) == 0x2e40e400U && ((instr >> 22) & 3U) == 1U) {
		unsigned lanes = (instr & (1U << 30)) ? 8U : 4U;
		unsigned rot = (instr >> 12) & 1U; /* 0 = 90 deg, 1 = 270 deg */
		uint16_t vn[8], vm[8], out[8] = { 0 };

		vreg_read_h(context, rn, vn);
		vreg_read_h(context, rm, vm);
		for (unsigned i = 0; i < lanes; i += 2) {
			uint16_t b0 = rot ? vm[i + 1] : fp16_neg(vm[i + 1]);
			uint16_t b1 = rot ? fp16_neg(vm[i]) : vm[i];
			out[i] = fp16_add(vn[i], b0);
			out[i + 1] = fp16_add(vn[i + 1], b1);
		}
		*kind = EMU_FCMA;
		vreg_write_h(context, rd, out, lanes);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xbf409400U) == 0x2f401000U && ((instr >> 22) & 3U) == 1U) {
		unsigned lanes = (instr & (1U << 30)) ? 8U : 4U;
		unsigned rot = (instr >> 13) & 3U;
		unsigned idx = (((instr >> 11) & 1U) << 1) | ((instr >> 21) & 1U);
		uint16_t vn[8], vm[8], vd[8], out[8] = { 0 };

		vreg_read_h(context, rn, vn);
		vreg_read_h(context, (instr >> 16) & 0xfU, vm);
		vreg_read_h(context, rd, vd);
		for (unsigned i = 0; i < lanes; i += 2) {
			uint16_t a0 = (rot & 1U) ? vn[i + 1] : vn[i];
			uint16_t b0 = (rot & 1U) ? vm[2 * idx + 1] : vm[2 * idx];
			uint16_t b1 = (rot & 1U) ? vm[2 * idx] : vm[2 * idx + 1];
			if (rot == 1U || rot == 2U) b0 = fp16_neg(b0);
			if (rot == 2U || rot == 3U) b1 = fp16_neg(b1);
			out[i] = fp16_fma(a0, b0, vd[i]);
			out[i + 1] = fp16_fma(a0, b1, vd[i + 1]);
		}
		*kind = EMU_FCMA;
		vreg_write_h(context, rd, out, lanes);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	/* ---- FEAT_FlagM: CFINV, RMIF, SETF8, SETF16 ---- */
	if (instr == 0xd500401fU) {                                                         /* CFINV */
		*kind = EMU_FLAGM;
		set_saved_state_cpsr(ss, get_saved_state_cpsr(ss) ^ (1U << 29));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffe07c10U) == 0xba000400U) {                                         /* RMIF Xn, #shift, #mask */
		unsigned shift = (instr >> 15) & 0x3fU;
		uint32_t mask = instr & 0xfU;
		uint64_t val = xreg(ss, rn, false);
		uint32_t rot = (uint32_t)((shift == 0) ? val : ((val >> shift) | (val << (64U - shift))));
		uint32_t cpsr = get_saved_state_cpsr(ss);
		uint32_t keep = ~(mask << 28);

		*kind = EMU_FLAGM;
		set_saved_state_cpsr(ss, (cpsr & keep) | ((rot & mask) << 28));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffffbc1fU) == 0x3a00080dU) {                                         /* SETF8 / SETF16 Wn */
		bool is16 = ((instr >> 14) & 1U) != 0;
		uint32_t v = (uint32_t)xreg(ss, rn, false);
		uint32_t mask = is16 ? 0xffffU : 0xffU;
		uint32_t sbit = is16 ? 0x8000U : 0x80U;
		uint32_t msb = (v & sbit) ? 1U : 0U;
		uint32_t ov = ((v >> (is16 ? 16 : 8)) & 1U) ^ msb;
		uint32_t flags = (msb << 31) | (((v & mask) == 0 ? 1U : 0U) << 30) | (ov << 28);
		uint32_t cpsr = get_saved_state_cpsr(ss);

		*kind = EMU_FLAGM;
		set_saved_state_cpsr(ss, (cpsr & ~0xd0000000U) | flags);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}

	return false;
}

static bool
emulate(arm_context_t *context, uint32_t instr, unsigned *kind)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc = get_saved_state_pc(ss);
	unsigned rd = instr & 31, rn = (instr >> 5) & 31, rm = (instr >> 16) & 31;

	if ((instr & 0xfffffbffU) == 0xd65f0bffU) {                     /* RETAA, RETAB */
		*kind = EMU_RET;
		set_saved_state_pc(ss, get_saved_state_reg(ss, 30));
		return true;
	}
	if ((instr & 0xfffff800U) == 0xd71f0800U || (instr & 0xfffff81fU) == 0xd61f081fU) {     /* BRAA/BRAB, BRAAZ/BRABZ */
		*kind = EMU_BR;
		set_saved_state_pc(ss, xreg(ss, rn, false));
		return true;
	}
	if ((instr & 0xfffff800U) == 0xd73f0800U || (instr & 0xfffff81fU) == 0xd63f081fU) {     /* BLRAA/BLRAB, BLRAAZ/BLRABZ */
		uint64_t target = xreg(ss, rn, false);

		*kind = EMU_BLR;
		set_saved_state_lr(ss, pc + 4);
		set_saved_state_pc(ss, target);
		return true;
	}
	/* (PACIZA..AUTDZB, opcode 8 to 15, only with Rn 31: with another register they are unallocated, as pacstrip has them) */
	if (((instr & 0xffffc000U) == 0xdac10000U && ((instr & (1U << 13)) == 0 || rn == 31)) ||
	    (instr & 0xfffffbe0U) == 0xdac143e0U) {                     /* PAC*, AUT*, XPACI/XPACD */
		*kind = EMU_PAC;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xffe0fc00U) == 0x9ac03000U) {                     /* PACGA */
		*kind = EMU_PACGA;
		set_xreg(ss, rd, xreg(ss, rn, false) ^ xreg(ss, rm, false), false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xff200400U) == 0xf8200400U) {                     /* LDRAA, LDRAB */
		int64_t offset = (int64_t)((uint64_t)(((instr >> 12) & 0x1ff) | ((instr >> 13) & 0x200)) << 54) >> 51;
		uint64_t address = xreg(ss, rn, true) + (uint64_t)offset, value;

		*kind = EMU_LDRA;
		if (user_load((user_addr_t)address, &value, sizeof(value)) != 0) {
			return false;                   /* (a bad address: the undefined instruction stands) */
		}
		if (instr & (1U << 11)) {
			set_xreg(ss, rn, address, true);
		}
		set_xreg(ss, rd, value, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3f200c00U) == 0x19000000U) {                     /* LDAPUR*, STLUR* */
		unsigned size = 1U << (instr >> 30), opc = (instr >> 22) & 3;
		int64_t offset = (int64_t)((uint64_t)((instr >> 12) & 0x1ff) << 55) >> 55;
		uint64_t address = xreg(ss, rn, true) + (uint64_t)offset, value = 0;

		*kind = EMU_RCPC2;
		if (opc == 0) {                                         /* STLUR: release, then the store */
			value = xreg(ss, rd, false);
			__builtin_arm_dmb(0xb);                         /* DMB ISH */
			if (user_store((user_addr_t)address, value, size) != 0) {
				return false;
			}
		} else {
			if ((size == 8 && opc != 1) || (size == 4 && opc == 3)) {
				return false;                           /* (unallocated) */
			}
			if (user_load((user_addr_t)address, &value, size) != 0) {
				return false;
			}
			__builtin_arm_dmb(0x9);                         /* DMB ISHLD: acquire */
			if (opc >= 2 && size < 8) {                     /* LDAPURS*: sign-extended */
				unsigned bits = size * 8;

				value = (uint64_t)((int64_t)(value << (64 - bits)) >> (64 - bits));
				if (opc == 3) {
					value &= 0xffffffffULL;         /* (to a W register) */
				}
			}
			set_xreg(ss, rd, value, false);
		}
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xfffffc00U) == 0x1e7e0000U) {                     /* FJCVTZS Wd, Dn */
		uint64_t bits;
		bool exact;
		uint32_t result;

		*kind = EMU_FJCVTZS;
		__builtin_memcpy(&bits, &context->ns.ns_64.v.q[rn], sizeof(bits));
		result = js_int32(bits, &exact);
		set_xreg(ss, rd, result, false);
		set_saved_state_cpsr(ss, (get_saved_state_cpsr(ss) & ~0xf0000000U) | (exact ? 0x40000000U : 0));
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if (instr == 0xd50330ffU) {                                     /* SB */
		*kind = EMU_SB;
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xfffffee0U) == 0xd50b7c20U) {                     /* DC CVAP / DC CVADP */
		*kind = EMU_DCCVAP;
		__builtin_arm_dmb(0xb);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3ffffc00U) == 0x38bfc000U) {                     /* LDAPR, LDAPRH, LDAPRB (ARMv8.3 RCPC) */
		unsigned size = 1U << (instr >> 30);
		uint64_t value = 0;

		*kind = EMU_LDAPR;
		if (user_load((user_addr_t)xreg(ss, rn, true), &value, size) != 0) {
			return false;
		}
		__builtin_arm_dmb(0x9);
		set_xreg(ss, rd, value, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3fa07c00U) == 0x08a07c00U) {                     /* CAS, CASA, CASL, CASAL (ARMv8.1 LSE) */
		unsigned size = 1U << (instr >> 30);
		unsigned bits = size * 8;
		uint64_t mask = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
		uint64_t addr = xreg(ss, rn, true);
		uint64_t expected = xreg(ss, rm, false) & mask;
		uint64_t newval = xreg(ss, rd, false) & mask;
		uint64_t old = 0;

		*kind = EMU_CAS;
		lck_mtx_lock(&a64emu_lse_mtx);
		if (user_load((user_addr_t)addr, &old, size) != 0) {
			lck_mtx_unlock(&a64emu_lse_mtx);
			return false;
		}
		if (old == expected) {
			if (user_store((user_addr_t)addr, newval, size) != 0) {
				lck_mtx_unlock(&a64emu_lse_mtx);
				return false;
			}
		}
		__builtin_arm_dmb(0xb);
		lck_mtx_unlock(&a64emu_lse_mtx);
		set_xreg(ss, rm, old, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0xbfa07c00U) == 0x08207c00U) {                     /* CASP, CASPA, CASPL, CASPAL */
		unsigned size = (instr & (1U << 30)) ? 8U : 4U;
		uint64_t mask = (size == 8) ? ~0ULL : 0xffffffffULL;
		uint64_t addr = xreg(ss, rn, true);
		uint64_t exp0, exp1, new0, new1, old0 = 0, old1 = 0;

		if ((rm & 1) != 0 || (rd & 1) != 0) {
			return false;
		}
		*kind = EMU_CASP;
		exp0 = xreg(ss, rm, false) & mask;
		exp1 = xreg(ss, rm + 1, false) & mask;
		new0 = xreg(ss, rd, false) & mask;
		new1 = xreg(ss, rd + 1, false) & mask;
		lck_mtx_lock(&a64emu_lse_mtx);
		if (user_load((user_addr_t)addr, &old0, size) != 0 ||
		    user_load((user_addr_t)(addr + size), &old1, size) != 0) {
			lck_mtx_unlock(&a64emu_lse_mtx);
			return false;
		}
		if (old0 == exp0 && old1 == exp1) {
			if (user_store((user_addr_t)addr, new0, size) != 0 ||
			    user_store((user_addr_t)(addr + size), new1, size) != 0) {
				lck_mtx_unlock(&a64emu_lse_mtx);
				return false;
			}
		}
		__builtin_arm_dmb(0xb);
		lck_mtx_unlock(&a64emu_lse_mtx);
		set_xreg(ss, rm, old0, false);
		set_xreg(ss, rm + 1, old1, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if ((instr & 0x3f200c00U) == 0x38200000U && ((instr >> 12) & 0xf) <= 8) { /* LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP */
		unsigned op = (instr >> 12) & 0xf;
		unsigned size = 1U << (instr >> 30);
		unsigned bits = size * 8;
		uint64_t mask = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
		uint64_t addr = xreg(ss, rn, true);
		uint64_t val = xreg(ss, rm, false) & mask;
		uint64_t old = 0, res = 0;

		*kind = EMU_LDOP;
		lck_mtx_lock(&a64emu_lse_mtx);
		if (user_load((user_addr_t)addr, &old, size) != 0) {
			lck_mtx_unlock(&a64emu_lse_mtx);
			return false;
		}
		switch (op) {
		case 0: /* LDADD */
			res = (old + val) & mask;
			break;
		case 1: /* LDCLR */
			res = (old & ~val) & mask;
			break;
		case 2: /* LDEOR */
			res = (old ^ val) & mask;
			break;
		case 3: /* LDSET */
			res = (old | val) & mask;
			break;
		case 4: /* LDSMAX */ {
			int64_t so = (int64_t)(old << (64 - bits)) >> (64 - bits);
			int64_t sv = (int64_t)(val << (64 - bits)) >> (64 - bits);
			res = (uint64_t)(so > sv ? so : sv) & mask;
			break;
		}
		case 5: /* LDSMIN */ {
			int64_t so = (int64_t)(old << (64 - bits)) >> (64 - bits);
			int64_t sv = (int64_t)(val << (64 - bits)) >> (64 - bits);
			res = (uint64_t)(so < sv ? so : sv) & mask;
			break;
		}
		case 6: /* LDUMAX */
			res = old > val ? old : val;
			break;
		case 7: /* LDUMIN */
			res = old < val ? old : val;
			break;
		case 8: /* SWP */
			res = val;
			break;
		}
		if (user_store((user_addr_t)addr, res, size) != 0) {
			lck_mtx_unlock(&a64emu_lse_mtx);
			return false;
		}
		__builtin_arm_dmb(0xb);
		lck_mtx_unlock(&a64emu_lse_mtx);
		set_xreg(ss, rd, old, false);
		set_saved_state_pc(ss, pc + 4);
		return true;
	}
	if (emulate_fp16(context, instr, kind)) {
		return true;
	}
	if (emulate_v81_v84_simd(context, instr, kind)) {
		return true;
	}
	return false;
}

bool
hakios_a64emu(arm_context_t *context)
{
	arm_saved_state_t *ss = &context->ss;
	uint64_t pc;
	uint32_t instr;
	unsigned kind = EMU_KINDS;

	if (!PSR64_IS_USER64(get_saved_state_cpsr(ss))) {
		return false;
	}
	pc = get_saved_state_pc(ss);
	if (copyin((user_addr_t)pc, &instr, sizeof(instr)) != 0 || !emulate(context, instr, &kind)) {
		return false;
	}
	if (kind < EMU_KINDS) {
		uint64_t n = os_atomic_inc_orig(&emu_count[kind], relaxed);

		if (n < 3 || n == 1000 || n == 1000000) {
			printf("a64emu: pid %d: %s (%#x) at %#llx, %llu so far\n", task_pid(current_task()), emu_names[kind], instr,
			    (unsigned long long)pc, (unsigned long long)n + 1);
		}
	}
	return true;
}
