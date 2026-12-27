#!/bin/bash
# One cell of docs/RX-BLANKER-FINDINGS.md's tables, with Mercury's own modem tools.
#
#   run1.sh MODE NO_DBHZ CHAN PEAK_DB RATE CLUSTER_MS PERIODIC on|off SEED
#
# 40 bursts of one frame (500 ms apart) -> ch (CHAN: awgn, mpg, mpp or mpd;
# white noise at NO_DBHZ) -> impulse noise (nb_tool impulses: PEAK_DB over the
# noise floor's RMS, RATE events/s; PEAK_DB "none" for no impulses) -> the
# blanker on or off -> the stock decoder.  Prints the frames delivered of 40.
#
# Build first, from the repository root:
#   make -C modem/freedv libfreedvdata.a freedv_data_raw_tx freedv_data_raw_rx ch
#   gcc -O2 -Imodem -o nb_tool docs/rx-blanker-results/nb_tool.c modem/rx_blanker.c -lm
#   ./nb_tool fading DIR/fast_fading_samples.float 1.0 400 1   (and slow_ at 0.1, for mpg)
# (NB=path/to/nb_tool, FD=path/to/modem/freedv, FADING=DIR if not the defaults.)
FD=${FD:-modem/freedv}
NB=${NB:-./nb_tool}
W=$(mktemp -d)
CH=""; [ "$3" != "awgn" ] && CH="--$3 --fading_dir ${FADING:-$FD/unittest}"
$FD/freedv_data_raw_tx --testframes 40 --bursts 40 --framesperburst 1 --delay 500 $1 /dev/zero $W/tx.raw 2>/dev/null
$FD/ch $W/tx.raw $W/n.raw --No $2 --seed $9 $CH 2>$W/ch.txt
head -c 160000 /dev/zero > $W/z.raw
$FD/ch $W/z.raw $W/zn.raw --No $2 --seed $9 2>/dev/null
NR=$($NB rms $W/zn.raw)
P=$4; [ "$P" = "none" ] && P=-200
$NB impulses $W/n.raw $W/i.raw $NR $P $5 $6 $7 $9 2>$W/imp.txt
$NB blank $W/i.raw $W/o.raw $8 2>$W/nb.txt
$FD/freedv_data_raw_rx --testframes $1 $W/o.raw /dev/null 2>$W/rx.txt
ok=$(grep -m1 "Coded FER" $W/rx.txt | awk '{print $5-$7}'); snr=$(grep -o "SNR3k(dB): *[-0-9.]*" $W/ch.txt | awk '{print $2}')
echo "$1 No=$2 $3 pk=$4 rate=$5 cl=$6 per=$7 nb=$8 seed=$9 snr3k=$snr ok=$ok $(cat $W/imp.txt) $(cat $W/nb.txt)"
rm -rf $W
