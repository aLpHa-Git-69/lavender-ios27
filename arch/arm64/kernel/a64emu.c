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
	EMU_CAS, EMU_CASP, EMU_LDOP, EMU_LDAPR, EMU_DCCVAP, EMU_KINDS
};
static const char *const emu_names[EMU_KINDS] = {
	"RETAA/RETAB", "BRAA*", "BLRAA*", "PAC/AUT", "PACGA", "LDRAA/LDRAB", "LDAPUR/STLUR", "FJCVTZS", "SB",
	"CAS*", "CASP*", "LD*/SWP*", "LDAPR*", "DC CVAP/CVADP"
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
	if ((instr & 0xbfe07c00U) == 0x08207c00U) {                     /* CASP, CASPA, CASPL, CASPAL */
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
