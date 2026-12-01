#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>

#define DATA_STACK_SIZE   256
#define RETURN_STACK_SIZE 256
#define DICT_MAX_WORDS    256
#define CODE_MEM_SIZE     8192
#define USER_MEM_SIZE     4096
#define MAX_WORD_LEN      32

typedef int64_t cell_t;

typedef enum {
    OP_NOP = 0,
    OP_LIT,       /* Sonraki hucredeki sabiti stack ustune it */
    OP_PRIM,      /* Yerlesik C fonksiyonunu cagir */
    OP_CALL,      /* Kullanici tanimli bytecode kelimesini cagir */
    OP_TAIL,      /* Tail-Call Optimization: Return stack kullanmadan hedef adrese sicra */
    OP_RET,       /* Alt programdan don */
    OP_JMP,       /* Kosulsuz sicrama */
    OP_JZ,        /* Stack ustu 0 ise sicra */
    OP_DO,        /* ( limit start -- ) dongu baslat */
    OP_LOOP,      /* Dongu sayacini artir, limit ulasmadiysa sicra */
    OP_HALT       /* Yurutme sonu */
} OpCode;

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
    cell_t dstack[DATA_STACK_SIZE];
    int    dsp;

    cell_t rstack[RETURN_STACK_SIZE];
    int    rsp;

    cell_t code[CODE_MEM_SIZE];
    size_t here;

    cell_t mem[USER_MEM_SIZE];
    size_t mem_here;

    Word   dict[DICT_MAX_WORDS];
    size_t dict_count;

    bool   compiling;
    size_t current_word_idx;
    size_t opt_floor;       /* Sollama/etiket siniri: peephole bu adresin oncesine dokunmaz */
    size_t last_call_pos;   /* TCO analizi icin son uretilen OP_CALL adresi */
    bool   has_last_call;
    bool   had_error;
};

static void vm_error(VM *vm, const char *msg) {
    fprintf(stderr, "\033[1;31m[ERR]\033[0m %s\n", msg);
    vm->had_error = true;
    vm->compiling = false;
    vm->dsp = 0;
    vm->rsp = 0;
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

static void peephole_optimize(VM *vm);

static size_t emit(VM *vm, cell_t val) {
    if (vm->here >= CODE_MEM_SIZE) { vm_error(vm, "Code memory exhausted"); return 0; }
    size_t addr = vm->here;
    vm->code[vm->here++] = val;
    vm->has_last_call = false;
    return addr;
}

static void emit_call(VM *vm, int widx) {
    size_t pos = emit(vm, OP_CALL);
    emit(vm, (cell_t)widx);
    vm->last_call_pos = pos;
    vm->has_last_call = true;
}

static void str_upper(char *dst, const char *src, size_t max_len) {
    size_t i = 0;
    for (; i + 1 < max_len && src[i]; i++) {
        dst[i] = (char)toupper((unsigned char)src[i]);
    }
    dst[i] = '\0';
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

/* --- YERLESIK (PRIMITIVE) KELIMELER --- */
static bool prim_add(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a + b); }
static bool prim_sub(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a - b); }
static bool prim_mul(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a * b); }
static bool prim_div(VM *vm) {
    cell_t b, a;
    if (!dpop(vm, &b) || !dpop(vm, &a)) return false;
    if (b == 0) { vm_error(vm, "Division by zero"); return false; }
    return dpush(vm, a / b);
}
static bool prim_mod(VM *vm) {
    cell_t b, a;
    if (!dpop(vm, &b) || !dpop(vm, &a)) return false;
    if (b == 0) { vm_error(vm, "Modulo by zero"); return false; }
    return dpush(vm, a % b);
}

