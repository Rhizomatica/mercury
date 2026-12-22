#!/usr/bin/env python3
"""An MFSK LDPC code (modem/mfsk/mfsk_ldpc.h) by progressive edge growth.

    utils/mfsk_ldpc_gen.py <out.c> <N> <K> <name> [info column weight] [seed]

The MFSK codes are irregular repeat-accumulate codes in their own table
format: check j holds its information bits and the accumulator's parity bits
K+j-1 and K+j (C), and parity bit j is the XOR of check j's information bits
and parity bit j-1 (Enc), so mfsk_ldpc_encode runs it as a chain.  The
information part is placed as utils/ldpc_ira_peg.py places codec2's: by
progressive edge growth, ties broken by a seeded choice, so a code is
reproduced exactly from its arguments.

Written for MFSK2K at rates above the v1 ladder's 8/16 (Phase 2 of
docs/WEAK-SIGNAL-PARITY-PLAN.md): the same N=1600 codeword, so the same
burst airtime, carrying more of the frame as data.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ldpc_ira_peg import peg_ira  # noqa: E402


def emit(path, n, k, name, dv, seed):
    rows = [[b - 1 for b in r] for r in peg_ira(n, k, dv, seed)]   # info bits, 0-based
    m = n - k
    c_rows = [r + ([k + j - 1] if j else []) + [k + j] for j, r in enumerate(rows)]
    e_rows = [r + ([k + j - 1] if j else []) for j, r in enumerate(rows)]
    cw = max(map(len, c_rows))
    tag = name.replace("/", "_")

    def table(cname, mat, w):
        lines = ["{" + ",".join(str(x) for x in r + [-1] * (w - len(r))) + "}," for r in mat]
        return f"static const int {cname}[{len(mat)}][{w}] = {{\n" + "\n".join(lines) + "\n};\n"

    src = (f"/* Mercury MFSK LDPC rate {name} (N={n}, K={k}): an irregular repeat-\n"
           f" * accumulate code, information columns of weight {dv}, placed by progressive\n"
           f" * edge growth -- utils/mfsk_ldpc_gen.py {os.path.basename(path)} {n} {k} {name} {dv} {seed}.\n"
           f" * Copyright (C) 2026 Rhizomatica.  SPDX-License-Identifier: GPL-3.0-or-later */\n"
           f'#include "mfsk_ldpc.h"\n\n'
           + table(f"C_{tag}", c_rows, cw) + "\n" + table(f"Enc_{tag}", e_rows, cw - 1) + "\n"
           + f"const mfsk_ldpc_code_t mfsk_ldpc_{tag} = {{\n"
           + f"    .N={n}, .K={k}, .P={m}, .cwidth={cw},\n"
           + f'    .C=(const int*)C_{tag}, .Enc=(const int*)Enc_{tag}, .name="{name}" }};\n')
    with open(path, "w", newline="\n") as f:
        f.write(src)
    edges = sum(map(len, c_rows))
    vdeg = max(dv, 2)
    return dict(name=name, cwidth=cw, edges=edges, max_var_degree=vdeg)


if __name__ == "__main__":
    out, n, k, name = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
    dv = int(sys.argv[5]) if len(sys.argv) > 5 else 3
    seed = int(sys.argv[6]) if len(sys.argv) > 6 else 1
    print(emit(out, n, k, name, dv, seed))
