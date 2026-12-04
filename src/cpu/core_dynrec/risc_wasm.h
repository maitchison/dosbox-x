/*
 *  fury: a WebAssembly backend for the dynrec core (2026-09).
 *
 *  Each translated block becomes one wasm function () -> i32 (the
 *  BlockReturnDynRec), built at run time and instantiated by JS with the
 *  main module's memory and table imported. The decoder's "host registers"
 *  are i32 locals; helper calls are call_indirect through the shared table
 *  with signatures captured from the C function types; the decoder's
 *  forward branches are structured if/end pairs; exception handlers hang
 *  off one outer block selected by a branch index; a jump to another block
 *  is a tail call to that block's table index, which is what cache.xstart
 *  holds here. The cache buffer receives only instruction bytes; the
 *  module around them is assembled when the block closes.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#include <stdint.h>
#include <stdio.h>
#include <vector>
#include <algorithm>
#include <utility>
#include <type_traits>

// capabilities: dead-flag call patching (a raw call is a fixed 16-byte
// site: the decoder may later swap the helper for its flag-less twin, or
// replace the call with inline code); no direct regs/segs addressing (the
// generic memory forms are used)
#define DRC_FLAGS_INVALIDATION
#define DRC_FLAGS_INVALIDATION_DCODE
#define DRC_PTR_SIZE_IM uint32_t
#define DRC_CALL_CONV /* nothing */
#define DRC_FC /* nothing */

typedef uint8_t HostReg;

// the locals of a block function; all i32
enum {
	FC_RETOP = 0,     // return values of helpers, and the block's return code
	FC_ADDR = 1,
	FC_OP1 = 2,
	FC_OP2 = 3,
	FC_OP3 = 4,
	FC_TMP_BA1 = 5,
	FC_TMP_BA2 = 6,
	WL_P2 = 7,        // helper parameters 2 and 3 (0 and 1 are FC_OP1/FC_OP2,
	WL_P3 = 8,        // as in every backend: raw calls rely on it)
	WL_BRIDX = 9,     // which exception handler a long branch selected
	WL_TMP = 10,      // the decoder's scratch register
	WL_COUNT = 11
};
#define TEMP_REG_DRC WL_TMP

static INLINE HostReg wasm_param_local(Bitu param) {
	switch (param) {
		case 0: return FC_OP1;
		case 1: return FC_OP2;
		case 2: return WL_P2;
		default: return WL_P3;
	}
}

// wasm opcodes used here
enum {
	W_UNREACHABLE = 0x00, W_BLOCK = 0x02, W_IF = 0x04, W_END = 0x0b,
	W_BR = 0x0c, W_BR_IF = 0x0d, W_RETURN = 0x0f,
	W_CALL_INDIRECT = 0x11, W_RETURN_CALL_INDIRECT = 0x13, W_DROP = 0x1a,
	W_LOCAL_GET = 0x20, W_LOCAL_SET = 0x21, W_LOCAL_TEE = 0x22,
	W_I32_LOAD = 0x28, W_I32_LOAD8_S = 0x2c, W_I32_LOAD8_U = 0x2d,
	W_I32_LOAD16_S = 0x2e, W_I32_LOAD16_U = 0x2f,
	W_I32_STORE = 0x36, W_I32_STORE8 = 0x3a, W_I32_STORE16 = 0x3b,
	W_I32_CONST = 0x41,
	W_I32_EQZ = 0x45, W_I32_EQ = 0x46, W_I32_LE_S = 0x4c,
	W_I32_ADD = 0x6a, W_I32_SUB = 0x6b, W_I32_AND = 0x71, W_I32_OR = 0x72,
	W_I32_SHL = 0x74, W_I32_SHR_S = 0x75, W_I32_SHR_U = 0x76,
	W_I32_XOR = 0x73, W_I32_ROTL = 0x77, W_I32_ROTR = 0x78, W_NOP = 0x01,
	W_I32_EXTEND8_S = 0xc0, W_I32_EXTEND16_S = 0xc1,
	W_BLOCKTYPE_VOID = 0x40
};

// ---- per-block state -------------------------------------------------

// helper signatures: up to 4 i32 parameters, an i32 result or none. Every
// module carries the same type section, so a block's bytes do not depend on
// which module they end up in: type 0 is a block, () -> i32, and a helper's
// type is 1 + 2 * parameters + (1 with a result)
#define WASM_MAX_PARAMS 4
static int wasm_open_ifs = 0;            // structured ifs currently open in the body
static int wasm_long_branches = 0;       // long branches created (handler ids)
static bool wasm_h_closed = false;       // the outer handler block has been ended
static bool wasm_handler_open = false;   // an exception handler's if is open
static CacheBlockDynRec* wasm_closing_block = nullptr;
static uint8_t* wasm_body_end = nullptr;
static uint32_t wasm_blocks_made = 0;

// jit.txt, the check page's trail, logs the first blocks only: a line per
// block for a whole session ran to megabytes, and an open and close each.
// -DFURY_JIT_TRAIL_BLOCKS=4294967295 logs every block
#ifndef FURY_JIT_TRAIL_BLOCKS
#define FURY_JIT_TRAIL_BLOCKS 64
#endif
#define FURY_JIT_PATCH_REPORTS 16
static uint32_t wasm_patch_reports = 0;

static void wasm_reset_block_state(void) {
	wasm_open_ifs = 0;
	wasm_long_branches = 0;
	wasm_h_closed = false;
	wasm_handler_open = false;
}

// ---- encoding ----------------------------------------------------------

static INLINE void wasm_uleb(uint32_t v) {
	do { uint8_t c = v & 0x7f; v >>= 7; if (v) c |= 0x80; cache_addb(c); } while (v);
}

static INLINE void wasm_sleb(int32_t v) {
	bool more = true;
	while (more) {
		uint8_t c = v & 0x7f;
		v >>= 7;
		if ((v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40))) more = false; else c |= 0x80;
		cache_addb(c);
	}
}

// a 5-byte i32.const whose immediate can be patched later
static INLINE void wasm_i32_const_fixed(uint32_t v, uint8_t* pos) {
	pos[0] = 0x80 | (v & 0x7f);
	pos[1] = 0x80 | ((v >> 7) & 0x7f);
	pos[2] = 0x80 | ((v >> 14) & 0x7f);
	pos[3] = 0x80 | ((v >> 21) & 0x7f);
	pos[4] = ((v >> 28) & 0x0f) | ((v & 0x80000000u) ? 0x70 : 0x00);
}

