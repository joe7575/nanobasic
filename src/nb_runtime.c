/*

Copyright 2024-2025 Joachim Stolberg

Permission is hereby granted, free of charge, to any person obtaining a copy of this software
and associated documentation files (the “Software”), to deal in the Software without restriction,
including without limitation the rights to use, copy, modify, merge, publish, distribute,
sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or
substantial portions of the Software.

THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

*/

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <assert.h>
#include <time.h>
#include "nb.h"
#include "nb_int.h"

// Aggressive optimizations for nb_run_c
#pragma GCC push_options
#pragma GCC optimize ("O3")
#pragma GCC optimize ("unroll-loops")
#pragma GCC optimize ("inline-functions")
#pragma GCC optimize ("omit-frame-pointer")

#define NB_XFUNC_BASE 0x100

#define STRBUF1  0x7FF1 // temporary string buffers
#define STRBUF2  0x7FF2

#define PUSH(x) vm->stack[(uint16_t)(vm->sp++) % cfg_STACK_SIZE] = (x)
#define POP()   vm->stack[(uint16_t)(--vm->sp) % cfg_STACK_SIZE]
#define TOP()   vm->stack[(uint16_t)(vm->sp - 1) % cfg_STACK_SIZE]
#define PEEK(x) vm->stack[(uint16_t)(vm->sp + (x)) % cfg_STACK_SIZE]

// GOSUB frame (one stack word): return address, caller's gp and loop_base
#define GOSUB_FRAME(ret) ((int32_t)((uint16_t)(ret) | ((uint32_t)(vm->gp & 0xFF) << 16) | \
                                    ((uint32_t)vm->loop_base << 24)))

#define PPUSH(x) vm->paramstack[(uint8_t)(vm->psp++) % cfg_STACK_SIZE] = x
#define PPOP()   vm->paramstack[(uint8_t)(--vm->psp) % cfg_STACK_SIZE]

/***************************************************************************************************
**    static function-prototypes
***************************************************************************************************/
static char *get_string(t_VM *vm, uint16_t addr);
#ifdef cfg_STRING_SUPPORT
static char *alloc_temp_string(t_VM *vm, uint16_t *p_addr);
static uint16_t realloc_string(t_VM *vm);
#endif

/***************************************************************************************************
**    global functions
***************************************************************************************************/
void nb_reset(void *pv_vm) {
    t_VM *vm = pv_vm;
    vm->pc = 1;
    vm->sp = 0;
    vm->psp = 0;
    vm->gp = 0;
    vm->loop_base = 0;
    vm->nested_loop_idx = 0;
    vm->trace_on = false;
    memset(vm->variables, 0, sizeof(vm->variables));
    memset(vm->stack, 0, sizeof(vm->stack));
    memset(vm->paramstack, 0, sizeof(vm->paramstack));
    memset(vm->heap, 0, sizeof(vm->heap));
    nb_mem_init(vm);
}

/*
** Debug Interface
*/
int32_t nb_get_number(void *pv_vm, uint8_t var) {
    t_VM *vm = pv_vm;
    if(var >= cfg_NUM_VARS) {
        return 0;
    }
    return vm->variables[var];
}

#ifdef cfg_STRING_SUPPORT
char *nb_get_string(void *pv_vm, uint8_t var) {
    t_VM *vm = pv_vm;
    if(var >= cfg_NUM_VARS) {
        return 0;
    }
    return get_string(vm, vm->variables[var]);
}
#endif

int32_t nb_get_arr_elem(void *pv_vm, uint8_t var, uint16_t idx) {
    t_VM *vm = pv_vm;
    if(var >= cfg_NUM_VARS) {
        return 0;
    }
    uint16_t addr = vm->variables[var];
    return ACS32(vm->heap[(addr & 0x7FFF) + idx * sizeof(uint32_t)]);
}

/*
** External function interface
*/
int32_t nb_pop_num(void *pv_vm) {
    t_VM *vm = pv_vm;
    if(vm->psp == 0) {
        return 0;
    }
    return PPOP();
}

// @param idx = stack position (1..n) 1 = top of stack
int32_t nb_peek_num(void *pv_vm, uint8_t idx) {
    t_VM *vm = pv_vm;
    if(vm->psp < idx) {
        return -1;
    }
    return vm->paramstack[(vm->psp - idx) % cfg_STACK_SIZE];
}

