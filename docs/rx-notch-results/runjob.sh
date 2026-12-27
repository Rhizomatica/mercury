#!/bin/bash
# runjob.sh VARIANT(off|old|new) MODE NO CARRIER_DB F0 DRIFT
cd "$(dirname "$0")"
v=$1; shift
case $v in off) NT=./nt_tool_new; sw=off;; old) NT=./nt_tool_old; sw=on;; new) NT=./nt_tool_new; sw=on;; esac
echo "$v $(NT=$NT ./run1.sh $1 $2 $3 $4 $5 $sw 1)"
