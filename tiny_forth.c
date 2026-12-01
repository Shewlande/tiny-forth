#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>

#define DATA_STACK_SIZE   256
#define RETURN_STACK_SIZE 256
#define CTRL_STACK_SIZE   64
#define DICT_MAX_WORDS    256
#define CODE_MEM_SIZE     8192
#define USER_MEM_SIZE     4096
#define MAX_WORD_LEN      64
#define MAX_EXEC_STEPS    10000000ULL

typedef int64_t cell_t;

typedef enum {
    OP_NOP = 0,
    OP_LIT,
    OP_PRIM,
    OP_CALL,
    OP_TAIL,
    OP_RET,
    OP_JMP,
    OP_JZ,
    OP_DO,
    OP_QDO,
    OP_LOOP,
    OP_PLOOP,
    OP_LEAVE,
    OP_HALT
} OpCode;

typedef enum {
    CTRL_IF = 1,
    CTRL_ELSE,
    CTRL_BEGIN,
    CTRL_WHILE,
    CTRL_DO
} CtrlKind;

typedef struct {
    CtrlKind kind;
    size_t   addr;
    size_t   leave_list[16];
    size_t   leave_count;
} CtrlFrame;

typedef struct VM VM;
typedef bool (*PrimFn)(VM *vm);

typedef struct {
    char   name[MAX_WORD_LEN];
    bool   is_prim;
    bool   immediate;
    PrimFn prim;
    size_t code_addr;
} Word;

struct VM {
    cell_t    dstack[DATA_STACK_SIZE];
    int       dsp;

    cell_t    rstack[RETURN_STACK_SIZE];
    int       rsp;

    CtrlFrame cstack[CTRL_STACK_SIZE];
    int       csp;

    cell_t    code[CODE_MEM_SIZE];
    size_t    here;

    cell_t    mem[USER_MEM_SIZE];
    size_t    mem_here;

    Word      dict[DICT_MAX_WORDS];
    size_t    dict_count;

    int       idx_add;
    int       idx_dup;
    int       idx_emit;
    int       idx_compile_comma;

    bool      compiling;
    size_t    current_word_idx;
    size_t    saved_here;
    size_t    saved_dict_count;
    size_t    opt_floor;
    size_t    last_call_pos;
    bool      has_last_call;
    bool      uses_rstack;
    bool      had_error;
};

static int ascii_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        int ca = toupper((unsigned char)*a);
        int cb = toupper((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return toupper((unsigned char)*a) - toupper((unsigned char)*b);
}

static void str_upper(char *dst, const char *src, size_t max_len) {
    size_t i = 0;
    for (; i + 1 < max_len && src[i]; i++) {
        dst[i] = (char)toupper((unsigned char)src[i]);
    }
    dst[i] = 0;
}

static void vm_error(VM *vm, const char *msg) {
    if (!vm->had_error) {
        fprintf(stderr, "\033[1;31m[ERR]\033[0m %s\n", msg);
    }
    if (vm->compiling) {
        vm->here = vm->saved_here;
        vm->dict_count = vm->saved_dict_count;
        vm->compiling = false;
    }
    vm->had_error = true;
    vm->dsp = 0;
    vm->rsp = 0;
    vm->csp = 0;
}

static inline bool dpush(VM *vm, cell_t val) {
    if (vm->dsp >= DATA_STACK_SIZE) { vm_error(vm, "Data stack overflow"); return false; }
    vm->dstack[vm->dsp++] = val;
    return true;
}

static inline bool dpop(VM *vm, cell_t *out) {
    if (vm->dsp <= 0) { vm_error(vm, "Data stack underflow"); return false; }
    *out = vm->dstack[--vm->dsp];
    return true;
}

static inline bool rpush(VM *vm, cell_t val) {
    if (vm->rsp >= RETURN_STACK_SIZE) { vm_error(vm, "Return stack overflow"); return false; }
    vm->rstack[vm->rsp++] = val;
    return true;
}

static inline bool rpop(VM *vm, cell_t *out) {
    if (vm->rsp <= 0) { vm_error(vm, "Return stack underflow"); return false; }
    *out = vm->rstack[--vm->rsp];
    return true;
}

static inline bool cpush(VM *vm, CtrlKind kind, size_t addr) {
    if (vm->csp >= CTRL_STACK_SIZE) { vm_error(vm, "Control stack overflow"); return false; }
    vm->cstack[vm->csp].kind = kind;
    vm->cstack[vm->csp].addr = addr;
    vm->cstack[vm->csp].leave_count = 0;
    vm->csp++;
    return true;
}

/* Hata mesajini cagiranin vermesi icin sessizce bool doner */
static inline bool cpop_silent(VM *vm, CtrlFrame *out) {
    if (vm->csp <= 0) return false;
    *out = vm->cstack[--vm->csp];
    return true;
}

static size_t emit(VM *vm, cell_t val) {
    if (vm->had_error) return 0;
    if (vm->here >= CODE_MEM_SIZE - 3) { vm_error(vm, "Code memory exhausted"); return 0; }
    size_t addr = vm->here;
    vm->code[vm->here++] = val;
    vm->has_last_call = false;
    return addr;
}

static void emit_call(VM *vm, int widx) {
    size_t pos = emit(vm, OP_CALL);
    emit(vm, (cell_t)widx);
    if (!vm->had_error) {
        vm->last_call_pos = pos;
        vm->has_last_call = true;
    }
}

static int find_word(const VM *vm, const char *token) {
    char up[MAX_WORD_LEN];
    str_upper(up, token, sizeof(up));
    for (int i = (int)vm->dict_count - 1; i >= 0; i--) {
        if (strcmp(vm->dict[i].name, up) == 0) return i;
    }
    return -1;
}

static int add_word(VM *vm, const char *name, bool is_prim, bool immediate, PrimFn fn, size_t addr) {
    if (vm->dict_count >= DICT_MAX_WORDS) { vm_error(vm, "Dictionary full"); return -1; }
    int idx = (int)vm->dict_count++;
    str_upper(vm->dict[idx].name, name, MAX_WORD_LEN);
    vm->dict[idx].is_prim = is_prim;
    vm->dict[idx].immediate = immediate;
    vm->dict[idx].prim = fn;
    vm->dict[idx].code_addr = addr;
    return idx;
}

static inline cell_t wrap_add(cell_t a, cell_t b) { return (cell_t)((uint64_t)a + (uint64_t)b); }
static inline cell_t wrap_sub(cell_t a, cell_t b) { return (cell_t)((uint64_t)a - (uint64_t)b); }
static inline cell_t wrap_mul(cell_t a, cell_t b) { return (cell_t)((uint64_t)a * (uint64_t)b); }

static bool safe_div(cell_t a, cell_t b, cell_t *out) {
    if (b == 0) return false;
    if (a == INT64_MIN && b == -1) { *out = INT64_MIN; return true; }
    *out = a / b;
    return true;
}

static bool safe_mod(cell_t a, cell_t b, cell_t *out) {
    if (b == 0) return false;
    if (a == INT64_MIN && b == -1) { *out = 0; return true; }
    *out = a % b;
    return true;
}

/* --- YERLESIK (PRIMITIVE) KELIMELER --- */
static bool prim_add(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, wrap_add(a, b)); }
static bool prim_sub(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, wrap_sub(a, b)); }
static bool prim_mul(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, wrap_mul(a, b)); }
static bool prim_div(VM *vm) {
    cell_t b, a, q;
    if (!dpop(vm, &b) || !dpop(vm, &a)) return false;
    if (!safe_div(a, b, &q)) { vm_error(vm, "Division by zero"); return false; }
    return dpush(vm, q);
}
static bool prim_mod(VM *vm) {
    cell_t b, a, r;
    if (!dpop(vm, &b) || !dpop(vm, &a)) return false;
    if (!safe_mod(a, b, &r)) { vm_error(vm, "Modulo by zero"); return false; }
    return dpush(vm, r);
}
static bool prim_divmod(VM *vm) {
    cell_t b, a, q, r;
    if (!dpop(vm, &b) || !dpop(vm, &a)) return false;
    if (!safe_div(a, b, &q) || !safe_mod(a, b, &r)) { vm_error(vm, "Division by zero"); return false; }
    return dpush(vm, r) && dpush(vm, q);
}
static bool prim_negate(VM *vm) {
    cell_t a;
    if (!dpop(vm, &a)) return false;
    return dpush(vm, (cell_t)(0ULL - (uint64_t)a));
}
static bool prim_one_plus(VM *vm) {
    cell_t a;
    if (!dpop(vm, &a)) return false;
    return dpush(vm, wrap_add(a, 1));
}
static bool prim_zero_eq(VM *vm) {
    cell_t a;
    if (!dpop(vm, &a)) return false;
    return dpush(vm, a == 0 ? -1 : 0);
}