static INLINE void wasm_i32_const(uint32_t v) { cache_addb(W_I32_CONST); wasm_sleb((int32_t)v); }
static INLINE void wasm_get(HostReg r) { cache_addb(W_LOCAL_GET); wasm_uleb(r); }
static INLINE void wasm_set(HostReg r) { cache_addb(W_LOCAL_SET); wasm_uleb(r); }
static INLINE void wasm_tee(HostReg r) { cache_addb(W_LOCAL_TEE); wasm_uleb(r); }
static INLINE void wasm_memarg(uint8_t align) { wasm_uleb(align); wasm_uleb(0); }
static INLINE void wasm_load32(void) { cache_addb(W_I32_LOAD); wasm_memarg(2); }
static INLINE void wasm_load16u(void) { cache_addb(W_I32_LOAD16_U); wasm_memarg(1); }
static INLINE void wasm_load8u(void) { cache_addb(W_I32_LOAD8_U); wasm_memarg(0); }
static INLINE void wasm_store32(void) { cache_addb(W_I32_STORE); wasm_memarg(2); }
static INLINE void wasm_store16(void) { cache_addb(W_I32_STORE16); wasm_memarg(1); }
static INLINE void wasm_store8(void) { cache_addb(W_I32_STORE8); wasm_memarg(0); }
static INLINE void wasm_addr(const void* p) { wasm_i32_const((uint32_t)(uintptr_t)p); }

static uint32_t wasm_sig_index(uint8_t nparams, bool ret) {
	if (nparams > WASM_MAX_PARAMS) E_Exit("wasm dynrec: helper with %u parameters", (unsigned)nparams);
	return 1u + 2u * nparams + (ret ? 1u : 0u);
}

// the wasm signature of a C helper, from its type
template <typename T> struct WasmFnSig;
template <typename R, typename... A> struct WasmFnSig<R (*)(A...)> {
	static const uint8_t nparams = (uint8_t)sizeof...(A);
	static const bool ret = !std::is_void<R>::value;
	static_assert(sizeof...(A) <= 4, "dynrec helper with more than 4 parameters");
};
template <typename R, typename... A> struct WasmFnSig<R (&)(A...)> : WasmFnSig<R (*)(A...)> {};
template <typename R, typename... A> struct WasmFnSig<R (A...)> : WasmFnSig<R (*)(A...)> {};

// ---- registers ---------------------------------------------------------

// move a full register from reg_src to reg_dst
static void gen_mov_regs(HostReg reg_dst, HostReg reg_src) {
	if (reg_dst == reg_src) return;
	wasm_get(reg_src); wasm_set(reg_dst);
}

// move a 32bit constant value into dest_reg
static void gen_mov_dword_to_reg_imm(HostReg dest_reg, uint32_t imm) {
	wasm_i32_const(imm); wasm_set(dest_reg);
}

// move a 32bit (dword==true) or 16bit (dword==false) value from memory into dest_reg
// 16bit moves may destroy the upper 16bit of the destination register
static void gen_mov_word_to_reg(HostReg dest_reg, void* data, bool dword) {
	wasm_addr(data);
	if (dword) wasm_load32(); else wasm_load16u();
	wasm_set(dest_reg);
}

// move a 16bit constant value into dest_reg
// the upper 16bit of the destination register may be destroyed
static void INLINE gen_mov_word_to_reg_imm(HostReg dest_reg, uint16_t imm) {
	wasm_i32_const(imm); wasm_set(dest_reg);
}

// move 32bit (dword==true) or 16bit (dword==false) of a register into memory
static void gen_mov_word_from_reg(HostReg src_reg, void* dest, bool dword) {
	wasm_addr(dest); wasm_get(src_reg);
	if (dword) wasm_store32(); else wasm_store16();
}

// move an 8bit value from memory into dest_reg
// the upper 24bit of the destination register can be destroyed
// this function does not use FC_OP1/FC_OP2 as dest_reg as these
// registers might not be directly byte-accessible on some architectures
static void gen_mov_byte_to_reg_low(HostReg dest_reg, void* data) {
	wasm_addr(data); wasm_load8u(); wasm_set(dest_reg);
}

// move an 8bit value from memory into dest_reg
// the upper 24bit of the destination register can be destroyed
// this function can use FC_OP1/FC_OP2 as dest_reg which are
// not directly byte-accessible on some architectures
static void INLINE gen_mov_byte_to_reg_low_canuseword(HostReg dest_reg, void* data) {
	gen_mov_byte_to_reg_low(dest_reg, data);
}

// move an 8bit constant value into dest_reg
// the upper 24bit of the destination register can be destroyed
static void gen_mov_byte_to_reg_low_imm(HostReg dest_reg, uint8_t imm) {
	wasm_i32_const(imm); wasm_set(dest_reg);
}

static void INLINE gen_mov_byte_to_reg_low_imm_canuseword(HostReg dest_reg, uint8_t imm) {
	gen_mov_byte_to_reg_low_imm(dest_reg, imm);
}

// move the lowest 8bit of a register into memory
static void gen_mov_byte_from_reg_low(HostReg src_reg, void* dest) {
	wasm_addr(dest); wasm_get(src_reg); wasm_store8();
}

// convert an 8bit word to a 32bit dword
// the register is zero-extended (sign==false) or sign-extended (sign==true)
static void gen_extend_byte(bool sign, HostReg reg) {
	wasm_get(reg);
	if (sign) cache_addb(W_I32_EXTEND8_S);
	else { wasm_i32_const(0xff); cache_addb(W_I32_AND); }
	wasm_set(reg);
}

// convert a 16bit word to a 32bit dword
static void gen_extend_word(bool sign, HostReg reg) {
	wasm_get(reg);
	if (sign) cache_addb(W_I32_EXTEND16_S);
	else { wasm_i32_const(0xffff); cache_addb(W_I32_AND); }
	wasm_set(reg);
}

// add a 32bit value from memory to a full register
static void gen_add(HostReg reg, void* op) {
	wasm_get(reg); wasm_addr(op); wasm_load32(); cache_addb(W_I32_ADD); wasm_set(reg);
}

// add a 32bit constant value to a full register
static void gen_add_imm(HostReg reg, uint32_t imm) {
	if (!imm) return;
	wasm_get(reg); wasm_i32_const(imm); cache_addb(W_I32_ADD); wasm_set(reg);
}

