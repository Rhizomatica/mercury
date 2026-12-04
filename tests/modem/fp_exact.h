/* fp_exact.h -- whether float arithmetic rounds every operation to float.
 *
 * The decoder identity tests (test_ldpc_flat, test_ldpc_fast_switch)
 * compare two implementations of
 * the same sum-product bit for bit.  That holds where float expressions are
 * evaluated in float (FLT_EVAL_METHOD 0): x86-64, aarch64, armhf.  On i386
 * with the x87 unit (FLT_EVAL_METHOD 2, Debian's i386 default) intermediates
 * keep 80 bits until the compiler spills them, so even the stock decoder's
 * results depend on register allocation, and two implementations drift apart
 * by an ulp and then, on inputs that never converge, chaotically.
 *
 * Measured with gcc -m32 (test_ldpc_flat, 4683 comparisons): every decode
 * that converged decided the same bits with the same parity count, one
 * converged one iteration apart (DATAC17, 29 vs 30); the differences in
 * decisions and parity counts were all on pure-noise inputs, which fail
 * whatever the rounding.  So under x87 the tests ask exactly that: the same
 * decisions and parity count where the reference converged, iterations
 * within one; on every other target they stay bit-exact.
 *
 * Since the stock loop also stops when the hard decisions are a codeword,
 * the last-ulp drift moves that stop a little further on slow decodes at the
 * cliff.  Measured again with gcc -m32 (test_ldpc_flat, every kernel of an
 * x86 CPU): of 4088 comparisons where the reference converged, 4079 took the
 * same number of iterations, 3 were one apart and 6 two apart (56 vs 58 on
 * H_16200_9720, 73 vs 75 on H_16200_7200), none further; decisions and
 * parity counts were equal in all of them.  test_ldpc_flat therefore allows
 * two under x87; the other tests still pass with one.
 */
#ifndef FP_EXACT_H
#define FP_EXACT_H

#if defined(__FLT_EVAL_METHOD__) && __FLT_EVAL_METHOD__ != 0
#define FP_EXACT 0
#else
#define FP_EXACT 1
#endif

#endif