static bool prim_dup(VM *vm) {
    if (vm->dsp <= 0) { vm_error(vm, "Stack underflow on DUP"); return false; }
    return dpush(vm, vm->dstack[vm->dsp - 1]);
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

static bool prim_eq(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a == b ? -1 : 0); }
static bool prim_lt(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a < b ? -1 : 0); }
static bool prim_gt(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a > b ? -1 : 0); }
static bool prim_and(VM *vm){ cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a & b); }
static bool prim_or(VM *vm) { cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a | b); }
static bool prim_xor(VM *vm){ cell_t b, a; return dpop(vm, &b) && dpop(vm, &a) && dpush(vm, a ^ b); }
static bool prim_inv(VM *vm){ cell_t a; return dpop(vm, &a) && dpush(vm, ~a); }

static bool prim_to_r(VM *vm)   { cell_t a; return dpop(vm, &a) && rpush(vm, a); }
static bool prim_from_r(VM *vm) { cell_t a; return rpop(vm, &a) && dpush(vm, a); }
static bool prim_loop_i(VM *vm) {
    if (vm->rsp < 2) { vm_error(vm, "No active DO..LOOP for I"); return false; }
    return dpush(vm, vm->rstack[vm->rsp - 1]);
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
static bool prim_cr(VM *vm) { (void)vm; putchar('\n'); return true; }
static bool prim_dots(VM *vm) {
    printf("<%d> ", vm->dsp);
    for (int i = 0; i < vm->dsp; i++) printf("%lld ", (long long)vm->dstack[i]);
    return true;
}
static bool prim_words(VM *vm) {
    for (size_t i = 0; i < vm->dict_count; i++) printf("%s ", vm->dict[i].name);
    putchar('\n');
    return true;
}

static void peephole_optimize(VM *vm) {
    if (!vm->compiling) return;
    bool changed = true;
    while (changed) {
        changed = false;
        size_t len = vm->here - vm->opt_floor;

        /* 1. Constant Folding: [OP_LIT a] [OP_LIT b] [OP_PRIM op] -> [OP_LIT (a op b)] */
        if (len >= 6) {
            size_t base = vm->here - 6;
            if (vm->code[base] == OP_LIT && vm->code[base + 2] == OP_LIT && vm->code[base + 4] == OP_PRIM) {
                cell_t a = vm->code[base + 1];
                cell_t b = vm->code[base + 3];
                int widx = (int)vm->code[base + 5];
                PrimFn fn = vm->dict[widx].prim;
                bool folded = true;
                cell_t res = 0;

                if      (fn == prim_add) res = a + b;
                else if (fn == prim_sub) res = a - b;
                else if (fn == prim_mul) res = a * b;
                else if (fn == prim_div && b != 0) res = a / b;
                else if (fn == prim_mod && b != 0) res = a % b;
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

        /* 2. Identity & Strength Reduction: [OP_LIT k] [OP_PRIM op] */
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
                    int dup_idx = find_word(vm, "DUP");
                    int add_idx = find_word(vm, "+");
                    if (dup_idx >= 0 && add_idx >= 0) {
                        vm->code[base]     = OP_PRIM;
                        vm->code[base + 1] = dup_idx;
                        vm->code[base + 2] = OP_PRIM;
                        vm->code[base + 3] = add_idx;
                        changed = true;
                        continue;
                    }
                }
            }

            /* 3. Redundant Stack Ops: [DUP DROP] veya [SWAP SWAP] -> NOP */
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

/* --- IMMEDIATE DERLEYICI KELIMELERI (RECURSE + TCO DAHIL) --- */
static bool imm_recurse(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "RECURSE outside definition"); return false; }
    emit_call(vm, (int)vm->current_word_idx);
    return true;
}

static bool imm_semicolon(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "';' outside definition"); return false; }

    /* Tail-Call Optimization (TCO): Son komut OP_CALL ise Return Stack itmeden OP_TAIL yap */
    if (vm->has_last_call && vm->last_call_pos + 2 == vm->here &&
        vm->code[vm->last_call_pos] == OP_CALL) {
        int target_widx = (int)vm->code[vm->last_call_pos + 1];
        vm->code[vm->last_call_pos] = OP_TAIL;
        vm->code[vm->last_call_pos + 1] = (cell_t)vm->dict[target_widx].code_addr;
    }
    emit(vm, OP_RET);

    vm->compiling = false;
    vm->has_last_call = false;
    return true;
}