// and a 32bit constant value with a full register
static void gen_and_imm(HostReg reg, uint32_t imm) {
	wasm_get(reg); wasm_i32_const(imm); cache_addb(W_I32_AND); wasm_set(reg);
}

// reg = (reg != 0)
static void gen_to_bool(HostReg reg) {
	wasm_get(reg); cache_addb(W_I32_EQZ); cache_addb(W_I32_EQZ); wasm_set(reg);
}

// shift right a register by an 8-bit constant
static void gen_shr_imm(HostReg reg, uint8_t imm) {
	if (!imm) return;
	wasm_get(reg); wasm_i32_const(imm); cache_addb(W_I32_SHR_U); wasm_set(reg);
}

// move a 32bit constant value into memory
static void gen_mov_direct_dword(void* dest, uint32_t imm) {
	wasm_addr(dest); wasm_i32_const(imm); wasm_store32();
}

// move an address into memory
static void INLINE gen_mov_direct_ptr(void* dest, DRC_PTR_SIZE_IM imm) {
	gen_mov_direct_dword(dest, (uint32_t)imm);
}

// add a 32bit (dword==true) or 16bit (dword==false) constant value to a memory value
static void gen_add_direct_word(void* dest, uint32_t imm, bool dword) {
	if (!imm) return;
	wasm_addr(dest); wasm_addr(dest);
	if (dword) wasm_load32(); else wasm_load16u();
	wasm_i32_const(imm); cache_addb(W_I32_ADD);
	if (dword) wasm_store32(); else wasm_store16();
}

// add an 8bit constant value to a dword memory value
static void gen_add_direct_byte(void* dest, int8_t imm) {
	gen_add_direct_word(dest, (uint32_t)(int32_t)imm, true);
}

// subtract a 32bit (dword==true) or 16bit (dword==false) constant value from a memory value
static void gen_sub_direct_word(void* dest, uint32_t imm, bool dword) {
	if (!imm) return;
	wasm_addr(dest); wasm_addr(dest);
	if (dword) wasm_load32(); else wasm_load16u();
	wasm_i32_const(imm); cache_addb(W_I32_SUB);
	if (dword) wasm_store32(); else wasm_store16();
}

// subtract an 8bit constant value from a dword memory value
static void gen_sub_direct_byte(void* dest, int8_t imm) {
	gen_sub_direct_word(dest, (uint32_t)(int32_t)imm, true);
}

// effective address calculation, destination is dest_reg
// scale_reg is scaled by scale (scale_reg*(2^scale)) and
// added to dest_reg, then the immediate value is added
static INLINE void gen_lea(HostReg dest_reg, HostReg scale_reg, Bitu scale, Bits imm) {
	wasm_get(dest_reg);
	wasm_get(scale_reg);
	if (scale) { wasm_i32_const((uint32_t)scale); cache_addb(W_I32_SHL); }
	cache_addb(W_I32_ADD);
	if (imm) { wasm_i32_const((uint32_t)imm); cache_addb(W_I32_ADD); }
	wasm_set(dest_reg);
}

// effective address calculation, destination is dest_reg
// dest_reg is scaled by scale (dest_reg*(2^scale)),
// then the immediate value is added
static INLINE void gen_lea(HostReg dest_reg, Bitu scale, Bits imm) {
	if (!scale && !imm) return;
	wasm_get(dest_reg);
	if (scale) { wasm_i32_const((uint32_t)scale); cache_addb(W_I32_SHL); }
	if (imm) { wasm_i32_const((uint32_t)imm); cache_addb(W_I32_ADD); }
	wasm_set(dest_reg);
}

// ---- calls -------------------------------------------------------------

#define WASM_RAW_CALL_SIZE 20

// the checked memory helpers, so the generated code can do their TLB fast
// path itself and only call on a miss
bool DRC_CALL_CONV mem_readb_checked_drc(PhysPt address) DRC_FC;
bool DRC_CALL_CONV mem_readw_checked_drc(PhysPt address) DRC_FC;
bool DRC_CALL_CONV mem_readd_checked_drc(PhysPt address) DRC_FC;
bool DRC_CALL_CONV mem_writeb_checked_drc(PhysPt address, uint8_t val) DRC_FC;
bool DRC_CALL_CONV mem_writew_checked_drc(PhysPt address, uint16_t val) DRC_FC;
bool DRC_CALL_CONV mem_writed_checked_drc(PhysPt address, uint32_t val) DRC_FC;

static void wasm_emit_plain_call(uint32_t idx, uint8_t nparams, bool ret) {
	for (Bitu i = 0; i < nparams; i++) wasm_get(wasm_param_local(i));
	cache_addb(W_I32_CONST);
	wasm_i32_const_fixed(idx, cache.pos);
	cache.pos += 5;
	cache_addb(W_CALL_INDIRECT);
	wasm_uleb(wasm_sig_index(nparams, ret));
	wasm_uleb(0);
	if (ret) wasm_set(FC_RETOP);
}