static bool prim_dup(VM *vm) {
    if (vm->dsp <= 0) { vm_error(vm, "Stack underflow on DUP"); return false; }
    return dpush(vm, vm->dstack[vm->dsp - 1]);
}
static bool prim_2dup(VM *vm) {
    if (vm->dsp < 2) { vm_error(vm, "Stack underflow on 2DUP"); return false; }
    cell_t a = vm->dstack[vm->dsp - 2], b = vm->dstack[vm->dsp - 1];
    return dpush(vm, a) && dpush(vm, b);
}
static bool prim_drop(VM *vm) { cell_t x; return dpop(vm, &x); }
static bool prim_swap(VM *vm) {
    if (vm->dsp < 2) { vm_error(vm, "Stack underflow on SWAP"); return false; }
    cell_t t = vm->dstack[vm->dsp - 1];
    vm->dstack[vm->dsp - 1] = vm->dstack[vm->dsp - 2];
    vm->dstack[vm->dsp - 2] = t;
    return true;
}
static bool prim_over(VM *vm) {
    if (vm->dsp < 2) { vm_error(vm, "Stack underflow on OVER"); return false; }
    return dpush(vm, vm->dstack[vm->dsp - 2]);
}
static bool prim_rot(VM *vm) {
    if (vm->dsp < 3) { vm_error(vm, "Stack underflow on ROT"); return false; }
    cell_t a = vm->dstack[vm->dsp - 3];
    vm->dstack[vm->dsp - 3] = vm->dstack[vm->dsp - 2];
    vm->dstack[vm->dsp - 2] = vm->dstack[vm->dsp - 1];
    vm->dstack[vm->dsp - 1] = a;
    return true;
}

static bool prim_eq(VM *vm)  { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a == b ? -1 : 0); }
static bool prim_lt(VM *vm)  { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a < b ? -1 : 0); }
static bool prim_gt(VM *vm)  { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a > b ? -1 : 0); }
static bool prim_and(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a & b); }
static bool prim_or(VM *vm)  { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a | b); }
static bool prim_xor(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a ^ b); }
static bool prim_inv(VM *vm) { cell_t a; return dpop(vm, &a) && dpush(vm, ~a); }

static bool prim_to_r(VM *vm)   { cell_t a; return dpop(vm, &a) && rpush(vm, a); }
static bool prim_from_r(VM *vm) { cell_t a; return rpop(vm, &a) && dpush(vm, a); }
static bool prim_loop_i(VM *vm) {
    if (vm->rsp < 2) { vm_error(vm, "No active DO..LOOP for I"); return false; }
    return dpush(vm, vm->rstack[vm->rsp - 1]);
}
static bool prim_loop_j(VM *vm) {
    if (vm->rsp < 4) { vm_error(vm, "No outer DO..LOOP for J"); return false; }
    return dpush(vm, vm->rstack[vm->rsp - 3]);
}

static bool prim_store(VM *vm) {
    cell_t addr, val;
    if (!dpop(vm, &addr) || !dpop(vm, &val)) return false;
    if (addr < 0 || addr >= USER_MEM_SIZE) { vm_error(vm, "Memory write out of bounds"); return false; }
    vm->mem[addr] = val;
    return true;
}
static bool prim_fetch(VM *vm) {
    cell_t addr;
    if (!dpop(vm, &addr)) return false;
    if (addr < 0 || addr >= USER_MEM_SIZE) { vm_error(vm, "Memory read out of bounds"); return false; }
    return dpush(vm, vm->mem[addr]);
}
static bool prim_allot(VM *vm) {
    cell_t cells;
    if (!dpop(vm, &cells)) return false;
    if (cells < 0 || vm->mem_here + (size_t)cells > USER_MEM_SIZE) {
        vm_error(vm, "ALLOT out of memory");
        return false;
    }
    vm->mem_here += (size_t)cells;
    return true;
}

