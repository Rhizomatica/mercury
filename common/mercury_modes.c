/* Startup/listen mode table (index -> FreeDV mode).
 *
 * Its own translation unit so that anything needing the index<->mode mapping
 * can link it without dragging in mercury_cli.c's audioio/radio_io/ldpc
 * dependencies.  That matters for the control-port tests, which assert on the
 * index space the MODE command accepts: duplicating the table in the test
 * would let the two drift apart and silently invalidate those assertions.
 *
 * The index space is the user-facing one: `-m <index>`, `-l` to list, and the
 * MODE control-port command all speak it, so entries must only ever be
 * appended -- reordering would silently repoint every operator's config.
 */

#include "freedv_api.h"
#include "mercury_cli.h"
#include "../modem/modem_mfsk.h"   /* MERCURY_MODE_MFSK */
#include "../modem/modem_psk.h"    /* MERCURY_MODE_PSK3 */

int freedv_modes[] = { FREEDV_MODE_DATAC1,
                       FREEDV_MODE_DATAC3,
                       FREEDV_MODE_DATAC0,
                       FREEDV_MODE_DATAC4,
                       FREEDV_MODE_DATAC13,
                       FREEDV_MODE_DATAC14,
                       FREEDV_MODE_FSK_LDPC,
                       FREEDV_MODE_DATAC15,
                       FREEDV_MODE_DATAC16,
                       FREEDV_MODE_DATAC17,
                       FREEDV_MODE_QAM16C2,
                       /* Not a FreeDV mode: our own fringe modem, which the
                        * modem layer opens through its own backend.  Listed
                        * here so -m and MODE can select it like any other. */
                       MERCURY_MODE_MFSK,
                       /* ...and its 500 Hz geometry, the floor of a BW500
                        * session. */
                       MERCURY_MODE_MFSK_N32,
                       /* 2.0: BW2750's wide top rungs and BW500's narrow
                        * rungs, after the floors so no index above moves. */
                       FREEDV_MODE_DATAC17W,
                       FREEDV_MODE_QAM16C2W,
                       FREEDV_MODE_DATAN1,
                       FREEDV_MODE_QAM16N1,
                       FREEDV_MODE_QAM16N2,
                       /* the 2 kHz MFSK rung */
                       MERCURY_MODE_MFSK_W2,
                       /* the three-carrier PSK rung */
                       MERCURY_MODE_PSK3,
                       /* the short control frame */
                       MERCURY_MODE_PSKC,
                       /* rung 7: 64-QAM on BW2300 and BW2750 */
                       FREEDV_MODE_QAM64C2,
                       FREEDV_MODE_QAM64C2W };

char *freedv_mode_names[] = { "DATAC1",
                              "DATAC3",
                              "DATAC0",
                              "DATAC4",
                              "DATAC13",
                              "DATAC14",
                              "FSK_LDPC",
                              "DATAC15",
                              "DATAC16",
                              "DATAC17",
                              "QAM16C2",
                              "MFSK",
                              "MFSK500",
                              "DATAC17W",
                              "QAM16C2W",
                              "DATAN1",
                              "QAM16N1",
                              "QAM16N2",
                              "MFSK2K",
                              "PSK3",
                              "PSKC",
                              "QAM64C2",
                              "QAM64C2W" };

int mercury_cli_mode_count(void)
{
    return (int)(sizeof(freedv_modes) / sizeof(freedv_modes[0]));
}