void nb_push_num(void *pv_vm, int32_t value) {
    t_VM *vm = pv_vm;
    if(vm->psp < cfg_STACK_SIZE) {
        PPUSH(value);
    }
}

#ifdef cfg_STRING_SUPPORT
char *nb_pop_str(void *pv_vm, char *str, uint8_t len) {
    t_VM *vm = pv_vm;
    if(vm->psp == 0) {
        return NULL;
    }
    uint16_t addr = PPOP();
    strncpy(str, get_string(vm, addr), len);
    return str;
}

void nb_push_str(void *pv_vm, char *str) {
    t_VM *vm = pv_vm;
    uint16_t addr;
    char *ptr;
    if(vm->psp < cfg_STACK_SIZE) {
        ptr = alloc_temp_string(vm, &addr);
        strncpy(ptr, str, sizeof(vm->strbuf1));
        PPUSH(addr);
    }
}
#endif

uint16_t nb_pop_arr_ref(void *pv_vm) {
    t_VM *vm = pv_vm;
    if(vm->psp == 0) {
        return 0;
    }
    return (uint16_t)PPOP();
}

uint16_t nb_read_arr(void *pv_vm, uint16_t addr, uint8_t *arr, uint16_t bytes) {
    t_VM *vm = pv_vm;
    if(addr < 0x8000) {
    	// Const string reference (code segment)
        addr = MIN(addr, vm->code_size);
        uint16_t size = MIN(strlen((char*)&vm->code[addr]) + 1, bytes);
        memcpy(arr, &vm->code[addr], size);
        return size;
    }
    uint16_t size = nb_mem_get_blocksize(vm, addr);
    if(size == 0) {
        memset(arr, 0, bytes);
        return 0;
    }
    size = MIN(size, bytes);
    memcpy(arr, &vm->heap[addr & 0x7FFF], size);
    return size;
}

uint16_t nb_write_arr(void *pv_vm, uint16_t addr, uint8_t *arr, uint16_t bytes) {
    t_VM *vm = pv_vm;
    if(addr < 0x8000) {
        return 0;
    }
    uint16_t size = nb_mem_get_blocksize(vm, addr);
    if(size == 0) {
        return 0;
    }
    size = MIN(size, bytes);
    memcpy(&vm->heap[addr & 0x7FFF], arr, size);
    return size;
}

uint8_t nb_stack_depth(void *pv_vm) {
    t_VM *vm = pv_vm;
    return vm->psp;
}

void nb_set_pc(void * pv_vm, uint16_t addr) {
    t_VM *vm = pv_vm;
    PUSH(GOSUB_FRAME(vm->pc));
    vm->gp = vm->sp;
    vm->loop_base = vm->nested_loop_idx;
    vm->pc = addr;
}