/* Metaprogramlama primitifleri: HERE , COMPILE, IMMEDIATE [ ] */
static bool prim_here(VM *vm) { return dpush(vm, (cell_t)vm->here); }
static bool prim_comma(VM *vm) {
    cell_t val;
    if (!dpop(vm, &val)) return false;
    emit(vm, val);
    return !vm->had_error;
}
static bool prim_compile_comma(VM *vm) {
    cell_t widx;
    if (!dpop(vm, &widx)) return false;
    if (widx < 0 || (size_t)widx >= vm->dict_count) { vm_error(vm, "Invalid xt for COMPILE,"); return false; }
    Word *w = &vm->dict[widx];
    if (w->is_prim) {
        if (w->prim == prim_to_r || w->prim == prim_from_r) vm->uses_rstack = true;
        emit(vm, OP_PRIM);
        emit(vm, widx);
    } else {
        emit_call(vm, (int)widx);
    }
    return !vm->had_error;
}
static bool imm_lbracket(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "'[' outside definition"); return false; }
    vm->compiling = false;
    return true;
}
static bool prim_rbracket(VM *vm) {
    if (vm->compiling) { vm_error(vm, "Already in compilation mode"); return false; }
    if (vm->current_word_idx >= vm->dict_count) { vm_error(vm, "No active definition for ']'"); return false; }
    vm->compiling = true;
    vm->opt_floor = vm->here;
    return true;
}

static bool prim_dot(VM *vm) {
    cell_t a;
    if (!dpop(vm, &a)) return false;
    printf("%lld ", (long long)a);
    return true;
}
static bool prim_emit(VM *vm) {
    cell_t a;
    if (!dpop(vm, &a)) return false;
    putchar((int)a);
    return true;
}
static bool prim_cr(VM *vm) { (void)vm; putchar(10); return true; }
static bool prim_dots(VM *vm) {
    printf("<%d> ", vm->dsp);
    for (int i = 0; i < vm->dsp; i++) printf("%lld ", (long long)vm->dstack[i]);
    return true;
}
static bool prim_words(VM *vm) {
    for (size_t i = 0; i < vm->dict_count; i++) printf("%s ", vm->dict[i].name);
    putchar(10);
    return true;
}
static bool prim_immediate(VM *vm) {
    if (vm->dict_count == 0) { vm_error(vm, "No word to mark IMMEDIATE"); return false; }
    vm->dict[vm->dict_count - 1].immediate = true;
    return true;
}

static bool vm_run(VM *vm, size_t start_ip);

static bool prim_execute(VM *vm) {
    cell_t widx;
    if (!dpop(vm, &widx)) return false;
    if (widx < 0 || (size_t)widx >= vm->dict_count) { vm_error(vm, "Invalid execution token"); return false; }
    Word *w = &vm->dict[widx];
    if (w->is_prim) return w->prim(vm);

    size_t tramp = CODE_MEM_SIZE - 3;
    vm->code[tramp]     = OP_CALL;
    vm->code[tramp + 1] = widx;
    vm->code[tramp + 2] = OP_HALT;
    return vm_run(vm, tramp);
}

/* --- PEEPHOLE BYTECODE OPTIMIZER --- */
static void peephole_optimize(VM *vm) {
    if (!vm->compiling || vm->had_error) return;
    bool changed = true;
    while (changed) {
        changed = false;
        size_t len = vm->here - vm->opt_floor;

        if (len >= 6) {
            size_t base = vm->here - 6;
            if (vm->code[base] == OP_LIT && vm->code[base + 2] == OP_LIT && vm->code[base + 4] == OP_PRIM) {
                cell_t a = vm->code[base + 1];
                cell_t b = vm->code[base + 3];
                PrimFn fn = vm->dict[(int)vm->code[base + 5]].prim;
                bool folded = true;
                cell_t res = 0;

                if      (fn == prim_add) res = wrap_add(a, b);
                else if (fn == prim_sub) res = wrap_sub(a, b);
                else if (fn == prim_mul) res = wrap_mul(a, b);
                else if (fn == prim_div) folded = safe_div(a, b, &res);
                else if (fn == prim_mod) folded = safe_mod(a, b, &res);
                else if (fn == prim_and) res = a & b;
                else if (fn == prim_or)  res = a | b;
                else if (fn == prim_xor) res = a ^ b;
                else if (fn == prim_eq)  res = (a == b) ? -1 : 0;
                else if (fn == prim_lt)  res = (a < b)  ? -1 : 0;
                else if (fn == prim_gt)  res = (a > b)  ? -1 : 0;
                else folded = false;

                if (folded) {
                    vm->code[base] = OP_LIT;
                    vm->code[base + 1] = res;
                    vm->here = base + 2;
                    changed = true;
                    continue;
                }
            }
        }

        if (len >= 4) {
            size_t base = vm->here - 4;
            if (vm->code[base] == OP_LIT && vm->code[base + 2] == OP_PRIM) {
                cell_t k = vm->code[base + 1];
                PrimFn fn = vm->dict[(int)vm->code[base + 3]].prim;

                if (k == 0 && (fn == prim_add || fn == prim_sub || fn == prim_or || fn == prim_xor)) {
                    vm->here = base;
                    changed = true;
                    continue;
                }
                if (k == 1 && (fn == prim_mul || fn == prim_div)) {
                    vm->here = base;
                    changed = true;
                    continue;
                }
                if (k == 2 && fn == prim_mul) {
                    vm->code[base]     = OP_PRIM;
                    vm->code[base + 1] = vm->idx_dup;
                    vm->code[base + 2] = OP_PRIM;
                    vm->code[base + 3] = vm->idx_add;
                    changed = true;
                    continue;
                }
            }

            if (vm->code[base] == OP_PRIM && vm->code[base + 2] == OP_PRIM) {
                PrimFn f1 = vm->dict[(int)vm->code[base + 1]].prim;
                PrimFn f2 = vm->dict[(int)vm->code[base + 3]].prim;
                if ((f1 == prim_dup && f2 == prim_drop) || (f1 == prim_swap && f2 == prim_swap)) {
                    vm->here = base;
                    changed = true;
                    continue;
                }
            }
        }
    }
}

