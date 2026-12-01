# tiny-forth

Zero-dependency C11 **64-bit Dual-Stack Bytecode VM & Interactive Forth Compiler** featuring dictionary-based compilation, backpatched control structures (`IF..ELSE..THEN`, `BEGIN..UNTIL`, `DO..LOOP`), and linear RAM addressing (`VARIABLE`, `ALLOT`, `@`, `!`).

## Build & Run

    make
    ./tiny-forth --self-test
    ./tiny-forth