/*
** Run the programm
*/
uint16_t nb_run(void *pv_vm, uint16_t *p_cycles) {
    int32_t tmp1, tmp2;
    uint16_t idx;
    uint16_t addr, size;
    uint16_t offs1;
#ifdef cfg_DATA_ACCESS
    uint16_t offs2, size1, size2;
#endif
    uint8_t  var, val;
#ifdef cfg_STRING_SUPPORT
    char *ptr, *str1, *str2;
#endif
    t_VM *vm = pv_vm;
    
    // Cache critical variables in registers to avoid RAM access overhead
    register uint16_t pc = vm->pc;
    register uint16_t sp = vm->sp;
    register uint16_t cycles = *p_cycles;
    register uint8_t *code = vm->code;
    register int32_t *stack = vm->stack;
    
    // Local macros using register-cached variables
    #undef PUSH
    #undef POP
    #undef TOP
    #undef PEEK
    #define PUSH(x) stack[(uint16_t)(sp++) % cfg_STACK_SIZE] = (x)
    #define POP()   stack[(uint16_t)(--sp) % cfg_STACK_SIZE]
    #define TOP()   stack[(uint16_t)(sp - 1) % cfg_STACK_SIZE]
    #define PEEK(x) stack[(uint16_t)(sp + (x)) % cfg_STACK_SIZE]
    #define RETURN_VM(ret) do { vm->pc = pc; vm->sp = sp; *p_cycles = cycles; return (ret); } while(0)

    while(cycles-- > 1)
    {
        if(vm->trace_on) {
#ifdef cfg_TRACE_SUPPORT        
            uint16_t lineno = vm->trace[pc];
            if(lineno > 0) {
                nb_print("[%u] ", lineno);
            }
#else
            nb_print("[%04X] ", pc);
#endif
        }

        switch (code[pc])
        {
        case k_END:
            RETURN_VM(NB_END);
        case k_PRINT_STR_N1:
            tmp1 = POP();
            nb_print("%s", get_string(vm, tmp1));
            pc += 1;
            break;
        case k_PRINT_VAL_N1:
            nb_print("%d ", POP());
            pc += 1;
            break;
        case k_PRINT_NEWL_N1:
            nb_print("\n");
            pc += 1;
            break;
        case k_PRINT_TAB_N1:
            nb_print("\t");
            pc += 1;
            break;
        case k_PRINT_SPACE_N1:
            nb_print(" ");
            pc += 1;
            break;
        case k_PRINT_BLANKS_N1:
            val = POP();
            for(uint8_t i = 0; i < val; i++) {
                nb_print(" ");
            }
            pc += 1;
            break;
        case k_PUSH_STR_Nx:
            tmp1 = code[pc + 1]; // string length
            PUSH(pc + 2);  // push string address
            pc += tmp1 + 2;
            break;
        case k_PUSH_NUM_N5:
            PUSH(ACS32(code[pc + 1]));
            pc += 5;
            break;
        case k_PUSH_NUM_N2:
            PUSH(code[pc + 1]);
            pc += 2;
            break;
        case k_PUSH_VAR_N2:
            var = code[pc + 1];
            PUSH(vm->variables[var]);
            pc += 2;
            break;
        case k_POP_VAR_N2:
            var = code[pc + 1];
            vm->variables[var] = POP();
            pc += 2;
            break;
#ifdef cfg_STRING_SUPPORT
        case k_POP_STR_N2:
            var  = code[pc + 1];
            vm->sp = sp;   // sync: realloc_string accesses vm->sp
            vm->pc = pc;   // sync: realloc_string accesses vm->pc
            addr = realloc_string(vm);
            sp = vm->sp;   // read back: realloc_string decrements vm->sp
            vm->variables[var] = addr;
            pc += 2;
            break;
#endif
        case k_DIM_ARR_N2:
            var = code[pc + 1];
#ifdef cfg_STRING_SUPPORT
            if(vm->variables[var] > 0x7FFF) {
                nb_mem_free(vm, vm->variables[var]);
            }
#else
            if(vm->variables[var] > 0) {
                nb_print("Error: Array already dimensioned\n");
                RETURN_VM(NB_ERROR);
            }
#endif
            size = POP();
            addr = nb_mem_alloc(vm, (size + 1) * sizeof(uint32_t));
            if(addr == 0) {
                nb_print("Error: Out of memory\n");
                RETURN_VM(NB_ERROR);
            }
            memset(&vm->heap[addr & 0x7FFF], 0, (size + 1) * sizeof(uint32_t));
            vm->variables[var] = addr;
            pc += 2;
            break;
        case k_BREAK_INSTR_N3:
            tmp1 = ACS16(code[pc + 1]);
            PPUSH(tmp1);
            pc += 3; 
            RETURN_VM(NB_BREAK);
        case k_TRON_N1:
            vm->trace_on = true;
            pc += 1;
            break;
        case k_TROFF_N1:
            vm->trace_on = false;
            pc += 1;
            break;
        case k_ADD_N1:
            tmp2 = POP();
            TOP() = TOP() + tmp2;
            pc += 1;
            break;
        case k_SUB_N1:
            tmp2 = POP();
            TOP() = TOP() - tmp2;
            pc += 1;
            break;
        case k_MUL_N1:
            tmp2 = POP();
            TOP() = TOP() * tmp2;
            pc += 1;
            break;
        case k_DIV_N1:
            tmp2 = POP();
            if(tmp2 == 0) {
                nb_print("Error: Division by zero\n");
                TOP() = 0;
            } else {
                TOP() = TOP() / tmp2;
            }
            pc += 1;
            break;
        case k_MOD_N1:
            tmp2 = POP();
            if(tmp2 == 0) {
                TOP() = 0;
            } else {
                TOP() = TOP() % tmp2;
            }
            pc += 1;
            break;
        case k_AND_N1:
            tmp2 = POP();
            TOP() = TOP() && tmp2;
            pc += 1;
            break;
        case k_OR_N1:
            tmp2 = POP();
            TOP() = TOP() || tmp2;
            pc += 1;
            break;
        case k_NOT_N1:
            TOP() = !TOP();
            pc += 1;
            break;
        case k_NEG_N1:
            TOP() = -TOP();
            pc += 1;
            break;
        case k_BAND_N1:
            tmp2 = POP();
            TOP() = TOP() & tmp2;
            pc += 1;
            break;
        case k_BOR_N1:
            tmp2 = POP();
            TOP() = TOP() | tmp2;
            pc += 1;
            break;
        case k_BXOR_N1:
            tmp2 = POP();
            TOP() = TOP() ^ tmp2;
            pc += 1;
            break;
        case k_EQUAL_N1:
            tmp2 = POP();
            TOP() = TOP() == tmp2;
            pc += 1;
            break;
        case k_NOT_EQUAL_N1:
            tmp2 = POP();
            TOP() = TOP() != tmp2;
            pc += 1;
            break;
        case k_LESS_N1:
            tmp2 = POP();
            TOP() = TOP() < tmp2;
            pc += 1;
            break;
        case k_LESS_EQU_N1:
            tmp2 = POP();
            TOP() = TOP() <= tmp2;
            pc += 1;
            break;
        case k_GREATER_N1:
            tmp2 = POP();
            TOP() = TOP() > tmp2;
            pc += 1;
            break;
        case k_GREATER_EQU_N1:
            tmp2 = POP();
            TOP() = TOP() >= tmp2;
            pc += 1;
            break;
        case k_GOTO_N3:
            pc = ACS16(code[pc + 1]);
            break;
        case k_GOSUB_N3:
            if(sp < cfg_STACK_SIZE) {
                PUSH(GOSUB_FRAME(pc + 3));
                vm->gp = sp;
                vm->loop_base = vm->nested_loop_idx;
                pc = ACS16(code[pc + 1]);
            } else {
                nb_print("Error: Call stack overflow\n");
                RETURN_VM(NB_ERROR);
            }
            break;
        case k_RETURN_N1:
        case k_RETI_N1:
            val = code[pc];
            // Drop the values of FOR loops left by RETURN or GOTO in the subroutine
            sp = vm->gp;
            vm->nested_loop_idx = vm->loop_base;
            tmp1 = POP();
            pc = (uint16_t)tmp1;
            vm->gp = ((uint32_t)tmp1 >> 16) & 0xFF;
            vm->loop_base = ((uint32_t)tmp1 >> 24) & 0xFF;
            if(val == k_RETI_N1) {
                RETURN_VM(NB_RETI);
            }
            break;
        case k_FOR_N4:
            // Stack: [end, step]. Like MS-BASIC, an empty range skips the loop.
            var = code[pc + 3];
            tmp2 = POP();  // step
            tmp1 = POP();  // end
            // A loop with the same variable left by GOTO is still open: drop it and its inner loops
            for(idx = vm->nested_loop_idx; idx > vm->loop_base; idx--) {
                if(vm->for_var[idx - 1] == var) {
                    sp = vm->for_sp[idx - 1];
                    vm->nested_loop_idx = (uint8_t)(idx - 1);
                    break;
                }
            }
            if((tmp2 > 0 && (int32_t)vm->variables[var] > tmp1) ||
               (tmp2 < 0 && (int32_t)vm->variables[var] < tmp1)) {
                pc = ACS16(code[pc + 1]);
                break;
            }
            if(vm->nested_loop_idx >= cfg_MAX_FOR_LOOPS) {
                nb_print("Error: too many nested 'for' loops");
                RETURN_VM(NB_ERROR);
            }
            vm->for_var[vm->nested_loop_idx] = var;
            vm->for_sp[vm->nested_loop_idx] = sp;
            vm->nested_loop_idx++;
            PUSH(tmp1);
            PUSH(tmp2);
            pc += 4;
            break;
        case k_NEXT_N4:
            // ID = ID + stack[-1]
            // IF ID <= stack[-2] GOTO start
            tmp1 = ACS16(code[pc + 1]);
            var = code[pc + 3];
            // Inner loops left by GOTO lie above this loop's values: drop them
            for(idx = vm->nested_loop_idx; idx > vm->loop_base; idx--) {
                if(vm->for_var[idx - 1] == var) {
                    if(idx != vm->nested_loop_idx) {
                        sp = vm->for_sp[idx - 1] + 2;
                        vm->nested_loop_idx = (uint8_t)idx;
                    }
                    break;
                }
            }
            tmp2 = TOP(); // step value
            vm->variables[var] = vm->variables[var] + tmp2;
            // Signed compare: negative loop values must not be treated as large unsigned numbers
            if(tmp2 < 0) {
                if((int32_t)vm->variables[var] >= PEEK(-2)) {
                    pc = tmp1;
                    break;
                }
            } else {
                if((int32_t)vm->variables[var] <= PEEK(-2)) {
                    pc = tmp1;
                    break;
                }
            }
            pc += 4;
            (void)POP();  // remove step value
            (void)POP();  // remove loop end value
            vm->nested_loop_idx--;
            break;
        case k_IF_N3:
            if(POP() == 0) {
              pc = ACS16(code[pc + 1]);
            } else {
              pc += 3;
            }
            break;
        case k_READ_NUM_N1:
            if(vm->data_start_addr + vm->data_read_offs + 4 > vm->code_size) {
                nb_print("Error: Out of data\n");
                RETURN_VM(NB_ERROR);
            }
            tmp1 = ACS32(code[vm->data_start_addr + vm->data_read_offs]);
            if(tmp1 & k_DATA_STR_TAG) {
                nb_print("Error: Data type mismatch\n");
                RETURN_VM(NB_ERROR);
            }
            PUSH(tmp1);
            vm->data_read_offs += 4;
            pc += 1;
            break;
        case k_READ_STR_N1:
            if(vm->data_start_addr + vm->data_read_offs + 4 > vm->code_size) {
                nb_print("Error: Out of data\n");
                RETURN_VM(NB_ERROR);
            }
            tmp1 = ACS32(code[vm->data_start_addr + vm->data_read_offs]);
            if((tmp1 & k_DATA_STR_TAG) != k_DATA_STR_TAG) {
                nb_print("Error: Data type mismatch\n");
                RETURN_VM(NB_ERROR);
            }
            PUSH(tmp1 & ~k_DATA_STR_TAG);
            vm->data_read_offs += 4;
            pc += 1;
            break;
        case k_RESTORE_N1:
            offs1 = POP() * sizeof(uint32_t);
            vm->data_read_offs = offs1;
            pc += 1;
            break;
        case k_ON_GOTO_N2:
            idx = POP();
            val = code[pc + 1];
            pc += 2;
            if(idx == 0 || idx > val) {
                pc += val * 3;
            } else {
                pc += (idx - 1) * 3;
            }
            break;
        case k_ON_GOSUB_N2:
            idx = POP();
            val = code[pc + 1];
            pc += 2;
            if(idx == 0 || idx > val) {
                pc += val * 3;  // skip all addresses
            } else {
                if(sp < cfg_STACK_SIZE) {
                    PUSH(GOSUB_FRAME(pc + val * 3));  // return address to the next instruction
                    vm->gp = sp;
                    vm->loop_base = vm->nested_loop_idx;
                    pc += (idx - 1) * 3;  // jump to the selected address
                } else {
                    nb_print("Error: Call stack overflow\n");
                    RETURN_VM(NB_ERROR);
                }
            }
            break;
        case k_SET_ARR_ELEM_N2:
            var = code[pc + 1];
            addr = vm->variables[var] & 0x7FFF;
            tmp1 = POP();
            tmp2 = POP() * sizeof(uint32_t);
            if(tmp2 >= nb_mem_get_blocksize(vm, addr)) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            ACS32(vm->heap[addr + tmp2]) = tmp1;
            pc += 2;
            break;
        case k_GET_ARR_ELEM_N2:
            var = code[pc + 1];
            addr = vm->variables[var] & 0x7FFF;
            tmp1 = POP() * sizeof(uint32_t);
            if(tmp1 >= nb_mem_get_blocksize(vm, addr)) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            PUSH(ACS32(vm->heap[addr + tmp1]));
            pc += 2;
            break;
#ifdef cfg_DATA_ACCESS            
        case k_SET_ARR_1BYTE_N2:
            var = code[pc + 1];
            addr = vm->variables[var] & 0x7FFF;
            tmp1 = POP();
            tmp2 = POP();
            if(tmp2 >= nb_mem_get_blocksize(vm, addr)) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            ACS8(vm->heap[addr + tmp2]) = tmp1;
            pc += 2;
            break;
        case k_GET_ARR_1BYTE_N2:
            var = code[pc + 1];
            addr = vm->variables[var] & 0x7FFF;
            tmp1 = POP();
            if(tmp1 >= nb_mem_get_blocksize(vm, addr)) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            PUSH(ACS8(vm->heap[addr + tmp1]));
            pc += 2;
            break;
        case k_SET_ARR_2BYTE_N2:
            var = code[pc + 1];
            addr = vm->variables[var] & 0x7FFF;
            tmp1 = POP();
            tmp2 = POP();
            if(tmp2 + 1 >= nb_mem_get_blocksize(vm, addr)) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            ACS16(vm->heap[addr + tmp2]) = tmp1;
            pc += 2;
            break;
        case k_GET_ARR_2BYTE_N2:
            var = code[pc + 1];
            addr = vm->variables[var] & 0x7FFF;
            tmp1 = POP();
            if(tmp1 + 1 >= nb_mem_get_blocksize(vm, addr)) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            PUSH(ACS16(vm->heap[addr + tmp1]));
            pc += 2;
            break;
        case k_SET_ARR_4BYTE_N2:
            var = code[pc + 1];
            addr = vm->variables[var] & 0x7FFF;
            tmp1 = POP();
            tmp2 = POP();
            if(tmp2 + 3 >= nb_mem_get_blocksize(vm, addr)) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            ACS32(vm->heap[addr + tmp2]) = tmp1;
            pc += 2;
            break;
        case k_GET_ARR_4BYTE_N2:
            var = code[pc + 1];
            addr = vm->variables[var] & 0x7FFF;
            tmp1 = POP();
            if(tmp1 + 3 >= nb_mem_get_blocksize(vm, addr)) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            PUSH(ACS32(vm->heap[addr + tmp1]));
            pc += 2;
            break;
        case k_COPY_N1:
            // copy(arr, offs, arr, offs, bytes)
            size = POP();  // number of bytes
            offs2 = POP();  // source offset
            tmp2 = POP() & 0x7FFF;  // source address
            offs1 = POP();  // destination offset
            tmp1 = POP() & 0x7FFF;  // destination address
            size1 = nb_mem_get_blocksize(vm, tmp1);
            size2 = nb_mem_get_blocksize(vm, tmp2);
            if(size + offs1 > size1 || size + offs2 > size2) {
                nb_print("Error: Array index out of bounds\n");
                RETURN_VM(NB_ERROR);
            }
            memcpy(&vm->heap[tmp1 + offs1], &vm->heap[tmp2 + offs2], size);
            pc += 1;
            break;
#endif
        case k_PARAM_N1:
        case k_PARAMS_N1:
            if(vm->psp > 0) {
                    tmp1 = PPOP();
            } else {
                    tmp1 = 0;
            }
            PUSH(tmp1);
            pc += 1;
            break;
        case k_XFUNC_N2:
            val = code[pc + 1];
            pc += 2;
            RETURN_VM(NB_XFUNC + val);
        case k_PUSH_PARAM_N1:
            PPUSH(POP());
            pc += 1;
            break;
#ifdef cfg_STRING_SUPPORT
        case k_ERASE_ARR_N2:
            var = code[pc + 1];
            addr = vm->variables[var];
            if(addr > 0x7FFF) {
                nb_mem_free(vm, addr);
            }
            vm->variables[var] = 0;
            pc += 2;
            break;
#endif
        case k_FREE_N1:
            nb_print(" %u/%u/%u bytes free (code/data/heap)", cfg_MAX_CODE_SIZE - vm->code_size,
                sizeof(vm->variables) - (vm->num_vars * sizeof(uint32_t)), nb_mem_get_free(vm));
            pc += 1;
            break;
        case k_RND_N1:
            tmp1 = POP();
            if(tmp1 == 0) {
                PUSH(0);
            } else {
                PUSH(rand() % (tmp1 + 1));
            }
            pc += 1;
            break;
#ifdef cfg_STRING_SUPPORT
        case k_ADD_STR_N1:
            tmp2 = POP();
            tmp1 = POP();
            str1 = get_string(vm, tmp1);
            str2 = get_string(vm, tmp2);
            ptr = alloc_temp_string(vm, &addr);
            strncpy(ptr, str1, k_MAX_LINE_LEN-1);
            strncat(ptr, str2, k_MAX_LINE_LEN-1);
            PUSH(addr);
            pc += 1;
            break;
        case k_STR_EQUAL_N1:
            tmp2 = POP();
            tmp1 = POP();
            PUSH(strcmp(get_string(vm, tmp1), get_string(vm, tmp2)) == 0 ? 1 : 0);
            pc += 1;
            break;
        case k_STR_NOT_EQU_N1 :
            tmp2 = POP();
            tmp1 = POP();
            PUSH(strcmp(get_string(vm, tmp1), get_string(vm, tmp2)) == 0 ? 0 : 1);
            pc += 1;
            break;
        case k_STR_LESS_N1:
            tmp2 = POP();
            tmp1 = POP();
            PUSH(strcmp(get_string(vm, tmp1), get_string(vm, tmp2)) < 0 ? 1 : 0);
            pc += 1;
            break;
        case k_STR_LESS_EQU_N1:
            tmp2 = POP();
            tmp1 = POP();
            PUSH(strcmp(get_string(vm, tmp1), get_string(vm, tmp2)) <= 0 ? 1 : 0);
            pc += 1;
            break;
        case k_STR_GREATER_N1:
            tmp2 = POP();
            tmp1 = POP();
            PUSH(strcmp(get_string(vm, tmp1), get_string(vm, tmp2)) > 0 ? 1 : 0);
            pc += 1;
        case k_STR_GREATER_EQU_N1:
            tmp2 = POP();
            tmp1 = POP();
            PUSH(strcmp(get_string(vm, tmp1), get_string(vm, tmp2)) >= 0 ? 1 : 0);
            pc += 1;
            break;
        case k_LEFT_STR_N1:
            tmp2 = POP();  // number of characters
            tmp1 = POP();  // string address
            tmp2 = MIN(k_MAX_LINE_LEN - 1, tmp2);
            ptr = alloc_temp_string(vm, &addr);
            strncpy(ptr, get_string(vm, tmp1), tmp2);
            ptr[tmp2] = 0;
            PUSH(addr);
            pc += 1;
            break;
        case k_RIGHT_STR_N1:
            tmp2 = POP();  // number of characters
            tmp1 = POP();  // string address
            str1 = get_string(vm, tmp1);
            size = strlen(str1);
            tmp2 = MIN(size, tmp2);
            ptr = alloc_temp_string(vm, &addr);
            strncpy(ptr, str1 + size - tmp2, tmp2);
            ptr[tmp2] = 0;
            PUSH(addr);
            pc += 1;
            break;
        case k_MID_STR_N1:
            tmp2 = POP();  // number of characters
            tmp1 = POP() - 1;  // start position
            idx = POP();   // string address
            str1 = get_string(vm, idx);
            size = strlen(str1);
            tmp1 = MIN(size, tmp1);
            tmp2 = MIN(size - tmp1, tmp2);
            ptr = alloc_temp_string(vm, &addr);
            strncpy(ptr, str1 + tmp1, tmp2);
            ptr[tmp2] = 0;
            PUSH(addr);
            pc += 1;
            break;
        case k_STR_LEN_N1:
            tmp1 = POP();
            PUSH(strlen(get_string(vm, tmp1)));
            pc += 1;
            break;
        case k_STR_TO_VAL_N1:
            tmp1 = POP();
            PUSH(atoi(get_string(vm, tmp1)));
            pc += 1;
            break;
        case k_VAL_TO_STR_N1:
            tmp1 = POP();
            snprintf(alloc_temp_string(vm, &addr), sizeof(vm->strbuf1), "%d", tmp1);
            PUSH(addr);
            pc += 1;
            break;
        case k_VAL_TO_HEX_N1:
            tmp1 = POP();
            snprintf(alloc_temp_string(vm, &addr), sizeof(vm->strbuf1), "%X", tmp1);
            PUSH(addr);
            pc += 1;
            break;
        case k_INSTR_N1:
            tmp2 = POP();  // string address
            tmp1 = POP();  // search string
            val = POP();   // start position
            val = MAX(val, 1);
            str1 = get_string(vm, tmp1);
            str2 = get_string(vm, tmp2);
            val = MIN(val, strlen(str1));
            str2 = strstr(&str1[val-1], str2);
            if(str2 == NULL) {
                PUSH(0);
            } else {
                PUSH(str2 - str1 + 1);
            }
            pc += 1;
            break;
#endif
#ifdef cfg_STRING_SUPPORT
        case k_ALLOC_STR_N1:
            tmp2 = POP();  // address of the fill char
            tmp2 = get_string(vm, tmp2)[0];
            tmp1 = POP();  // string length
            tmp1 = MIN(k_MAX_LINE_LEN - 1, tmp1);
            ptr = alloc_temp_string(vm, &addr);
            memset(ptr, tmp2, tmp1);
            ptr[tmp1] = 0;
            PUSH(addr);
            pc += 1;
            break;
#endif
        default:
            nb_print("Error: unknown opcode '%u'\n", code[pc]);
            RETURN_VM(NB_ERROR);
        }
    }
    vm->pc = pc;
    vm->sp = sp;
    *p_cycles = cycles;
    
    // Restore original macros
    #undef PUSH
    #undef POP
    #undef TOP
    #undef PEEK
    #undef RETURN_VM
    #define PUSH(x) vm->stack[(uint16_t)(vm->sp++) % cfg_STACK_SIZE] = (x)
    #define POP()   vm->stack[(uint16_t)(--vm->sp) % cfg_STACK_SIZE]
    #define TOP()   vm->stack[(uint16_t)(vm->sp - 1) % cfg_STACK_SIZE]
    #define PEEK(x) vm->stack[(uint16_t)(vm->sp + (x)) % cfg_STACK_SIZE]
    
    return NB_BUSY;
}