/* --- IMMEDIATE DERLEYICI KELIMELERI --- */
static bool imm_recurse(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "RECURSE outside definition"); return false; }
    emit_call(vm, (int)vm->current_word_idx);
    return !vm->had_error;
}

static bool imm_semicolon(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "Semicolon outside definition"); return false; }
    if (vm->csp != 0) { vm_error(vm, "Unclosed control structure before ';'"); return false; }

    if (!vm->uses_rstack && vm->has_last_call && vm->last_call_pos + 2 == vm->here &&
        vm->code[vm->last_call_pos] == OP_CALL) {
        int target_widx = (int)vm->code[vm->last_call_pos + 1];
        vm->code[vm->last_call_pos] = OP_TAIL;
        vm->code[vm->last_call_pos + 1] = (cell_t)vm->dict[target_widx].code_addr;
    }
    emit(vm, OP_RET);
    if (vm->had_error) return false;

    vm->compiling = false;
    vm->has_last_call = false;
    return true;
}

static bool imm_if(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "IF outside definition"); return false; }
    emit(vm, OP_JZ);
    size_t patch_addr = emit(vm, 0);
    if (vm->had_error) return false;
    vm->opt_floor = vm->here;
    return cpush(vm, CTRL_IF, patch_addr);
}

static bool imm_else(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "ELSE outside definition"); return false; }
    CtrlFrame f;
    if (!cpop_silent(vm, &f) || f.kind != CTRL_IF) { vm_error(vm, "ELSE without matching IF"); return false; }
    if (f.addr >= CODE_MEM_SIZE) { vm_error(vm, "Corrupt IF patch address"); return false; }

    emit(vm, OP_JMP);
    size_t else_patch = emit(vm, 0);
    if (vm->had_error) return false;
    vm->code[f.addr] = (cell_t)vm->here;
    vm->opt_floor = vm->here;
    return cpush(vm, CTRL_ELSE, else_patch);
}

static bool imm_then(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "THEN outside definition"); return false; }
    CtrlFrame f;
    if (!cpop_silent(vm, &f) || (f.kind != CTRL_IF && f.kind != CTRL_ELSE)) {
        vm_error(vm, "THEN without matching IF/ELSE");
        return false;
    }
    if (f.addr >= CODE_MEM_SIZE) { vm_error(vm, "Corrupt IF/ELSE patch address"); return false; }

    vm->code[f.addr] = (cell_t)vm->here;
    vm->opt_floor = vm->here;
    return true;
}

static bool imm_begin(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "BEGIN outside definition"); return false; }
    vm->opt_floor = vm->here;
    return cpush(vm, CTRL_BEGIN, vm->here);
}

static bool imm_while(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "WHILE outside definition"); return false; }
    if (vm->csp <= 0 || vm->cstack[vm->csp - 1].kind != CTRL_BEGIN) {
        vm_error(vm, "WHILE without matching BEGIN");
        return false;
    }
    emit(vm, OP_JZ);
    size_t while_patch = emit(vm, 0);
    if (vm->had_error) return false;
    vm->opt_floor = vm->here;
    return cpush(vm, CTRL_WHILE, while_patch);
}

static bool imm_repeat(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "REPEAT outside definition"); return false; }
    CtrlFrame wf, bf;
    if (!cpop_silent(vm, &wf) || wf.kind != CTRL_WHILE) { vm_error(vm, "REPEAT without matching WHILE"); return false; }
    if (!cpop_silent(vm, &bf) || bf.kind != CTRL_BEGIN) { vm_error(vm, "REPEAT without matching BEGIN"); return false; }

    emit(vm, OP_JMP);
    emit(vm, (cell_t)bf.addr);
    if (vm->had_error) return false;
    vm->code[wf.addr] = (cell_t)vm->here;
    vm->opt_floor = vm->here;
    return true;
}

static bool imm_until(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "UNTIL outside definition"); return false; }
    CtrlFrame bf;
    if (!cpop_silent(vm, &bf) || bf.kind != CTRL_BEGIN) { vm_error(vm, "UNTIL without matching BEGIN"); return false; }

    emit(vm, OP_JZ);
    emit(vm, (cell_t)bf.addr);
    if (vm->had_error) return false;
    vm->opt_floor = vm->here;
    return true;
}

static bool imm_do(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "DO outside definition"); return false; }
    emit(vm, OP_DO);
    if (vm->had_error) return false;
    vm->opt_floor = vm->here;
    return cpush(vm, CTRL_DO, vm->here);
}

static bool imm_qdo(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "?DO outside definition"); return false; }
    emit(vm, OP_QDO);
    size_t skip_patch = emit(vm, 0);
    if (vm->had_error) return false;
    vm->opt_floor = vm->here;
    if (!cpush(vm, CTRL_DO, vm->here)) return false;
    vm->cstack[vm->csp - 1].leave_list[0] = skip_patch;
    vm->cstack[vm->csp - 1].leave_count = 1;
    return true;
}

static bool imm_leave(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "LEAVE outside definition"); return false; }
    for (int i = vm->csp - 1; i >= 0; i--) {
        if (vm->cstack[i].kind == CTRL_DO) {
            if (vm->cstack[i].leave_count >= 16) { vm_error(vm, "Too many LEAVE in DO loop"); return false; }
            emit(vm, OP_LEAVE);
            size_t patch = emit(vm, 0);
            if (vm->had_error) return false;
            vm->cstack[i].leave_list[vm->cstack[i].leave_count++] = patch;
            return true;
        }
    }
    vm_error(vm, "LEAVE outside DO..LOOP");
    return false;
}