// a checked memory access: inline the TLB hit (the helper's own fast path),
// fall back to the call on a miss or a page-crossing access. Address in
// FC_OP1, value for a write in FC_OP2, the read lands in core_dynrec.readdata
// and FC_RETOP is 0 (no fault) exactly as after the helper.
static bool wasm_emit_mem_fast(uintptr_t f, uint8_t nparams, bool ret) {
	int size = 0; bool write = false;
	if (f == (uintptr_t)&mem_readb_checked_drc) size = 1;
	else if (f == (uintptr_t)&mem_readw_checked_drc) size = 2;
	else if (f == (uintptr_t)&mem_readd_checked_drc) size = 4;
	else if (f == (uintptr_t)&mem_writeb_checked_drc) { size = 1; write = true; }
	else if (f == (uintptr_t)&mem_writew_checked_drc) { size = 2; write = true; }
	else if (f == (uintptr_t)&mem_writed_checked_drc) { size = 4; write = true; }
	else return false;
	cache_addb(W_BLOCK); cache_addb(W_BLOCKTYPE_VOID);          // $done
	cache_addb(W_BLOCK); cache_addb(W_BLOCKTYPE_VOID);          // $slow
	if (size > 1) {
		wasm_get(FC_OP1); wasm_i32_const(0xfff); cache_addb(W_I32_AND);
		wasm_i32_const((uint32_t)(0x1000 - size + 1)); cache_addb(0x4f);   // i32.ge_u
		cache_addb(W_BR_IF); wasm_uleb(0);
	}
	wasm_addr(write ? (const void*)paging.tlb.write : (const void*)paging.tlb.read);
	wasm_get(FC_OP1); wasm_i32_const(12); cache_addb(W_I32_SHR_U);
	wasm_i32_const(2); cache_addb(W_I32_SHL); cache_addb(W_I32_ADD);
	wasm_load32();
	wasm_tee(WL_TMP); cache_addb(W_I32_EQZ);
	cache_addb(W_BR_IF); wasm_uleb(0);
	if (!write) {
		wasm_addr(&core_dynrec.readdata);
		wasm_get(WL_TMP); wasm_get(FC_OP1); cache_addb(W_I32_ADD);
		if (size == 4) wasm_load32(); else if (size == 2) wasm_load16u(); else wasm_load8u();
		wasm_store32();
	} else {
		wasm_get(WL_TMP); wasm_get(FC_OP1); cache_addb(W_I32_ADD);
		wasm_get(FC_OP2);
		if (size == 4) wasm_store32(); else if (size == 2) wasm_store16(); else wasm_store8();
	}
	wasm_i32_const(0); wasm_set(FC_RETOP);
	cache_addb(W_BR); wasm_uleb(1);
	cache_addb(W_END);                                           // $slow: the helper
	wasm_emit_plain_call((uint32_t)f, nparams, ret);
	cache_addb(W_END);                                           // $done
	return true;
}

// every helper call is the same fixed-size site -- parameter loads from
// FC_OP1/FC_OP2/WL_P2/WL_P3, the function index as a 5-byte immediate, the
// typed call_indirect, the result into FC_RETOP, nop padding -- so that
// gen_fill_function_ptr can rewrite it later. Returns the site's start,
// which is what the decoder keeps for that.
template <typename T> static DRC_PTR_SIZE_IM wasm_emit_call(const T func, Bitu paramcount) {
	typedef WasmFnSig<T> S;
	// the table entry's real signature is what call_indirect checks, so
	// pass exactly the helper's parameters, whatever the decoder loaded
	if (paramcount > S::nparams) E_Exit("wasm dynrec: %u params loaded for a %u-param helper",
		(unsigned)paramcount, (unsigned)S::nparams);
	uint8_t* start = cache.pos;
	if (wasm_emit_mem_fast((uintptr_t)func, S::nparams, S::ret)) return (DRC_PTR_SIZE_IM)(uintptr_t)start;
	wasm_emit_plain_call((uint32_t)(uintptr_t)func, S::nparams, S::ret);
	if (cache.pos - start > WASM_RAW_CALL_SIZE) E_Exit("wasm dynrec: call site too long");
	while (cache.pos - start < WASM_RAW_CALL_SIZE) cache_addb(W_NOP);
	return (DRC_PTR_SIZE_IM)(uintptr_t)start;
}

// generate a call to a parameterless function
template <typename T> static void INLINE gen_call_function_raw(const T func) {
	wasm_emit_call(func, 0);
}

// generate a call to a function with paramcount parameters
// note: the parameters are loaded in the architecture specific way
// using the gen_load_param_ functions below
template <typename T> static DRC_PTR_SIZE_IM INLINE gen_call_function_setup(const T func, Bitu paramcount, bool fastcall = false) {
	(void)fastcall;
	return wasm_emit_call(func, paramcount);
}

// load an immediate value as param'th function parameter
static void INLINE gen_load_param_imm(Bitu imm, Bitu param) {
	wasm_i32_const((uint32_t)imm); wasm_set(wasm_param_local(param));
}

// load an address as param'th function parameter
static void INLINE gen_load_param_addr(DRC_PTR_SIZE_IM addr, Bitu param) {
	wasm_i32_const((uint32_t)addr); wasm_set(wasm_param_local(param));
}

// load a host-register as param'th function parameter
static void INLINE gen_load_param_reg(Bitu reg, Bitu param) {
	gen_mov_regs(wasm_param_local(param), (HostReg)reg);
}

// load a value from memory as param'th function parameter
static void INLINE gen_load_param_mem(Bitu mem, Bitu param) {
	wasm_i32_const((uint32_t)mem); wasm_load32(); wasm_set(wasm_param_local(param));
}

// ---- control flow ------------------------------------------------------

// jump to an address pointed at by ptr, offset is in imm: here the table
// index of the next block, entered by a tail call
static void gen_jmp_ptr(void* ptr, Bits imm = 0) {
	wasm_addr(ptr);
	wasm_load32();                                    // the target block
	cache_addb(W_I32_LOAD); wasm_uleb(2); wasm_uleb((uint32_t)imm);   // its xstart: a table index
	cache_addb(W_RETURN_CALL_INDIRECT);
	wasm_uleb(0);   // type 0: () -> i32
	wasm_uleb(0);   // table 0
}

// short forward branch over the code up to the fill: the code between
// runs only when the condition does NOT branch
static DRC_PTR_SIZE_IM gen_create_branch_on_zero(HostReg reg, bool dword) {
	wasm_get(reg);
	if (!dword) { wasm_i32_const(0xffff); cache_addb(W_I32_AND); }
	cache_addb(W_IF); cache_addb(W_BLOCKTYPE_VOID);
	wasm_open_ifs++;
	return 0;
}

static DRC_PTR_SIZE_IM gen_create_branch_on_nonzero(HostReg reg, bool dword) {
	wasm_get(reg);
	if (!dword) { wasm_i32_const(0xffff); cache_addb(W_I32_AND); }
	cache_addb(W_I32_EQZ);
	cache_addb(W_IF); cache_addb(W_BLOCKTYPE_VOID);
	wasm_open_ifs++;
	return 0;
}

// calculate relative offset and fill it into the location pointed to by data
static void INLINE gen_fill_branch(DRC_PTR_SIZE_IM data) {
	(void)data;
	if (wasm_open_ifs <= 0) E_Exit("wasm dynrec: fill_branch with no open if");
	cache_addb(W_END);
	wasm_open_ifs--;
}

// a long branch to an exception handler emitted at the end of the block:
// remember which one in WL_BRIDX and leave the body through the outer block
static DRC_PTR_SIZE_IM wasm_long_branch(void) {
	cache_addb(W_IF); cache_addb(W_BLOCKTYPE_VOID);
	int id = wasm_long_branches++;
	wasm_i32_const((uint32_t)id); wasm_set(WL_BRIDX);
	cache_addb(W_BR); wasm_uleb((uint32_t)(wasm_open_ifs + 1));
	cache_addb(W_END);
	return (DRC_PTR_SIZE_IM)id;
}