static bool imm_if(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "IF outside definition"); return false; }
    emit(vm, OP_JZ);
    size_t patch_addr = emit(vm, 0);
    vm->opt_floor = vm->here;
    return dpush(vm, (cell_t)patch_addr);
}
static bool imm_else(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "ELSE outside definition"); return false; }
    cell_t if_patch;
    if (!dpop(vm, &if_patch)) return false;
    emit(vm, OP_JMP);
    size_t else_patch = emit(vm, 0);
    vm->code[if_patch] = (cell_t)vm->here;
    vm->opt_floor = vm->here;
    return dpush(vm, (cell_t)else_patch);
}
static bool imm_then(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "THEN outside definition"); return false; }
    cell_t patch_addr;
    if (!dpop(vm, &patch_addr)) return false;
    vm->code[patch_addr] = (cell_t)vm->here;
    vm->opt_floor = vm->here;
    return true;
}
static bool imm_begin(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "BEGIN outside definition"); return false; }
    vm->opt_floor = vm->here;
    return dpush(vm, (cell_t)vm->here);
}
static bool imm_until(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "UNTIL outside definition"); return false; }
    cell_t target;
    if (!dpop(vm, &target)) return false;
    emit(vm, OP_JZ);
    emit(vm, target);
    return true;
}
static bool imm_do(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "DO outside definition"); return false; }
    emit(vm, OP_DO);
    vm->opt_floor = vm->here;
    return dpush(vm, (cell_t)vm->here);
}
static bool imm_loop(VM *vm) {
    if (!vm->compiling) { vm_error(vm, "LOOP outside definition"); return false; }
    cell_t target;
    if (!dpop(vm, &target)) return false;
    emit(vm, OP_LOOP);
    emit(vm, target);
    return true;
}

