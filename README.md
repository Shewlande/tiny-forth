# tiny-forth

Zero-dependency C11 **64-bit Dual-Stack Bytecode VM & Interactive Forth Compiler** featuring dictionary-based compilation, **Peephole Bytecode Optimizer** (constant folding, strength reduction, redundant stack-op elimination), `RECURSE` with automatic **Tail-Call Optimization (`OP_TAIL`)**, built-in **Bytecode Disassembler (`SEE`)**, backpatched control structures (`IF..ELSE..THEN`, `BEGIN..UNTIL`, `DO..LOOP`), and linear RAM addressing (`VARIABLE`, `ALLOT`, `@`, `!`).

## Build & Verify

    make
    ./tiny-forth --self-test
    ./tiny-forth
