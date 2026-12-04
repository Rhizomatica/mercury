/*
  FILE...: mpdecode_core.h
  AUTHOR.: David Rowe
  CREATED: Sep 2016

  C-callable core functions for MpDecode, so they can be used for
  Octave and C programs.  Also some convenience functions to help use
  the C-callable LDPC decoder in C programs.
*/

#ifndef __MPDECODE_CORE__
#define __MPDECODE_CORE__

#include <stdint.h>

#include "comp.h"

struct ldpc_flat;

struct LDPC {
  char name[32];
  int max_iter;
  int dec_type;
  int q_scale_factor;
  int r_scale_factor;
  int CodeLength;
  int NumberParityBits;
  int NumberRowsHcols;
  int max_row_weight;
  int max_col_weight;

  uint16_t *H_rows;
  uint16_t *H_cols;

  /* these two are fixed to code params */
  int ldpc_data_bits_per_frame;
  int ldpc_coded_bits_per_frame;

  /* support for partial use of data bits in codeword and unequal protection
   * schemes */
  int protection_mode;
  int data_bits_per_frame;
  int coded_bits_per_frame;

  /* Mercury: stop a decode that is going nowhere.  0 = run to max_iter as
   * always (the default; the code table leaves it zero).  See
   * SumProductStall() in mpdecode_core.c for the rule. */
  int early_stop;
  /* Mercury: 1 if the rule applies to this code at all (only DATAC1's), set
   * once by ldpc_codes_setup() so the decode path compares no names.  A
   * struct filled any other way leaves it 0: the rule never runs there. */
  int early_stop_code;

  /* The flat-array decoder of ldpc_flat.c, which gives the same results bit
   * for bit (docs/LDPC-FAST-FINDINGS.md).  NULL = the stock decoder (the
   * default; the code table leaves it NULL).  Built by ldpc_flat_attach()
   * and owned by this instance; a struct LDPC that holds one must not be
   * copied and then both copies released.  A struct LDPC filled by hand
   * rather than by ldpc_codes_setup() must set it to NULL. */
  struct ldpc_flat *flat;
};

/* Switch the flat decoder of an instance on (it is built here, so that no
 * decode allocates) or off (it is freed).  Returns 1 when the instance now
 * decodes with it; 0 with on set means the flat decoder declined the graph
 * or memory ran out, and the stock decoder stays. */
int ldpc_flat_attach(struct LDPC *ldpc, int on);

int ldpc_early_stop_applies(const char *code_name);

void encode(struct LDPC *ldpc, unsigned char ibits[], unsigned char pbits[]);

int run_ldpc_decoder(struct LDPC *ldpc, uint8_t out_char[], float input[],
                     int *parityCheckCount);

void sd_to_llr(float llr[], float sd[], int n);
void Demod2D(float symbol_likelihood[], COMP r[], COMP S_matrix[], int M,
             float EsNo, float fading[], float mean_amp, int number_symbols);
void Somap(float bit_likelihood[], float symbol_likelihood[], int M, int bps,
           int number_symbols);
void symbols_to_llrs(float llr[], COMP rx_qpsk_symbols[], float rx_amps[],
                     float EsNo, float mean_amp, int bps, int nsyms);
void fsk_rx_filt_to_llrs(float llr[], float rx_filt[], float v_est,
                         float SNRest, int M, int nsyms);

void ldpc_print_info(struct LDPC *ldpc);

/* HARQ combined-decode acceptance gate.  A Chase-combined decode is trusted
 * (subject to its CRC) only if it satisfied at least this fraction of the
 * mother-code parity checks.  A converged decode clears essentially all of
 * them; a non-converged one sits near the ~50% binomial floor, so 90%
 * separates the two populations with margin.  Kept here as the single source
 * of the threshold so freedv_comp_short_rx_ofdm() and its unit test agree. */
static inline int ldpc_harq_combine_parity_ok(int parity_check_count,
                                              int number_parity_bits) {
  return parity_check_count >= (number_parity_bits * 9) / 10;
}

#endif
