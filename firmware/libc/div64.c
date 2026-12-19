/* div64.c — 64-bit division helpers for the AP (__aeabi_uldivmod and
 * __aeabi_ldivmod), replacing libgcc's.
 *
 * The AP divides 64-bit values in a few cold places (track length and
 * position in ms, seek offsets, the progress bar, ReplayGain peaks). libgcc's
 * helpers are built for speed (__udivmoddi4 alone is ~700 bytes); FW_CODE has
 * no room to spare, so these are a plain shift-and-subtract loop instead,
 * ~0.6 KB smaller. Results are identical to libgcc's for every input,
 * including division by zero (quotient 0 for 0/0, else all ones; the signed
 * one saturates to INT64_MIN / INT64_MAX; remainder 0). Speed: one 32-bit
 * UDIV when both operands fit in 32 bits, otherwise a 64-step loop (about
 * 1,000 cycles, ~5 us at 200 MHz): nothing next to the file reads and
 * screen updates around these calls.
 *
 * AP only: Core B and the overlays keep libgcc's (they link on their own).
 */
#include <stdint.h>

#if defined(__arm__) || defined(DIV64_HOST_TEST)   /* host test: the C helpers */

typedef unsigned long long u64;

/* n / d and n % d; d == 0 gives what libgcc gives (see above). */
__attribute__((used, externally_visible)) u64 ag_uldivmod(u64 n, u64 d, u64 *rem)
{
    u64 r = 0;
    int i;

    if (d == 0) {
        *rem = 0;
        return n ? ~0ull : 0;
    }
    if ((n >> 32) == 0 && (d >> 32) == 0) {
        *rem = (uint32_t)n % (uint32_t)d;
        return (uint32_t)n / (uint32_t)d;
    }
    /* Restoring division: n shifts out at the top, the quotient bits shift in
     * at the bottom. 'top' keeps the bit r loses when d >= 2^63. */
    for (i = 0; i < 64; i++) {
        uint32_t top = (uint32_t)(r >> 63);
        r = (r << 1) | (n >> 63);
        n <<= 1;
        if (top || r >= d) {
            r -= d;
            n |= 1;
        }
    }
    *rem = r;
    return n;
}

__attribute__((used, externally_visible)) u64 ag_ldivmod(long long n, long long d, long long *rem)
{
    u64 q, r;

    if (d == 0) {
        *rem = 0;
        return n < 0 ? 0x8000000000000000ull : n > 0 ? 0x7FFFFFFFFFFFFFFFull : 0;
    }
    q = ag_uldivmod(n < 0 ? -(u64)n : (u64)n, d < 0 ? -(u64)d : (u64)d, &r);
    if ((n ^ d) < 0)
        q = -q;
    *rem = n < 0 ? -(long long)r : (long long)r;
    return q;
}

#endif

#if defined(__arm__) && !defined(DIV64_HOST_TEST)

/* AEABI: quotient in r0:r1, remainder in r2:r3. The C helpers return the
 * quotient and store the remainder in a stack slot. Plain C functions (naked,
 * asm body) rather than top-level asm, so that an -flto link sees these
 * definitions and does not pull libgcc's as well. */
#define AG_DIVMOD_ENTRY(name, helper)                                         \
    __attribute__((naked, used, externally_visible)) void name(void)        \
    {                                                                         \
        __asm__ volatile("push {lr}\n\tsub sp, #12\n\t"                       \
                         "add r12, sp, #4\n\tstr r12, [sp]\n\t"               \
                         "bl " #helper "\n\tldrd r2, r3, [sp, #4]\n\t"        \
                         "add sp, #12\n\tpop {pc}");                         \
    }

AG_DIVMOD_ENTRY(__aeabi_uldivmod, ag_uldivmod)
AG_DIVMOD_ENTRY(__aeabi_ldivmod, ag_ldivmod)

#endif