/* --- BYTECODE YURUTUCU (VM LOOP) --- */
static bool vm_run(VM *vm, size_t start_ip) {
    size_t ip = start_ip;
    while (!vm->had_error) {
        OpCode op = (OpCode)vm->code[ip++];
        switch (op) {
            case OP_NOP:  break;
            case OP_HALT: return true;
            case OP_LIT:
                if (!dpush(vm, vm->code[ip++])) return false;
                break;
            case OP_PRIM: {
                int widx = (int)vm->code[ip++];
                if (!vm->dict[widx].prim(vm)) return false;
                break;
            }
            case OP_CALL: {
                int widx = (int)vm->code[ip++];
                if (!rpush(vm, (cell_t)ip)) return false;
                ip = vm->dict[widx].code_addr;
                break;
            }
            case OP_TAIL: {
                /* Return stack itmeden mevcut cagrinin donus adresini koruyarak sicra */
                ip = (size_t)vm->code[ip];
                break;
            }
            case OP_RET: {
                cell_t ret_ip;
                if (!rpop(vm, &ret_ip)) return false;
                ip = (size_t)ret_ip;
                break;
            }
            case OP_JMP:
                ip = (size_t)vm->code[ip];
                break;
            case OP_JZ: {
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
            case OP_LOOP: {
                size_t target = (size_t)vm->code[ip++];
                cell_t idx, limit;
                if (!rpop(vm, &idx) || !rpop(vm, &limit)) return false;
                idx++;
                if (idx < limit) {
                    if (!rpush(vm, limit) || !rpush(vm, idx)) return false;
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

    /* Kelimenin bitis adresini bul: sonraki kullanici kelimesinin baslangici veya vm->here */
    size_t end_addr = vm->here;
    for (size_t i = (size_t)widx + 1; i < vm->dict_count; i++) {
        if (!vm->dict[i].is_prim && vm->dict[i].code_addr > w->code_addr) {
            end_addr = vm->dict[i].code_addr;
            break;
        }
    }

    printf("\033[1;36m: %s\033[0m  (code_addr: %04zu .. %04zu)\n", w->name, w->code_addr, end_addr);
    size_t ip = w->code_addr;
    while (ip < end_addr) {
        size_t addr = ip;
        OpCode op = (OpCode)vm->code[ip++];
        printf("  [%04zu] ", addr);
        switch (op) {
            case OP_NOP:  printf("OP_NOP\n"); break;
            case OP_HALT: printf("OP_HALT\n"); break;
            case OP_RET:  printf("OP_RET\n"); break;
            case OP_DO:   printf("OP_DO\n"); break;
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
            case OP_TAIL: {
                size_t target = (size_t)vm->code[ip++];
                const char *tname = "?";
                for (size_t i = 0; i < vm->dict_count; i++) {
                    if (!vm->dict[i].is_prim && vm->dict[i].code_addr == target) {
                        tname = vm->dict[i].name;
                        break;
                    }
                }
                printf("\033[1;32mOP_TAIL\033[0m  -> [%04zu] (%s)  ; TCO jump\n", target, tname);
                break;
            }
            case OP_JMP: {
                size_t target = (size_t)vm->code[ip++];
                printf("OP_JMP   -> [%04zu]\n", target);
                break;
            }
            case OP_JZ: {
                size_t target = (size_t)vm->code[ip++];
                printf("OP_JZ    -> [%04zu]\n", target);
                break;
            }
            case OP_LOOP: {
                size_t target = (size_t)vm->code[ip++];
                printf("OP_LOOP  -> [%04zu]\n", target);
                break;
            }
            default:
                printf("UNKNOWN  (%lld)\n", (long long)op);
                break;
        }
    }
}

static bool parse_number(const char *tok, cell_t *out) {
    if (!tok || !*tok) return false;
    char *end = NULL;
    int base = 10;
    if (tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
        base = 16;
        tok += 2;
        if (!*tok) return false;
    }
    long long v = strtoll(tok, &end, base);
    if (*end != '\0') return false;
    *out = (cell_t)v;
    return true;
}

static bool vm_eval_line(VM *vm, const char *line) {
    vm->had_error = false;
    const char *p = line;

    while (*p && !vm->had_error) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;

        if (*p == '\\' && (p[1] == ' ' || isspace((unsigned char)p[1]))) break;
        if (*p == '(' && (p[1] == ' ' || isspace((unsigned char)p[1]))) {
            p++;
            while (*p && *p != ')') p++;
            if (*p == ')') p++;
            continue;
        }

        if (p[0] == '.' && p[1] == '"' && (p[2] == ' ' || isspace((unsigned char)p[2]))) {
            p += 2;
            if (*p == ' ') p++;
            const char *start = p;
            while (*p && *p != '"') p++;
            size_t len = (size_t)(p - start);
            if (*p == '"') p++;

            if (!vm->compiling) {
                fwrite(start, 1, len, stdout);
            } else {
                for (size_t i = 0; i < len; i++) {
                    emit(vm, OP_LIT);
                    emit(vm, (cell_t)(unsigned char)start[i]);
                    int emit_idx = find_word(vm, "EMIT");
                    emit(vm, OP_PRIM);
                    emit(vm, emit_idx);
                }
            }
            continue;
        }

        char tok[MAX_WORD_LEN];
        size_t tlen = 0;
        while (*p && !isspace((unsigned char)*p)) {
            if (tlen + 1 < sizeof(tok)) tok[tlen++] = *p;
            p++;
        }
        tok[tlen] = '\0';

        /* Bytecode Disassembler: SEE <kelime> */
        if (strcasecmp(tok, "SEE") == 0) {
            while (*p && isspace((unsigned char)*p)) p++;
            char name[MAX_WORD_LEN];
            size_t nlen = 0;
            while (*p && !isspace((unsigned char)*p)) {
                if (nlen + 1 < sizeof(name)) name[nlen++] = *p;
                p++;
            }
            name[nlen] = '\0';
            if (nlen == 0) { vm_error(vm, "Expected word name after SEE"); return false; }
            int idx = find_word(vm, name);
            if (idx < 0) {
                fprintf(stderr, "\033[1;31m[ERR]\033[0m SEE: Unknown word '%s'\n", name);
                vm->had_error = true;
                return false;
            }
            disassemble_word(vm, idx);
            continue;
        }

        if (strcmp(tok, ":") == 0) {
            while (*p && isspace((unsigned char)*p)) p++;
            char name[MAX_WORD_LEN];
            size_t nlen = 0;
            while (*p && !isspace((unsigned char)*p)) {
                if (nlen + 1 < sizeof(name)) name[nlen++] = *p;
                p++;
            }
            name[nlen] = '\0';
            if (nlen == 0) { vm_error(vm, "Expected word name after ':'"); return false; }
            int idx = add_word(vm, name, false, false, NULL, vm->here);
            if (idx < 0) return false;
            vm->current_word_idx = (size_t)idx;
            vm->compiling = true;
            vm->opt_floor = vm->here;
            vm->has_last_call = false;
            continue;
        }

        if (strcasecmp(tok, "VARIABLE") == 0) {
            while (*p && isspace((unsigned char)*p)) p++;
            char name[MAX_WORD_LEN];
            size_t nlen = 0;
            while (*p && !isspace((unsigned char)*p)) {
                if (nlen + 1 < sizeof(name)) name[nlen++] = *p;
                p++;
            }
            name[nlen] = '\0';
            if (nlen == 0) { vm_error(vm, "Expected name after VARIABLE"); return false; }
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

        int widx = find_word(vm, tok);
        if (widx >= 0) {
            Word *w = &vm->dict[widx];
            if (vm->compiling && !w->immediate) {
                if (w->is_prim) {
                    emit(vm, OP_PRIM);
                    emit(vm, widx);
                    peephole_optimize(vm);
                } else {
                    emit_call(vm, widx);
                }
            } else if (w->is_prim) {
                if (!w->prim(vm)) return false;
            } else {
                size_t saved_here = vm->here;
                emit(vm, OP_CALL);
                emit(vm, widx);
                emit(vm, OP_HALT);
                bool ok = vm_run(vm, saved_here);
                vm->here = saved_here;
                if (!ok) return false;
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

        fprintf(stderr, "\033[1;31m[ERR]\033[0m Unknown word: %s\n", tok);
        vm->had_error = true;
        vm->compiling = false;
        return false;
    }
    return !vm->had_error;
}

static void vm_init(VM *vm) {
    memset(vm, 0, sizeof(*vm));
    add_word(vm, "+",       true, false, prim_add,    0);
    add_word(vm, "-",       true, false, prim_sub,    0);
    add_word(vm, "*",       true, false, prim_mul,    0);
    add_word(vm, "/",       true, false, prim_div,    0);
    add_word(vm, "MOD",     true, false, prim_mod,    0);
    add_word(vm, "DUP",     true, false, prim_dup,    0);
    add_word(vm, "DROP",    true, false, prim_drop,   0);
    add_word(vm, "SWAP",    true, false, prim_swap,   0);
    add_word(vm, "OVER",    true, false, prim_over,   0);
    add_word(vm, "ROT",     true, false, prim_rot,    0);
    add_word(vm, "=",       true, false, prim_eq,     0);
    add_word(vm, "<",       true, false, prim_lt,     0);
    add_word(vm, ">",       true, false, prim_gt,     0);
    add_word(vm, "AND",     true, false, prim_and,    0);
    add_word(vm, "OR",      true, false, prim_or,     0);
    add_word(vm, "XOR",     true, false, prim_xor,    0);
    add_word(vm, "INVERT",  true, false, prim_inv,    0);
    add_word(vm, ">R",      true, false, prim_to_r,   0);
    add_word(vm, "R>",      true, false, prim_from_r, 0);
    add_word(vm, "I",       true, false, prim_loop_i, 0);
    add_word(vm, "!",       true, false, prim_store,  0);
    add_word(vm, "@",       true, false, prim_fetch,  0);
    add_word(vm, "ALLOT",   true, false, prim_allot,  0);
    add_word(vm, ".",       true, false, prim_dot,    0);
    add_word(vm, "EMIT",    true, false, prim_emit,   0);
    add_word(vm, "CR",      true, false, prim_cr,     0);
    add_word(vm, ".S",      true, false, prim_dots,   0);
    add_word(vm, "WORDS",   true, false, prim_words,  0);

    add_word(vm, "RECURSE", true, true,  imm_recurse,   0);
    add_word(vm, ";",       true, true,  imm_semicolon, 0);
    add_word(vm, "IF",      true, true,  imm_if,        0);
    add_word(vm, "ELSE",    true, true,  imm_else,      0);
    add_word(vm, "THEN",    true, true,  imm_then,      0);
    add_word(vm, "BEGIN",   true, true,  imm_begin,     0);
    add_word(vm, "UNTIL",   true, true,  imm_until,     0);
    add_word(vm, "DO",      true, true,  imm_do,        0);
    add_word(vm, "LOOP",    true, true,  imm_loop,      0);
}

static bool run_selftest(void) {
    VM vm;
    vm_init(&vm);

    const char *tests[] = {
        ": SQUARE DUP * ;",
        ": FACTORIAL 1 SWAP 1 + 1 DO I * LOOP ;",
        ": FIB 0 1 ROT 0 DO OVER + SWAP LOOP DROP ;",
        "VARIABLE ACC 42 ACC !",
        /* 50.000 derinlikli Tail-Call Recursion testi (Return Stack boyutu 256 olmasina ragmen tasmaz) */
        ": TAIL-SUM ( acc n -- total ) DUP 0 = IF DROP ELSE SWAP OVER + SWAP 1 - RECURSE THEN ;",
        "0 50000 TAIL-SUM",
        "7 SQUARE 6 FACTORIAL + 10 FIB + ACC @ +"
    };
    for (size_t i = 0; i < 7; i++) {
        if (!vm_eval_line(&vm, tests[i])) return false;
    }

    /* Stack[0] = 1250025000 (1..50000 toplami), Stack[1] = 866 */
    if (vm.dsp != 2 || vm.dstack[0] != 1250025000LL || vm.dstack[1] != 866) {
        fprintf(stderr, "\033[1;31m[FAIL]\033[0m VM TCO/RECURSE test hatasi (dsp=%d)\n", vm.dsp);
        return false;
    }
    printf("\033[1;32m[PASS]\033[0m tiny-forth RECURSE + Tail-Call Optimization (50,000 depth @ 256-slot RStack) dogrulandi!\n");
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
        char line[1024];
        while (fgets(line, sizeof(line), fp)) {
            if (!vm_eval_line(&vm, line)) { fclose(fp); return 1; }
        }
        fclose(fp);
        return 0;
    }

    printf("\033[1;36m=== TINY-FORTH v1.1 (64-bit Dual-Stack Bytecode VM + TCO) ===\033[0m\n");
    printf("Type WORDS to list primitives, BYE or Ctrl+D to exit.\n");

    char line[1024];
    while (1) {
        printf("%s", vm.compiling ? "... " : "ok> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) {
            putchar('\n');
            break;
        }
        char trim[32] = {0};
        sscanf(line, "%31s", trim);
        if (strcasecmp(trim, "BYE") == 0) break;

        if (vm_eval_line(&vm, line) && !vm.compiling) {
            printf(" \033[0;32mok\033[0m\n");
        }
    }
    return 0;
}
