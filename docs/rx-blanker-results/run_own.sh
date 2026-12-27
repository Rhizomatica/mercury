#!/bin/bash
# One cell for Mercury's own modes, as run1.sh does for FreeDV's:
#
#   run_own.sh KIND NO_DBHZ CHAN PEAK_DB RATE CLUSTER_MS PERIODIC on|off SEED
#
# KIND psk3 or pskc: 40 frames (utils/psk_file, 0.5 s apart).  KIND mfsk:
# 10 frames of the 1 kHz floor (utils/mfsk_burst_file, mode 100), one file
# each.  Then ch, nb_tool impulses, nb_tool blank, and the tool's decoder.
# Prints the frames delivered.  Build utils/psk_file and utils/mfsk_burst_file
# (make -C utils psk_file mfsk_burst_file) besides run1.sh's tools.
FD=${FD:-modem/freedv}
NB=${NB:-./nb_tool}
U=${U:-utils}
W=$(mktemp -d)
CH=""; [ "$3" != "awgn" ] && CH="--$3 --fading_dir ${FADING:-$FD/unittest}"
head -c 160000 /dev/zero > $W/z.raw
$FD/ch $W/z.raw $W/zn.raw --No $2 --seed $9 2>/dev/null
NR=$($NB rms $W/zn.raw)
P=$4; [ "$P" = "none" ] && P=-200
pipe() {   # pipe IN SEED -> $W/o.raw
    $FD/ch $1 $W/n.raw --No $2 --seed $3 $CH 2>$W/ch.txt
    $NB impulses $W/n.raw $W/i.raw $NR $P $5 $6 $7 $3 2>$W/imp.txt
    $NB blank $W/i.raw $W/o.raw $8 2>$W/nb.txt
}
if [ "$1" = mfsk ]; then
    ok=0; tot=10
    for f in $(seq 1 $tot); do
        s=$(( $9 * 100 + f ))
        $U/mfsk_burst_file tx 100 $s $W/b.raw $W/p.raw 2>/dev/null
        $FD/ch $W/p.raw $W/n.raw --No $2 --seed $s $CH 2>$W/ch.txt
        $NB impulses $W/n.raw $W/i.raw $NR $P $5 $6 $7 $s 2>$W/imp.txt
        $NB blank $W/i.raw $W/o.raw $8 2>$W/nb.txt
        r=$($U/mfsk_burst_file rx 100 $s $W/o.raw 2>/dev/null); ok=$((ok + ${r:-0}))
    done
else
    tot=40
    $U/psk_file tx $1 $tot $9 16000 0.5 $W/tx.raw >/dev/null 2>&1
    $FD/ch $W/tx.raw $W/n.raw --No $2 --seed $9 $CH 2>$W/ch.txt
    $NB impulses $W/n.raw $W/i.raw $NR $P $5 $6 $7 $9 2>$W/imp.txt
    $NB blank $W/i.raw $W/o.raw $8 2>$W/nb.txt
    ok=$($U/psk_file rx $1 $tot $9 $W/o.raw 2>/dev/null | sed -nE 's/.*: ([0-9]+) of [0-9]+ frames decoded.*/\1/p')
fi
echo "$1 No=$2 $3 pk=$4 rate=$5 cl=$6 per=$7 nb=$8 seed=$9 ok=$ok/$tot $(cat $W/imp.txt) $(cat $W/nb.txt)"
rm -rf $W
