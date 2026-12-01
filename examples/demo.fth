\ Demo: Fibonacci dizisi ve asal sayi kontrolu
: FIB-SEQ ( n -- ) 0 1 ROT 0 DO OVER . OVER + SWAP LOOP DROP DROP CR ;
: PRIME? ( n -- flag ) DUP 2 < IF DROP 0 EXIT THEN DUP 2 = IF DROP -1 EXIT THEN DUP 2 DO DUP I MOD 0 = IF DROP 0 UNLOOP EXIT THEN LOOP DROP -1 ;
." Ilk 12 Fibonacci Sayisi: " 12 FIB-SEQ
