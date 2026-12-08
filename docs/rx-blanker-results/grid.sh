#!/bin/bash
# grid.sh OUT: the DATAC3 impulse grid of docs/RX-BLANKER-FINDINGS.md, blanker
# off and on, run from the repository root (see run1.sh for the builds);
# tab.py OUT prints the table.  MODE, CHS ("No:chan ..."), PKS, NBS override.
S=${S:-$PWD}; cd $S
export NB=${NB:-$S/nb_tool} FD=${FD:-$S/modem/freedv} FADING=${FADING:-$S/fading} R=${R:-$S/docs/rx-blanker-results/run1.sh}
MODE=${MODE:-DATAC3}; CHS=${CHS:-"-13:awgn -16:mpp -18:mpp"}; NBS=${NBS:-"off on"}
( for ch in $CHS; do for pk in ${PKS:-20 30 40}; do for ty in "20 0 0" "5 20 0" "120 0 1"; do for nb in $NBS; do for sd in 1 2; do echo "$R $MODE ${ch%:*} ${ch#*:} $pk $ty $nb $sd"; done; done; done; done; done ) | xargs -P 8 -I{} bash -c "{}" > $1
