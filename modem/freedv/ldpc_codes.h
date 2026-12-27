/*
  FILE...: ldpc_codes.h
  AUTHOR.: David Rowe
  CREATED: July 2020

  Array of LDPC codes used for various Codec2 waveforms.
*/

#ifndef __LDPC_CODES__

#ifdef __cplusplus
extern "C" {
#endif

#include "mpdecode_core.h"

extern struct LDPC ldpc_codes[];
int ldpc_codes_num(void);
void ldpc_codes_list();
int ldpc_codes_find(char name[]);
/* Copy a code from the table into ldpc.  It does not build the decoder: the
 * owner calls ldpc_flat_attach(ldpc) at open (freedv_open_advanced() does it
 * for every FreeDV instance). */
void ldpc_codes_setup(struct LDPC *ldpc, char name[]);

#ifdef __cplusplus
}
#endif

#endif