// compare 32bit-register against zero and jump if value less/equal than zero
static DRC_PTR_SIZE_IM gen_create_branch_long_leqzero(HostReg reg) {
	wasm_get(reg); wasm_i32_const(0); cache_addb(W_I32_LE_S);
	return wasm_long_branch();
}

// for isdword==false the lowest 8bit of the register are tested
static DRC_PTR_SIZE_IM gen_create_branch_long_nonzero(HostReg reg, bool isdword) {
	wasm_get(reg);
	if (!isdword) { wasm_i32_const(0xff); cache_addb(W_I32_AND); }
	return wasm_long_branch();
}

// the handler for long branch 'data' starts here
static void INLINE gen_fill_branch_long(DRC_PTR_SIZE_IM data) {
	if (wasm_open_ifs) E_Exit("wasm dynrec: handler while an if is open");
	if (!wasm_h_closed) { cache_addb(W_END); wasm_h_closed = true; }
	if (wasm_handler_open) cache_addb(W_END);
	wasm_get(WL_BRIDX); wasm_i32_const((uint32_t)data); cache_addb(W_I32_EQ);
	cache_addb(W_IF); cache_addb(W_BLOCKTYPE_VOID);
	wasm_handler_open = true;
}

// called when a call to a function can be replaced by a call to a simpler
// function, or by inline code: rewrite the 16-byte raw call site at pos
static void gen_fill_function_ptr(uint8_t* pos, void* fct_ptr, Bitu flags_type) {
	uint8_t* saved = cache.pos;
	cache.pos = pos;
	uint8_t binop = 0, unop = 0;
	switch (flags_type) {
		case t_ADDb: case t_ADDw: case t_ADDd: binop = W_I32_ADD; break;
		case t_ORb:  case t_ORw:  case t_ORd:  binop = W_I32_OR; break;
		case t_ANDb: case t_ANDw: case t_ANDd: binop = W_I32_AND; break;
		case t_SUBb: case t_SUBw: case t_SUBd: binop = W_I32_SUB; break;
		case t_XORb: case t_XORw: case t_XORd: binop = W_I32_XOR; break;
		case t_SHLb: case t_SHLw: case t_SHLd: binop = W_I32_SHL; break;
		case t_SHRb: case t_SHRw: case t_SHRd: binop = W_I32_SHR_U; break;
		case t_SARb: case t_SARw: case t_SARd: binop = W_I32_SHR_S; break;
		case t_ROLd: binop = W_I32_ROTL; break;
		case t_RORd: binop = W_I32_ROTR; break;
		case t_INCb: case t_INCw: case t_INCd: unop = W_I32_ADD; break;
		case t_DECb: case t_DECw: case t_DECd: unop = W_I32_SUB; break;
		case t_NEGb: case t_NEGw: case t_NEGd: unop = 0xff; break;
		case t_CMPb: case t_CMPw: case t_CMPd:
		case t_TESTb: case t_TESTw: case t_TESTd:
			// the result is not used: nothing to do
			for (int i = 0; i < WASM_RAW_CALL_SIZE; i++) cache_addb(W_NOP);
			cache.pos = saved;
			return;
		default: break;
	}
	if (binop) {
		// a byte or word operand arrives zero-extended: sar must see its sign
		wasm_get(FC_OP1);
		if (flags_type == t_SARb) cache_addb(W_I32_EXTEND8_S);
		if (flags_type == t_SARw) cache_addb(W_I32_EXTEND16_S);
		wasm_get(FC_OP2); cache_addb(binop); wasm_set(FC_RETOP);
	} else if (unop == 0xff) {
		wasm_i32_const(0); wasm_get(FC_OP1); cache_addb(W_I32_SUB); wasm_set(FC_RETOP);
	} else if (unop) {
		wasm_get(FC_OP1); wasm_i32_const(1); cache_addb(unop); wasm_set(FC_RETOP);
	} else {
		// swap the helper for its twin of the same signature: the site's own
		// bytes say how many parameters it loads and whether it keeps a result
		int nparams = 0;
		while (pos[nparams * 2] == W_LOCAL_GET) nparams++;
		const uint8_t* callp = pos + nparams * 2 + 6;   // after i32.const(5)
		bool ret = false;
		if ((pos[nparams * 2] != W_I32_CONST || *callp != W_CALL_INDIRECT) &&
			wasm_patch_reports++ < FURY_JIT_PATCH_REPORTS) {
			FILE* f = fopen("jit.txt", "a");
			if (f) {
				fprintf(f, "PATCH SHAPE? type %u nparams %d bytes:", (unsigned)flags_type, nparams);
				for (int i = 0; i < 24; i++) fprintf(f, " %02x", pos[i]);
				fprintf(f, "\n");
				fclose(f);
			}
		}
		if (*callp == W_CALL_INDIRECT) {
			const uint8_t* q = callp + 1;
			while (*q & 0x80) q++;   // sig index
			q++;
			q++;                      // table
			ret = (*q == W_LOCAL_SET);
		}
		for (int i = 0; i < nparams; i++) wasm_get(wasm_param_local(i));
		cache_addb(W_I32_CONST);
		wasm_i32_const_fixed((uint32_t)(uintptr_t)fct_ptr, cache.pos);
		cache.pos += 5;
		cache_addb(W_CALL_INDIRECT);
		wasm_uleb(wasm_sig_index((uint8_t)nparams, ret));
		wasm_uleb(0);
		if (ret) wasm_set(FC_RETOP);
	}
	if (cache.pos - pos > WASM_RAW_CALL_SIZE) E_Exit("wasm dynrec: patched call site too long");
	while (cache.pos - pos < WASM_RAW_CALL_SIZE) cache_addb(W_NOP);
	cache.pos = saved;
}

// nothing to generate: blocks are entered through fury_wasm_runcode
static void gen_run_code(void) { }

// return from a function: the return code sits in FC_RETOP
static void gen_return_function(void) {
	wasm_get(FC_RETOP); cache_addb(W_RETURN);
}

// ---- block assembly ----------------------------------------------------

extern "C" int fury_jit_instantiate(const uint8_t* bytes, int len);
extern "C" void fury_jit_last_error(char* buf, int len);