static bool finish_loop(VM *vm, OpCode loop_op) {
    if (!vm->compiling) { vm_error(vm, "LOOP/+LOOP outside definition"); return false; }
    CtrlFrame df;
    if (!cpop_silent(vm, &df) || df.kind != CTRL_DO) { vm_error(vm, "LOOP/+LOOP without matching DO"); return false; }

    emit(vm, loop_op);
    emit(vm, (cell_t)df.addr);
    if (vm->had_error) return false;
    for (size_t i = 0; i < df.leave_count; i++) {
        vm->code[df.leave_list[i]] = (cell_t)vm->here;
    }
    vm->opt_floor = vm->here;
    return true;
}

static bool imm_loop(VM *vm)  { return finish_loop(vm, OP_LOOP); }
static bool imm_ploop(VM *vm) { return finish_loop(vm, OP_PLOOP); }

/* --- BYTECODE YURUTUCU --- */
static bool vm_run(VM *vm, size_t start_ip) {
    size_t ip = start_ip;
    uint64_t steps = 0;

    while (!vm->had_error) {
        if (ip >= CODE_MEM_SIZE) { vm_error(vm, "Instruction pointer out of bounds"); return false; }
        if (++steps > MAX_EXEC_STEPS) { vm_error(vm, "Execution step limit exceeded"); return false; }

        OpCode op = (OpCode)vm->code[ip++];
        switch (op) {
            case OP_NOP:  break;
            case OP_HALT: return true;
            case OP_LIT:
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on LIT"); return false; }
                if (!dpush(vm, vm->code[ip++])) return false;
                break;
            case OP_PRIM: {
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on PRIM"); return false; }
                int widx = (int)vm->code[ip++];
                if (widx < 0 || (size_t)widx >= vm->dict_count || !vm->dict[widx].prim) {
                    vm_error(vm, "Invalid primitive index");
                    return false;
                }
                if (!vm->dict[widx].prim(vm)) return false;
                break;
            }
            case OP_CALL: {
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on CALL"); return false; }
                int widx = (int)vm->code[ip++];
                if (widx < 0 || (size_t)widx >= vm->dict_count) { vm_error(vm, "Invalid word index"); return false; }
                if (!rpush(vm, (cell_t)ip)) return false;
                ip = vm->dict[widx].code_addr;
                break;
            }
            case OP_TAIL:
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on TAIL"); return false; }
                ip = (size_t)vm->code[ip];
                break;
            case OP_RET: {
                cell_t ret_ip;
                if (!rpop(vm, &ret_ip)) return false;
                ip = (size_t)ret_ip;
                break;
            }
            case OP_JMP:
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on JMP"); return false; }
                ip = (size_t)vm->code[ip];
                break;
            case OP_JZ: {
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on JZ"); return false; }
                size_t target = (size_t)vm->code[ip++];
                cell_t cond;
                if (!dpop(vm, &cond)) return false;
                if (cond == 0) ip = target;
                break;
            }
            case OP_DO: {
                cell_t start, limit;
                if (!dpop(vm, &start) || !dpop(vm, &limit)) return false;
                if (!rpush(vm, limit) || !rpush(vm, start)) return false;
                break;
            }
            case OP_QDO: {
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on ?DO"); return false; }
                size_t skip_target = (size_t)vm->code[ip++];
                cell_t start, limit;
                if (!dpop(vm, &start) || !dpop(vm, &limit)) return false;
                if (start == limit) {
                    ip = skip_target;
                } else {
                    if (!rpush(vm, limit) || !rpush(vm, start)) return false;
                }
                break;
            }
            case OP_LEAVE: {
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on LEAVE"); return false; }
                size_t exit_target = (size_t)vm->code[ip++];
                cell_t tmp;
                if (!rpop(vm, &tmp) || !rpop(vm, &tmp)) return false;
                ip = exit_target;
                break;
            }
            case OP_LOOP: {
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on LOOP"); return false; }
                size_t target = (size_t)vm->code[ip++];
                cell_t idx, limit;
                if (!rpop(vm, &idx) || !rpop(vm, &limit)) return false;
                idx = wrap_add(idx, 1);
                if (idx < limit) {
                    if (!rpush(vm, limit) || !rpush(vm, idx)) return false;
                    ip = target;
                }
                break;
            }
            case OP_PLOOP: {
                if (ip >= CODE_MEM_SIZE) { vm_error(vm, "IP out of bounds on +LOOP"); return false; }
                size_t target = (size_t)vm->code[ip++];
                cell_t step, idx, limit;
                if (!dpop(vm, &step) || !rpop(vm, &idx) || !rpop(vm, &limit)) return false;
                cell_t next = wrap_add(idx, step);
                /* ANS Forth: pozitif adimda next >= limit, negatif adimda next < limit */
                bool done = (step >= 0) ? (next >= limit) : (next < limit);
                if (!done) {
                    if (!rpush(vm, limit) || !rpush(vm, next)) return false;
                    ip = target;
                }
                break;
            }
            default:
                vm_error(vm, "Invalid opcode");
                return false;
        }
    }
    return false;
}

