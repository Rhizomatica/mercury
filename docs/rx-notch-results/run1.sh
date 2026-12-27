#!/bin/bash
# One cell of docs/RX-NOTCH-FINDINGS.md's tables, with Mercury's own modem tools.
#
#   run1.sh MODE NO_DBHZ CARRIER_DB F0_HZ DRIFT_HZ_PER_S on|off SEED
#
# 40 bursts of one frame (500 ms apart) -> a carrier of CARRIER_DB re the
# burst's RMS ("none" for no carrier) at F0_HZ, drifting DRIFT_HZ_PER_S ->
# white noise (ch --No NO_DBHZ) -> rx_notch on or off -> the stock decoder.
# Prints the frames delivered of 40.
#
# Build first, from the repository root:
#   make -C modem/freedv libfreedvdata.a freedv_data_raw_tx freedv_data_raw_rx ch
#   gcc -O2 -Imodem -o nt_tool docs/rx-notch-results/nt_tool.c modem/rx_notch.c -lm
# and run from the directory that holds nt_tool (NT=path/to/other/nt_tool to
# compare another build of rx_notch.c; FD=path/to/modem/freedv if not ./modem/freedv).
FD=${FD:-modem/freedv}
NT=${NT:-./nt_tool}
W=$(mktemp -d)
$FD/freedv_data_raw_tx --testframes 40 --bursts 40 --framesperburst 1 --delay 500 $1 /dev/zero $W/tx.raw 2>/dev/null
C=$3; [ "$C" = "none" ] && C=-200; $NT carrier $W/tx.raw $W/c.raw $C $4 $5 2>/dev/null
$FD/ch $W/c.raw $W/n.raw --No $2 --seed $7 2>$W/ch.txt
$NT notch $W/n.raw $W/o.raw $6 2>$W/nt.txt
$FD/freedv_data_raw_rx --testframes $1 $W/o.raw /dev/null 2>$W/rx.txt
ok=$(grep -m1 "Coded FER" $W/rx.txt | awk '{print $5-$7}'); snr=$(grep -o "SNR3k(dB): *[-0-9.]*" $W/ch.txt | awk '{print $2}')
echo "$1 No=$2 car=$3 f=$4 drift=$5 notch=$6 snr3k=$snr ok=$ok $(cat $W/nt.txt)"
rm -rf $W