namespace {
struct WasmBuf {
	std::vector<uint8_t> b;
	void u8(uint8_t v) { b.push_back(v); }
	void uleb(uint32_t v) { do { uint8_t c = v & 0x7f; v >>= 7; if (v) c |= 0x80; b.push_back(c); } while (v); }
	void str(const char* s) { uint32_t n = 0; while (s[n]) n++; uleb(n); for (uint32_t i = 0; i < n; i++) u8((uint8_t)s[i]); }
	void bytes(const uint8_t* p, size_t n) { b.insert(b.end(), p, p + n); }
	void section(uint8_t id, const WasmBuf& body) { u8(id); uleb((uint32_t)body.b.size()); bytes(body.b.data(), body.b.size()); }
};
}

static void wasm_flush_blocks(CacheBlockDynRec* keep);

// module counts, for jitstats.txt
static uint32_t wasm_peak_live = 0;
static uint32_t wasm_flushes = 0;        // every block cleared to stay under FURY_JIT_MAX_LIVE
static uint32_t wasm_retries = 0;        // flushes because the browser refused a module
static uint32_t wasm_modules_made = 0;

static uint32_t wasm_batch_size = 0;      // blocks to a shared module; under 2, each block has its own
static uint32_t wasm_batch_meets = 512;   // or the module is made once waiting blocks were met this often
static uint32_t wasm_waiting_met = 0;
static uint32_t wasm_stub_idx = 0;        // what a waiting block's xstart calls: back to the core
static int wasm_browser = 0;              // 1 Chrome and its kin, 2 Firefox, 0 another

static void wasm_write_stats(void) {
	FILE* f = fopen("jitstats.txt", "w");
	if (!f) return;
	// first..other: blocks translated, by what had cleared the address before
	fprintf(f, "made %u live %u peak %u released %u flushes %u retries %u cap %u"
		" first %u flush %u write %u page %u ring %u other %u recycles %u wraps %u\n",
		(unsigned)wasm_blocks_made, (unsigned)wasm_live_modules, (unsigned)wasm_peak_live,
		(unsigned)wasm_released_modules, (unsigned)wasm_flushes, (unsigned)wasm_retries,
		(unsigned)wasm_max_live,
		(unsigned)fury_made_by[FJ_FIRST], (unsigned)fury_made_by[FJ_FLUSH], (unsigned)fury_made_by[FJ_WRITE],
		(unsigned)fury_made_by[FJ_PAGE], (unsigned)fury_made_by[FJ_RING], (unsigned)fury_made_by[FJ_OTHER],
		(unsigned)fury_page_recycles, (unsigned)fury_ring_wraps);
	fclose(f);
}

// a block is about to be translated at this address: count it by what
// cleared the last block there
static void wasm_count_made(CodePageHandlerDynRec* page, uint32_t ip) {
	auto it = fury_cleared_at.find((page->FuryPhysPage() << 12) | (ip & 4095));
	fury_made_by[it == fury_cleared_at.end() ? FJ_FIRST : it->second]++;
}

static uint32_t fury_cold_steps = 0;     // short runs of the normal core for code not yet hot

static uint32_t fury_hot_threshold = FURY_HOT_THRESHOLD;

#if defined(FURY_JIT_COUNTERS)
/* the counters build: one console line a second, FURYJIT key=value ...,
   every count cumulative. made = first + flush + write + page + ring + other. */
extern "C" double fury_jit_now(void);
extern "C" void fury_jit_log(const char* line);
static double wasm_compile_ms = 0;       // time inside the browser making modules
static uint64_t wasm_module_bytes = 0;

static void wasm_report(void) {
	static double start = -1, next = 0;
	static uint32_t lines = 0;
	double now = fury_jit_now();
	if (start < 0) start = now;
	if (now < next) return;
	next = now + 1000;
	char line[768];
	snprintf(line, sizeof(line),
		"FURYJIT t=%u made=%u first=%u flush=%u write=%u page=%u ring=%u other=%u"
		" live=%u peak=%u flushes=%u retries=%u cold=%u cms=%u bytes=%llu"
		" cflush=%u cwrite=%u cpage=%u cring=%u cother=%u recycles=%u wraps=%u wpages=%u cap=%u hot=%u"
		" mods=%u blocks=%u waiting=%u batch=%u browser=%d",
		(unsigned)(now - start), (unsigned)wasm_blocks_made,
		(unsigned)fury_made_by[FJ_FIRST], (unsigned)fury_made_by[FJ_FLUSH], (unsigned)fury_made_by[FJ_WRITE],
		(unsigned)fury_made_by[FJ_PAGE], (unsigned)fury_made_by[FJ_RING], (unsigned)fury_made_by[FJ_OTHER],
		(unsigned)wasm_live_modules, (unsigned)wasm_peak_live, (unsigned)wasm_flushes, (unsigned)wasm_retries,
		(unsigned)fury_cold_steps, (unsigned)wasm_compile_ms, (unsigned long long)wasm_module_bytes,
		(unsigned)fury_cleared_by[FJ_FLUSH], (unsigned)fury_cleared_by[FJ_WRITE], (unsigned)fury_cleared_by[FJ_PAGE],
		(unsigned)fury_cleared_by[FJ_RING], (unsigned)fury_cleared_by[FJ_OTHER],
		(unsigned)fury_page_recycles, (unsigned)fury_ring_wraps, (unsigned)fury_write_pages.size(),
		(unsigned)wasm_max_live, (unsigned)fury_hot_threshold,
		(unsigned)wasm_modules_made, (unsigned)wasm_live_blocks, (unsigned)wasm_waiting.size(), (unsigned)wasm_batch_size, wasm_browser);
	fury_jit_log(line);
	// every tenth line: the pages whose blocks writes clear most
	if (++lines % 10 == 0 && !fury_write_pages.empty()) {
		std::vector<std::pair<uint32_t, uint32_t>> top;   // count, page
		for (auto& e : fury_write_pages) top.push_back({ e.second, e.first });
		std::sort(top.begin(), top.end());
		int n = snprintf(line, sizeof(line), "FURYJITW t=%u", (unsigned)(now - start));
		for (size_t i = 0; i < 8 && i < top.size(); i++) {
			auto& e = top[top.size() - 1 - i];
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %x=%u", (unsigned)e.second, (unsigned)e.first);
		}
		fury_jit_log(line);
	}
}
#endif