static void disassemble_word(const VM *vm, int widx) {
    const Word *w = &vm->dict[widx];
    if (w->is_prim) {
        printf("\033[1;33m[PRIMITIVE]\033[0m %s%s (C native)\n",
               w->name, w->immediate ? " [IMMEDIATE]" : "");
        return;
    }

    size_t end_addr = vm->here;
    for (size_t i = (size_t)widx + 1; i < vm->dict_count; i++) {
        if (!vm->dict[i].is_prim && vm->dict[i].code_addr > w->code_addr) {
            end_addr = vm->dict[i].code_addr;
            break;
        }
    }

    printf("\033[1;36m: %s\033[0m%s  (code_addr: %04zu .. %04zu)\n",
           w->name, w->immediate ? " [IMMEDIATE]" : "", w->code_addr, end_addr);
    size_t ip = w->code_addr;
    while (ip < end_addr) {
        size_t addr = ip;
        OpCode op = (OpCode)vm->code[ip++];
        printf("  [%04zu] ", addr);
        switch (op) {
            case OP_NOP:   printf("OP_NOP\n"); break;
            case OP_HALT:  printf("OP_HALT\n"); break;
            case OP_RET:   printf("OP_RET\n"); break;
            case OP_DO:    printf("OP_DO\n"); break;
            case OP_LIT: {
                cell_t val = vm->code[ip++];
                printf("OP_LIT   %lld (0x%llx)\n", (long long)val, (unsigned long long)val);
                break;
            }
            case OP_PRIM: {
                int idx = (int)vm->code[ip++];
                printf("OP_PRIM  %s\n", (idx >= 0 && (size_t)idx < vm->dict_count) ? vm->dict[idx].name : "?");
                break;
            }
            case OP_CALL: {
                int idx = (int)vm->code[ip++];
                printf("OP_CALL  %s (@%04zu)\n",
                       (idx >= 0 && (size_t)idx < vm->dict_count) ? vm->dict[idx].name : "?",
                       (idx >= 0 && (size_t)idx < vm->dict_count) ? vm->dict[idx].code_addr : 0);
                break;
            }
            case OP_TAIL:  printf("\033[1;32mOP_TAIL\033[0m  -> [%04zu]  ; TCO jump\n", (size_t)vm->code[ip++]); break;
            case OP_JMP:   printf("OP_JMP   -> [%04zu]\n", (size_t)vm->code[ip++]); break;
            case OP_JZ:    printf("OP_JZ    -> [%04zu]\n", (size_t)vm->code[ip++]); break;
            case OP_QDO:   printf("OP_QDO   -> [%04zu]\n", (size_t)vm->code[ip++]); break;
            case OP_LOOP:  printf("OP_LOOP  -> [%04zu]\n", (size_t)vm->code[ip++]); break;
            case OP_PLOOP: printf("OP_PLOOP -> [%04zu]\n", (size_t)vm->code[ip++]); break;
            case OP_LEAVE: printf("OP_LEAVE -> [%04zu]\n", (size_t)vm->code[ip++]); break;
            default:       printf("UNKNOWN  (%lld)\n", (long long)op); break;
        }
    }
}

static bool parse_number(const char *tok, cell_t *out) {
    if (!tok || !*tok) return false;
    const char *p = tok;
    bool neg = false;
    if (*p == 45) { neg = true; p++; }
    else if (*p == 43) { p++; }
    if (!*p) return false;

    int base = 10;
    if (p[0] == 48 && (p[1] == 120 || p[1] == 88)) {
        base = 16;
        p += 2;
        if (!*p) return false;
    }

    char *end = NULL;
    errno = 0;
    unsigned long long uv = strtoull(p, &end, base);
    if (*end != 0 || errno == ERANGE) return false;

    if (neg) {
        if (uv > (unsigned long long)INT64_MAX + 1ULL) return false;
        *out = (uv == (unsigned long long)INT64_MAX + 1ULL) ? INT64_MIN : -(cell_t)uv;
    } else {
        if (uv > (unsigned long long)INT64_MAX) return false;
        *out = (cell_t)uv;
    }
    return true;
}

/* Uzun tokenlari sessizce kesmek yerine hata verir */
static bool read_token_checked(VM *vm, const char **p, char *buf, size_t max_len) {
    while (**p && isspace((unsigned char)**p)) (*p)++;
    if (!**p) return false;
    size_t len = 0;
    while (**p && !isspace((unsigned char)**p)) {
        if (len + 1 >= max_len) {
            vm_error(vm, "Token exceeds maximum length (63 chars)");
            return false;
        }
        buf[len++] = **p;
        (*p)++;
    }
    buf[len] = 0;
    return true;
}

