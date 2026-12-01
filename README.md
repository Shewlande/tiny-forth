# tiny-forth

Hardened, zero-dependency C11 **64-bit Dual-Stack Bytecode VM & Interactive Forth Compiler**.

## Features
- **Dedicated Control-Flow Stack & Atomic Rollback**: Prevents out-of-bounds backpatching and automatically rolls back dictionary/code state on compile errors.
- **Peephole Bytecode Optimizer**: Compile-time constant folding, strength reduction, and redundant stack-op elimination.
- **Tail-Call Optimization (`OP_TAIL`) & `RECURSE`**: Constant-space deep recursion with return-stack safety guards.
- **UB & `SIGFPE` Hardened Arithmetic**: Safe `INT64_MIN / -1` handling, `uint64_t` wrap-around semantics, IP bounds checks, and infinite-loop step limits.
- **Built-in Disassembler (`SEE`)**: Inspects compiled bytecode and jump targets live.

## Build & Verify

    make
    ./tiny-forth --self-test
    ./tiny-forth