void nb_destroy(void * pv_vm) {
    free(pv_vm);
}

/***************************************************************************************************
* Static functions
***************************************************************************************************/
static char *get_string(t_VM *vm, uint16_t addr) {
#ifdef cfg_STRING_SUPPORT
    if(addr == STRBUF1) {
        return vm->strbuf1;
    } else if(addr == STRBUF2) {
        return vm->strbuf2;
    } else 
#endif
    if(addr >= 0x8000) {
        if(vm->heap[addr & 0x7FFF] == 0) {
            return "";
        }
        return (char*)&vm->heap[addr & 0x7FFF];
    } else if(addr == 0) {
        return "";
    } else {
        if(vm->code[addr] == 0) {
            return "";
        }
        return (char*)&vm->code[addr];
    }
}

#ifdef cfg_STRING_SUPPORT
static char *alloc_temp_string(t_VM *vm, uint16_t *p_addr) {
    if(vm->strbuf1_used) {
        vm->strbuf1_used = false;
        *p_addr = STRBUF2;
        return vm->strbuf2;
    } else {
        vm->strbuf1_used = true;
        *p_addr = STRBUF1;
        return vm->strbuf1;
    }
}

static uint16_t realloc_string(t_VM *vm) {
    uint8_t var  = vm->code[vm->pc + 1];
    uint16_t addr = vm->stack[(uint16_t)(--vm->sp) % cfg_STACK_SIZE];  // POP
    char *ptr = get_string(vm, addr);
    uint16_t len = strlen(ptr) + 1;

    if(vm->variables[var] > 0x7FFF) { // heap buffer
        if(addr >= STRBUF1) { // no static string
            // Allocate a new buffer and copy the string
            uint16_t addr1 = nb_mem_realloc(vm, vm->variables[var], len);
            if(addr1 == 0) {
                nb_print("Error: Out of memory\n");
                return NB_ERROR;
            }
            memcpy(&vm->heap[addr1 & 0x7FFF], ptr, len);
            return addr1;
        } else {
            // Free the old buffer and use the static string
            nb_mem_free(vm, vm->variables[var]);
            return addr;
        }
    }
    if(addr >= STRBUF1) { // no static string
        // Allocate a new buffer and copy the string
        uint16_t addr1 = nb_mem_alloc(vm, len);
        if(addr1 == 0) {
            nb_print("Error: Out of memory\n");
            return NB_ERROR;
        }
        memcpy(&vm->heap[addr1 & 0x7FFF], ptr, len);
        return addr1;
    } else {
        // Use the new buffer
        return addr;
    }
}
#endif

// Restore default optimization level
#pragma GCC pop_options