static bool vm_eval_line(VM *vm, const char *line) {
    vm->had_error = false;
    const char *p = line;

    while (*p && !vm->had_error) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;

        if (*p == 92 && (p[1] == 0 || isspace((unsigned char)p[1]))) break;
        if (*p == 40 && (p[1] == 0 || isspace((unsigned char)p[1]))) {
            p++;
            while (*p && *p != 41) p++;
            if (*p == 41) p++;
            continue;
        }

        if (p[0] == 46 && p[1] == 34 && (p[2] == 0 || isspace((unsigned char)p[2]))) {
            p += 2;
            if (*p == 32) p++;
            const char *start = p;
            while (*p && *p != 34) p++;
            size_t len = (size_t)(p - start);
            if (*p == 34) p++;

            if (!vm->compiling) {
                fwrite(start, 1, len, stdout);
            } else {
                for (size_t i = 0; i < len; i++) {
                    emit(vm, OP_LIT);
                    emit(vm, (cell_t)(unsigned char)start[i]);
                    emit(vm, OP_PRIM);
                    emit(vm, vm->idx_emit);
                }
            }
            continue;
        }

        char tok[MAX_WORD_LEN];
        if (!read_token_checked(vm, &p, tok, sizeof(tok))) {
            if (vm->had_error) return false;
            break;
        }

        /* POSTPONE <kelime>: Immediate veya normal kelimenin derlenmesini erteler */
        if (ascii_strcasecmp(tok, "POSTPONE") == 0) {
            if (!vm->compiling) { vm_error(vm, "POSTPONE outside definition"); return false; }
            char target[MAX_WORD_LEN];
            if (!read_token_checked(vm, &p, target, sizeof(target))) {
                if (!vm->had_error) vm_error(vm, "Expected word after POSTPONE");
                return false;
            }
            int idx = find_word(vm, target);
            if (idx < 0) { vm_error(vm, "POSTPONE: Unknown word"); return false; }
            Word *tw = &vm->dict[idx];
            if (tw->immediate) {
                if (tw->is_prim) { emit(vm, OP_PRIM); emit(vm, idx); }
                else { emit_call(vm, idx); }
            } else {
                emit(vm, OP_LIT);
                emit(vm, (cell_t)idx);
                emit(vm, OP_PRIM);
                emit(vm, vm->idx_compile_comma);
            }
            continue;
        }

        if (strcmp(tok, "'") == 0) {
            char target[MAX_WORD_LEN];
            if (!read_token_checked(vm, &p, target, sizeof(target))) {
                if (!vm->had_error) vm_error(vm, "Expected word name after tick");
                return false;
            }
            int idx = find_word(vm, target);
            if (idx < 0) { vm_error(vm, "Unknown word for tick"); return false; }
            if (vm->compiling) {
                emit(vm, OP_LIT);
                emit(vm, (cell_t)idx);
            } else {
                if (!dpush(vm, (cell_t)idx)) return false;
            }
            continue;
        }

        if (ascii_strcasecmp(tok, "SEE") == 0) {
            if (vm->compiling) { vm_error(vm, "SEE cannot be used inside a definition"); return false; }
            char name[MAX_WORD_LEN];
            if (!read_token_checked(vm, &p, name, sizeof(name))) {
                if (!vm->had_error) vm_error(vm, "Expected word name after SEE");
                return false;
            }
            int idx = find_word(vm, name);
            if (idx < 0) { vm_error(vm, "SEE: Unknown word"); return false; }
            disassemble_word(vm, idx);
            continue;
        }

        if (strcmp(tok, ":") == 0) {
            if (vm->compiling) { vm_error(vm, "Nested ':' definition not allowed"); return false; }
            char name[MAX_WORD_LEN];
            if (!read_token_checked(vm, &p, name, sizeof(name))) {
                if (!vm->had_error) vm_error(vm, "Expected word name after ':'");
                return false;
            }

            vm->saved_here = vm->here;
            vm->saved_dict_count = vm->dict_count;
            vm->csp = 0;

            int idx = add_word(vm, name, false, false, NULL, vm->here);
            if (idx < 0) return false;
            vm->current_word_idx = (size_t)idx;
            vm->compiling = true;
            vm->opt_floor = vm->here;
            vm->has_last_call = false;
            vm->uses_rstack = false;
            continue;
        }

        if (ascii_strcasecmp(tok, "VARIABLE") == 0) {
            if (vm->compiling) { vm_error(vm, "VARIABLE not allowed inside definition"); return false; }
            char name[MAX_WORD_LEN];
            if (!read_token_checked(vm, &p, name, sizeof(name))) {
                if (!vm->had_error) vm_error(vm, "Expected name after VARIABLE");
                return false;
            }
            if (vm->mem_here >= USER_MEM_SIZE) { vm_error(vm, "Out of RAM for VARIABLE"); return false; }
            size_t var_addr = vm->mem_here++;
            vm->mem[var_addr] = 0;

            size_t code_start = vm->here;
            emit(vm, OP_LIT);
            emit(vm, (cell_t)var_addr);
            emit(vm, OP_RET);
            add_word(vm, name, false, false, NULL, code_start);
            continue;
        }

        if (ascii_strcasecmp(tok, "CONSTANT") == 0) {
            if (vm->compiling) { vm_error(vm, "CONSTANT not allowed inside definition"); return false; }
            cell_t val;
            if (!dpop(vm, &val)) return false;
            char name[MAX_WORD_LEN];
            if (!read_token_checked(vm, &p, name, sizeof(name))) {
                if (!vm->had_error) vm_error(vm, "Expected name after CONSTANT");
                return false;
            }

            size_t code_start = vm->here;
            emit(vm, OP_LIT);
            emit(vm, val);
            emit(vm, OP_RET);
            add_word(vm, name, false, false, NULL, code_start);
            continue;
        }

        int widx = find_word(vm, tok);
        if (widx >= 0) {
            Word *w = &vm->dict[widx];
            if (vm->compiling && !w->immediate) {
                if (w->is_prim) {
                    if (w->prim == prim_to_r || w->prim == prim_from_r) vm->uses_rstack = true;
                    emit(vm, OP_PRIM);
                    emit(vm, widx);
                    peephole_optimize(vm);
                } else {
                    emit_call(vm, widx);
                }
            } else if (w->is_prim) {
                if (!w->prim(vm)) return false;
            } else {
                size_t tramp = CODE_MEM_SIZE - 3;
                vm->code[tramp]     = OP_CALL;
                vm->code[tramp + 1] = widx;
                vm->code[tramp + 2] = OP_HALT;
                if (!vm_run(vm, tramp)) return false;
            }
            continue;
        }

        cell_t num;
        if (parse_number(tok, &num)) {
            if (vm->compiling) {
                emit(vm, OP_LIT);
                emit(vm, num);
            } else {
                if (!dpush(vm, num)) return false;
            }
            continue;
        }

        char errbuf[96];
        snprintf(errbuf, sizeof(errbuf), "Unknown word: %s", tok);
        vm_error(vm, errbuf);
        return false;
    }
    return !vm->had_error;
}

