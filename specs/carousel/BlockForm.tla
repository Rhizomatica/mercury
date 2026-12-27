----------------------------- MODULE BlockForm -----------------------------
(* A compressing session's blocks (datalink_arq/carousel.c, open_block and  *)
(* the delivery; arq_crypto.c, fill_compressed; car_comp.h): the sender     *)
(* encodes the queued bytes through its model until the block's room is     *)
(* full, and the block goes compressed or stored, whichever carries more of *)
(* them (car_comp_wins).                                                    *)
(*                                                                          *)
(* A model is what it has been fed: the sequence of bytes.  A block encoded *)
(* on one model decodes only on an equal one.  Each byte costs the coder 1, *)
(* 2 or 3 units, any of them (what the model makes of a byte is not         *)
(* modelled, only that it is known once the byte is encoded); stored, a     *)
(* byte costs 2.  The room is 2*Room units, the coder's own cost (the       *)
(* count, the flush) is Cost0 units, and the coder takes a byte only with   *)
(* Reserve units left: the most one can cost, and the flush (ENC_RESERVE).  *)
(*                                                                          *)
(*   InOrder      the application gets the bytes in order, each once        *)
(*   Decodes      a compressed block meets the model it was encoded on      *)
(*   ModelsEqual  with nothing on the way the two models are equal          *)
(*   NotBehind    a block carries at least what its room holds stored of    *)
(*                all the application has written, and takes no more of the  *)
(*                air for the same bytes                                    *)
(*                                                                          *)
(* Copyright (C) 2026 Rhizomatica                                           *)
(* SPDX-License-Identifier: GPL-3.0-or-later                                *)
EXTENDS Naturals, Sequences

CONSTANTS
    N,        \* the bytes the application writes
    Room,     \* the bytes a block holds stored
    Cost0,     \* the coder's own cost per block, in units
    Reserve,  \* what must be left for the coder to take one more byte
    Buf,      \* the bytes the sender holds of the application's at once
    Win,      \* blocks on the way at once
    Mutant    \* "none"; "short": a block that did not shrink goes stored with
              \*   only the bytes the coder took (up to #840); "shrank":
              \*   compressed whenever it is shorter than the bytes it took;
              \*   "noabsorb": the sender's model misses the bytes the coder
              \*   did not reach; "deafrx": the receiver's model misses the
              \*   stored bytes; "drain": the sender reads the application
              \*   again only once it holds nothing (#841 review)

VARIABLES
    written,  \* bytes the application has written (byte i is just i)
    held,     \* ...of them, read by the sender (comp_buf, up to Buf at once)
    opened,   \* ...of them, in blocks
    tx, rx,   \* what each model has been fed
    way,      \* the blocks on the way, in order
    part,     \* bytes of the first of them already delivered (stored only)
    got,      \* what the peer's application has
    last,     \* the last block: what it carried, raw, its units (NotBehind)
    bad       \* a compressed block met another model

vars == <<written, held, opened, tx, rx, way, part, got, last, bad>>

Least(a, b) == IF a < b THEN a ELSE b
Bytes(a, b) == [i \in 1 .. (b - a) |-> a + i]     \* bytes a+1 .. b

RECURSIVE Sum(_, _)
Sum(c, k) == IF k = 0 THEN 0 ELSE c[k] + Sum(c, k - 1)

Init == /\ written = 0 /\ held = 0 /\ opened = 0 /\ part = 0 /\ bad = FALSE
        /\ tx = <<>> /\ rx = <<>> /\ way = <<>> /\ got = <<>>
        /\ last = [carried |-> 0, raw |-> 0, units |-> 0]

Write == /\ written < N
         /\ \E n \in 1 .. (N - written) : written' = written + n
         /\ UNCHANGED <<held, opened, tx, rx, way, part, got, last, bad>>

(* The bytes the coder takes at the costs c: one after the other while the  *)
(* reserve is there; none if it never was.                                  *)
Fits(c, k) == Cost0 + Sum(c, k) + Reserve <= 2 * Room
Taken(c, avail) ==
    CHOOSE k \in 0 .. avail :
        /\ \A j \in 0 .. k - 1 : Fits(c, j)
        /\ k = avail \/ ~Fits(c, k)

Open ==
    /\ Len(way) < Win
    /\ opened < written
    /\ LET read  == IF Mutant = "drain" /\ held > opened THEN held
                    ELSE Least(written, opened + Buf)
           avail == read - opened
           raw   == Least(avail, Room)
       IN \E c \in [1 .. avail -> 1 .. 3] :
          LET used  == Taken(c, avail)
              coded == IF used = 0 THEN 0 ELSE Cost0 + Sum(c, used)
              wins  == IF Mutant \in {"short", "shrank"}
                       THEN used > 0 /\ coded < 2 * used
                       ELSE used > raw \/ (used = raw /\ coded < 2 * raw)
              take  == IF wins THEN used
                       ELSE IF Mutant = "short" /\ used > 0 THEN used
                       ELSE raw
              fed   == IF Mutant = "noabsorb" /\ ~wins THEN used ELSE take
          IN /\ way' = Append(way, [comp |-> wins, from |-> opened,
                                    to |-> opened + take, on |-> tx])
             /\ tx' = tx \o Bytes(opened, opened + fed)
             /\ opened' = opened + take
             /\ held' = read
             /\ last' = [carried |-> take, raw |-> Least(written - opened, Room),
                         units |-> IF wins THEN coded ELSE 2 * take]
    /\ UNCHANGED <<written, rx, part, got, bad>>

(* A stored block is delivered as it arrives, a byte or more at a time; a   *)
(* compressed one through the model.                                        *)
Deliver ==
    /\ way # <<>>
    /\ LET b == way[1] IN
       IF b.comp
       THEN /\ bad' = (bad \/ (rx # b.on))
            /\ got' = got \o Bytes(b.from, b.to)
            /\ rx' = rx \o Bytes(b.from, b.to)
            /\ way' = Tail(way) /\ part' = 0
       ELSE \E n \in 1 .. (b.to - b.from - part) :
            LET new == Bytes(b.from + part, b.from + part + n)
                all == part + n = b.to - b.from
            IN /\ got' = got \o new
               /\ rx' = IF Mutant = "deafrx" THEN rx ELSE rx \o new
               /\ way' = IF all THEN Tail(way) ELSE way
               /\ part' = IF all THEN 0 ELSE part + n
               /\ bad' = bad
    /\ UNCHANGED <<written, held, opened, tx, last>>

Done == written = N /\ opened = N /\ way = <<>> /\ UNCHANGED vars

Next == Write \/ Open \/ Deliver \/ Done
Spec == Init /\ [][Next]_vars

InOrder     == got = Bytes(0, Len(got))
Decodes     == ~bad
ModelsEqual == way = <<>> => tx = rx
NotBehind   == /\ last.carried >= last.raw
               /\ last.carried = last.raw => last.units <= 2 * last.raw
=============================================================================
