# tiny-forth

Hardened, zero-dependency C11 **64-bit Dual-Stack Bytecode VM & ANS-Aligned Forth Compiler**.

## Features
- **Dedicated Control-Flow Stack & Atomic Rollback**: Prevents out-of-bounds backpatching (`IF..ELSE..THEN`, `BEGIN..WHILE..REPEAT..UNTIL`, `DO..?DO..LEAVE..LOOP..+LOOP`) and automatically rolls back dictionary/code state on compile errors.
- **Metaprogramming & Peephole Optimizer**: Supports `IMMEDIATE`, `POSTPONE`, `,`, `COMPILE,`, `[`, `]`, `EXECUTE`, and compile-time constant folding / strength reduction.
- **Tail-Call Optimization (`OP_TAIL`) & `RECURSE`**: Constant-space deep recursion with return-stack safety guards.
- **UB & `SIGFPE` Hardened Arithmetic**: Safe `INT64_MIN / -1` handling, `uint64_t` wrap-around semantics, IP bounds checks, dynamic line reader, and infinite-loop step limits.
- **Built-in Disassembler (`SEE`)**: Inspects compiled bytecode and jump targets live.

## Build & Verify

    make
    ./tiny-forth --self-test
    ./tiny-forth