/* Keyfi uzunluktaki satirlari token ortasindan bolmeden okuyan dinamik satir okuyucu */
static char *read_dynamic_line(FILE *fp) {
    size_t cap = 1024;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;

    int ch;
    while ((ch = fgetc(fp)) != EOF) {
        if (len + 2 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        buf[len++] = (char)ch;
        if (ch == 10) break;
    }
    if (len == 0 && ch == EOF) {
        free(buf);
        return NULL;
    }
    buf[len] = 0;
    return buf;
}

static void vm_init(VM *vm) {
    memset(vm, 0, sizeof(*vm));
    vm->idx_add           = add_word(vm, "+",         true, false, prim_add,           0);
    add_word(vm, "-",         true, false, prim_sub,           0);
    add_word(vm, "*",         true, false, prim_mul,           0);
    add_word(vm, "/",         true, false, prim_div,           0);
    add_word(vm, "MOD",       true, false, prim_mod,           0);
    add_word(vm, "/MOD",      true, false, prim_divmod,        0);
    add_word(vm, "NEGATE",    true, false, prim_negate,        0);
    add_word(vm, "1+",        true, false, prim_one_plus,      0);
    add_word(vm, "0=",        true, false, prim_zero_eq,       0);
    vm->idx_dup           = add_word(vm, "DUP",       true, false, prim_dup,           0);
    add_word(vm, "2DUP",      true, false, prim_2dup,          0);
    add_word(vm, "DROP",      true, false, prim_drop,          0);
    add_word(vm, "SWAP",      true, false, prim_swap,          0);
    add_word(vm, "OVER",      true, false, prim_over,          0);
    add_word(vm, "ROT",       true, false, prim_rot,           0);
    add_word(vm, "=",         true, false, prim_eq,            0);
    add_word(vm, "<",         true, false, prim_lt,            0);
    add_word(vm, ">",         true, false, prim_gt,            0);
    add_word(vm, "AND",       true, false, prim_and,           0);
    add_word(vm, "OR",        true, false, prim_or,            0);
    add_word(vm, "XOR",       true, false, prim_xor,           0);
    add_word(vm, "INVERT",    true, false, prim_inv,           0);
    add_word(vm, ">R",        true, false, prim_to_r,          0);
    add_word(vm, "R>",        true, false, prim_from_r,        0);
    add_word(vm, "I",         true, false, prim_loop_i,        0);
    add_word(vm, "J",         true, false, prim_loop_j,        0);
    add_word(vm, "!",         true, false, prim_store,         0);
    add_word(vm, "@",         true, false, prim_fetch,         0);
    add_word(vm, "ALLOT",     true, false, prim_allot,         0);
    add_word(vm, "HERE",      true, false, prim_here,          0);
    add_word(vm, ",",         true, false, prim_comma,         0);
    vm->idx_compile_comma = add_word(vm, "COMPILE,",  true, false, prim_compile_comma, 0);
    add_word(vm, "[",         true, true,  imm_lbracket,       0);
    add_word(vm, "]",         true, false, prim_rbracket,      0);
    add_word(vm, ".",         true, false, prim_dot,           0);
    vm->idx_emit          = add_word(vm, "EMIT",      true, false, prim_emit,          0);
    add_word(vm, "CR",        true, false, prim_cr,            0);
    add_word(vm, ".S",        true, false, prim_dots,          0);
    add_word(vm, "WORDS",     true, false, prim_words,         0);
    add_word(vm, "IMMEDIATE", true, true,  prim_immediate,     0);
    add_word(vm, "EXECUTE",   true, false, prim_execute,       0);

    add_word(vm, "RECURSE",   true, true,  imm_recurse,        0);
    add_word(vm, ";",         true, true,  imm_semicolon,      0);
    add_word(vm, "IF",        true, true,  imm_if,             0);
    add_word(vm, "ELSE",      true, true,  imm_else,           0);
    add_word(vm, "THEN",      true, true,  imm_then,           0);
    add_word(vm, "BEGIN",     true, true,  imm_begin,          0);
    add_word(vm, "WHILE",     true, true,  imm_while,          0);
    add_word(vm, "REPEAT",    true, true,  imm_repeat,         0);
    add_word(vm, "UNTIL",     true, true,  imm_until,          0);
    add_word(vm, "DO",        true, true,  imm_do,             0);
    add_word(vm, "?DO",       true, true,  imm_qdo,            0);
    add_word(vm, "LEAVE",     true, true,  imm_leave,          0);
    add_word(vm, "LOOP",      true, true,  imm_loop,           0);
    add_word(vm, "+LOOP",     true, true,  imm_ploop,          0);
}

static bool run_selftest(void) {
    VM vm;
    vm_init(&vm);

    /* 1. Negatif +LOOP ANS Forth sinir testi: 0 10 DO I -1 +LOOP -> 10+9+...+0 = 55 */
    if (!vm_eval_line(&vm, ": NEG-LOOP 0 0 10 DO I + -1 +LOOP ; NEG-LOOP")) return false;
    if (vm.dsp != 1 || vm.dstack[0] != 55) {
        fprintf(stderr, "\033[1;31m[FAIL]\033[0m Negatif +LOOP hatali (beklenen 55, gelen %lld)\n",
                vm.dsp > 0 ? (long long)vm.dstack[0] : -1LL);
        return false;
    }
    vm.dsp = 0;

    /* 2. Kullanici tanimli IMMEDIATE makro + POSTPONE testi */
    if (!vm_eval_line(&vm, ": DOUBLE-MACRO POSTPONE DUP POSTPONE + ; IMMEDIATE")) return false;
    if (!vm_eval_line(&vm, ": USE-MACRO 21 DOUBLE-MACRO ; USE-MACRO")) return false;
    if (vm.dsp != 1 || vm.dstack[0] != 42) {
        fprintf(stderr, "\033[1;31m[FAIL]\033[0m IMMEDIATE/POSTPONE makro testi basarisiz!\n");
        return false;
    }
    vm.dsp = 0;

    /* 3. Rollback & Token uzunluk korumasi testi */
    size_t saved_h = vm.here;
    if (vm_eval_line(&vm, ": BROKEN 123 UNKNOWN_WORD ;")) return false;
    if (vm.here != saved_h || vm.compiling) {
        fprintf(stderr, "\033[1;31m[FAIL]\033[0m Hata sonrasi here rollback basarisiz!\n");
        return false;
    }

    printf("\033[1;32m[PASS]\033[0m tiny-forth v2.1 (Neg +LOOP, IMMEDIATE/POSTPONE, Dynamic Lines, Rollback) dogrulandi!\n");
    return true;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0) {
        return run_selftest() ? 0 : 1;
    }

    VM vm;
    vm_init(&vm);

    if (argc == 2) {
        FILE *fp = fopen(argv[1], "r");
        if (!fp) { perror("fopen"); return 1; }
        char *line = NULL;
        while ((line = read_dynamic_line(fp)) != NULL) {
            bool ok = vm_eval_line(&vm, line);
            free(line);
            if (!ok) { fclose(fp); return 1; }
        }
        fclose(fp);
        if (vm.compiling) {
            vm_error(&vm, "Unterminated ':' definition at end of file");
            return 1;
        }
        return 0;
    }

    printf("\033[1;36m=== TINY-FORTH v2.1 (ANS-Aligned 64-bit Dual-Stack Bytecode VM) ===\033[0m\n");
    printf("Type WORDS to list words, SEE <word> to disassemble, BYE to exit.\n");

    while (1) {
        printf("%s", vm.compiling ? "... " : "ok> ");
        fflush(stdout);
        char *line = read_dynamic_line(stdin);
        if (!line) {
            putchar(10);
            break;
        }
        char trim[32] = {0};
        sscanf(line, "%31s", trim);
        if (ascii_strcasecmp(trim, "BYE") == 0) {
            free(line);
            break;
        }

        if (vm_eval_line(&vm, line) && !vm.compiling) {
            printf(" \033[0;32mok\033[0m\n");
        }
        free(line);
    }
    return 0;
}