// clear every translated block but KEEP (the one being closed), which gives
// their modules back; the cache re-translates whatever runs next
static void wasm_flush_blocks(CacheBlockDynRec* keep) {
	FuryClearWhy why(FJ_FLUSH);
	for (CacheBlockDynRec* b = cache.block.first; b; b = b->cache.next)
		if (b != keep && b->page.handler) b->Clear();
	wasm_flushes++;
}

// one function of the code section: the locals and, around the block's
// instruction bytes [start,end), the outer handler block
static void wasm_function(WasmBuf& code, const uint8_t* start, const uint8_t* end) {
	WasmBuf body;
	body.uleb(1); body.uleb(WL_COUNT); body.u8(0x7f);           // locals: WL_COUNT x i32
	body.u8(W_BLOCK); body.u8(W_BLOCKTYPE_VOID);                // the outer handler block
	body.bytes(start, (size_t)(end - start));
	if (!wasm_h_closed) body.u8(W_END);
	if (wasm_handler_open) body.u8(W_END);
	body.u8(W_UNREACHABLE);
	body.u8(W_END);
	code.uleb((uint32_t)body.b.size()); code.bytes(body.b.data(), body.b.size());
}

// the module around COUNT functions (CODE: wasm_function's output, one after
// another): the one function of a module is exported as f, those of a shared
// module as f0, f1, ...
static void wasm_module(WasmBuf& m, const WasmBuf& code, uint32_t count, bool shared) {
	m.u8(0); m.u8('a'); m.u8('s'); m.u8('m'); m.u8(1); m.u8(0); m.u8(0); m.u8(0);
	WasmBuf t;
	t.uleb(1 + 2 * (WASM_MAX_PARAMS + 1));
	t.u8(0x60); t.uleb(0); t.uleb(1); t.u8(0x7f);              // type 0: () -> i32
	for (uint8_t n = 0; n <= WASM_MAX_PARAMS; n++) for (int ret = 0; ret < 2; ret++) {
		t.u8(0x60); t.uleb(n);
		for (uint8_t p = 0; p < n; p++) t.u8(0x7f);
		if (ret) { t.uleb(1); t.u8(0x7f); } else t.uleb(0);
	}
	m.section(1, t);
	WasmBuf im;
	im.uleb(2);
	im.str("env"); im.str("memory"); im.u8(0x02); im.u8(0x00); im.uleb(0);
	im.str("env"); im.str("table");  im.u8(0x01); im.u8(0x70); im.u8(0x00); im.uleb(0);
	m.section(2, im);
	WasmBuf f; f.uleb(count);
	for (uint32_t i = 0; i < count; i++) f.uleb(0);
	m.section(3, f);
	WasmBuf e; e.uleb(count);
	for (uint32_t i = 0; i < count; i++) {
		char name[16];
		if (shared) snprintf(name, sizeof(name), "f%u", (unsigned)i); else snprintf(name, sizeof(name), "f");
		e.str(name); e.u8(0x00); e.uleb(i);
	}
	m.section(7, e);
	WasmBuf c; c.uleb(count); c.bytes(code.b.data(), code.b.size());
	m.section(10, c);
}

extern "C" int fury_jit_instantiate_batch(const uint8_t* bytes, int len, int count, uint32_t* idx);

// the browser makes a module of these bytes; 0 when it refuses
static int wasm_instantiate(const WasmBuf& m, uint32_t count, uint32_t* idx) {
#if defined(FURY_JIT_REFUSE_EVERY)
	// test knob: refuse every Nth module as a browser at its limit would
	static uint32_t refuse_count = 0;
	if (++refuse_count % FURY_JIT_REFUSE_EVERY == 0) return 0;
#endif
#if defined(FURY_JIT_COUNTERS)
	double began = fury_jit_now();
#endif
	int ok;
	if (idx) ok = fury_jit_instantiate_batch(m.b.data(), (int)m.b.size(), (int)count, idx);
	else ok = fury_jit_instantiate(m.b.data(), (int)m.b.size());
#if defined(FURY_JIT_COUNTERS)
	wasm_compile_ms += fury_jit_now() - began;
	wasm_module_bytes += m.b.size();
#endif
	return ok;
}

static void wasm_instantiate_failed(const WasmBuf& m) {
	char msg[512];
	fury_jit_last_error(msg, sizeof(msg));
	FILE* f = fopen("jitfail.bin", "wb");
	if (f) { fwrite(m.b.data(), 1, m.b.size(), f); fclose(f); }
	E_Exit("wasm dynrec: instantiate failed (%u bytes, block %u): %s",
		(unsigned)m.b.size(), (unsigned)wasm_blocks_made, msg);
}

static void wasm_module_made(uint32_t blocks) {
	wasm_modules_made++;
	wasm_live_modules++;
	wasm_live_blocks += blocks;
	if (wasm_live_modules > wasm_peak_live) wasm_peak_live = wasm_live_modules;
}

// make the shared module of the blocks that wait, and give each its
// function. KEEP is a block still being closed: nothing may clear it
static void wasm_batch_flush(CacheBlockDynRec* keep) {
	if (wasm_live_modules >= wasm_max_live) {
		wasm_flush_blocks(keep);
		wasm_write_stats();
	}
	for (int attempt = 0; ; attempt++) {
		std::vector<CacheBlockDynRec*> blocks;
		WasmBuf code;
		for (auto& w : wasm_waiting) if (w.block) {
			blocks.push_back(w.block);
			code.bytes(&wasm_waiting_code[w.off], w.len);
		}
		if (blocks.empty()) break;
		WasmBuf m;
		wasm_module(m, code, (uint32_t)blocks.size(), true);
		std::vector<uint32_t> idx(blocks.size());
		if (wasm_instantiate(m, (uint32_t)blocks.size(), idx.data())) {
			uint32_t id;
			if (wasm_batch_free.empty()) { id = (uint32_t)wasm_batch_blocks.size(); wasm_batch_blocks.push_back(0); }
			else { id = wasm_batch_free.back(); wasm_batch_free.pop_back(); }
			wasm_batch_blocks[id] = (uint32_t)blocks.size();
			for (size_t i = 0; i < blocks.size(); i++) {
				blocks[i]->wasm_wait = 0;
				blocks[i]->wasm_batch = id;
				blocks[i]->wasm_idx = idx[i];
				blocks[i]->cache.xstart = (uint8_t*)(uintptr_t)idx[i];
			}
			wasm_module_made((uint32_t)blocks.size());
			break;
		}
		if (attempt) wasm_instantiate_failed(m);
		// the browser's own ceiling came first (released modules are freed
		// by its garbage collector, not at once): flush and try once more
		// with what is left waiting, which is KEEP at most
		wasm_flush_blocks(keep);
		wasm_retries++;
		wasm_write_stats();
	}
	wasm_waiting.clear();
	wasm_waiting_code.clear();
	wasm_waiting_met = 0;
}

// the core met a waiting block: true when that made its module, and the
// caller must then look the block up again (a refused module flushes)
static bool wasm_waiting_block_met(void) {
	if (++wasm_waiting_met < wasm_batch_meets) return false;
	wasm_batch_flush(nullptr);
	return true;
}

// the instruction bytes [start,end) become a wasm function. BLOCK, the
// block they translate, gets its table index now, or waits for a shared
// module; without a block (the link blocks) the index is returned
static uint32_t wasm_finalize(const uint8_t* start, const uint8_t* end, CacheBlockDynRec* block) {
	WasmBuf code;
	wasm_function(code, start, end);
	if (block && wasm_batch_size > 1) {
		block->wasm_idx = 0;
		block->cache.xstart = (uint8_t*)(uintptr_t)wasm_stub_idx;
		wasm_waiting.push_back(WasmWaiting{ block, (uint32_t)wasm_waiting_code.size(), (uint32_t)code.b.size() });
		wasm_waiting_code.insert(wasm_waiting_code.end(), code.b.begin(), code.b.end());
		block->wasm_wait = (uint32_t)wasm_waiting.size();
		wasm_blocks_made++;
		if (wasm_waiting.size() >= wasm_batch_size) wasm_batch_flush(block);
		if ((wasm_blocks_made & 1023) == 0) wasm_write_stats();
		return 0;
	}
	WasmBuf m;
	wasm_module(m, code, 1, false);
	if (wasm_live_modules >= wasm_max_live) {
		wasm_flush_blocks(block);
		wasm_write_stats();
	}
	int idx = wasm_instantiate(m, 1, nullptr);
	if (!idx) {
		// the browser's own ceiling came first (released modules are freed
		// by its garbage collector, not at once): flush and try once more
		wasm_flush_blocks(block);
		wasm_retries++;
		wasm_write_stats();
		idx = wasm_instantiate(m, 1, nullptr);
	}
	if (!idx) wasm_instantiate_failed(m);
	// the trail for the first blocks: their modules, and where they went
	if (wasm_blocks_made < 6) {
		char name[32];
		snprintf(name, sizeof(name), "jit%u.bin", (unsigned)wasm_blocks_made);
		FILE* f = fopen(name, "wb");
		if (f) { fwrite(m.b.data(), 1, m.b.size(), f); fclose(f); }
	}
	if (wasm_blocks_made < FURY_JIT_TRAIL_BLOCKS) {
		FILE* f = fopen("jit.txt", wasm_blocks_made ? "a" : "w");
		if (f) {
			fprintf(f, "block %u: table %d, %u bytes, %d long branches, body %u bytes\n",
				(unsigned)wasm_blocks_made, idx, (unsigned)m.b.size(),
				wasm_long_branches, (unsigned)(end - start));
			fclose(f);
		}
	}
	wasm_blocks_made++;
	wasm_module_made(1);
	if (block) {
		block->wasm_idx = (uint32_t)idx;
		block->wasm_batch = 0;
		block->cache.xstart = (uint8_t*)(uintptr_t)idx;
	}
	if ((wasm_blocks_made & 1023) == 0) wasm_write_stats();
	return (uint32_t)idx;
}

// called just before cache_closeblock: the body ends here
static void cache_block_before_close(void) {
	if (wasm_open_ifs) E_Exit("wasm dynrec: block closing with %d ifs open", wasm_open_ifs);
	wasm_closing_block = cache.block.active;
	wasm_body_end = cache.pos;
}

// called after cache_closeblock: the block's function, and xstart the table
// index that runcode and block links use
static void cache_block_closing(uint8_t* block_start, Bitu block_size) {
	(void)block_size;
	wasm_finalize(block_start, wasm_body_end, wasm_closing_block);
	wasm_reset_block_state();
}

// finalize a block generated outside the decoder (the link blocks)
static uint32_t wasm_finalize_raw(uint8_t* start, uint8_t* end) {
	uint32_t idx = wasm_finalize(start, end, nullptr);
	wasm_reset_block_state();
	return idx;
}

/* the numbers a test page may set before the emulator starts, as
   globalThis.FURY_JIT = { cap: live modules, hot: visits before translating,
   batch: blocks to a shared module, meets: or once waiting blocks were met
   this often } */
extern "C" int fury_jit_option(const char* name, int dflt);
extern "C" int fury_jit_browser(void);
#ifndef FURY_JIT_BATCH
#define FURY_JIT_BATCH 0
#endif
/* Chrome holds far more modules than Firefox (none refused up to 200,000,
   2026-12-03), at 11 to 17 KB of its memory each. */
#ifndef FURY_JIT_MAX_LIVE_CHROME
#define FURY_JIT_MAX_LIVE_CHROME 32768
#endif
static void wasm_configure(void) {
	wasm_browser = fury_jit_browser();
	wasm_max_live = (uint32_t)fury_jit_option("cap", wasm_browser == 1 ? FURY_JIT_MAX_LIVE_CHROME : FURY_JIT_MAX_LIVE);
	fury_hot_threshold = (uint32_t)fury_jit_option("hot", FURY_HOT_THRESHOLD);
	wasm_batch_size = (uint32_t)fury_jit_option("batch", FURY_JIT_BATCH);
	wasm_batch_meets = (uint32_t)fury_jit_option("meets", 512);
	// a waiting block's function for now: return to the core, which runs
	// the block's code in the normal core until its module is made
	uint8_t stub[8]; uint8_t* p = stub;
	*p++ = W_I32_CONST; *p++ = (uint8_t)BR_Normal; *p++ = W_RETURN;
	wasm_reset_block_state();
	wasm_stub_idx = wasm_finalize_raw(stub, p);
}

// enter a block: xstart is a table index
static BlockReturnDynRec fury_wasm_runcode(uint8_t* xstart) {
	typedef BlockReturnDynRec (*block_fn)(void);
	return ((block_fn)(uintptr_t)xstart)();
}
