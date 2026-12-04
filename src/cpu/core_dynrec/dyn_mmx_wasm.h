// Direct Wasm SIMD emission for MMX operations.
static void wasm_simd(unsigned op) {
	cache_addb(0xfd); wasm_uleb(op);
}

static void wasm_mmx_load(unsigned reg) {
	if (reg == 8) wasm_get(WL_TMP); else wasm_addr(reg_mmx[reg]);
	wasm_simd(0x5d); wasm_memarg(3);
}

static void wasm_mmx_store(void) {
	wasm_simd(0x5b); wasm_memarg(3); cache_addb(0);
}

static bool wasm_mmx_register(Bitu op, Bitu rm, Bitu imm, bool memory = false) {
	unsigned dst = (rm >> 3) & 7, src = memory ? 8 : rm & 7;
	unsigned simd = 0;
	switch (op) {
		case 0x64: simd = 0x27; break; // pcmpgtb
		case 0x65: simd = 0x31; break; // pcmpgtw
		case 0x66: simd = 0x3b; break; // pcmpgtd
		case 0x74: simd = 0x23; break; // pcmpeqb
		case 0x75: simd = 0x2d; break; // pcmpeqw
		case 0x76: simd = 0x37; break; // pcmpeqd
		case 0xd5: simd = 0x95; break; // pmullw
		case 0xd8: simd = 0x73; break; // psubusb
		case 0xd9: simd = 0x93; break; // psubusw
		case 0xdb: simd = 0x4e; break; // pand
		case 0xdc: simd = 0x70; break; // paddusb
		case 0xdd: simd = 0x90; break; // paddusw
		case 0xeb: simd = 0x50; break; // por
		case 0xef: simd = 0x51; break; // pxor
		case 0xe8: simd = 0x72; break; // psubsb
		case 0xe9: simd = 0x92; break; // psubsw
		case 0xec: simd = 0x6f; break; // paddsb
		case 0xed: simd = 0x8f; break; // paddsw
		case 0xf5: simd = 0xba; break; // pmaddwd
		case 0xf8: simd = 0x71; break; // psubb
		case 0xf9: simd = 0x91; break; // psubw
		case 0xfa: simd = 0xb1; break; // psubd
		case 0xfc: simd = 0x6e; break; // paddb
		case 0xfd: simd = 0x8e; break; // paddw
		case 0xfe: simd = 0xae; break; // paddd
	}
	if (simd) {
		wasm_addr(reg_mmx[dst]);
		wasm_mmx_load(dst); wasm_mmx_load(src); wasm_simd(simd);
		wasm_mmx_store();
		return true;
	}
	if (op == 0xdf) {
		wasm_addr(reg_mmx[dst]);
		// Wasm andnot negates its second operand; MMX negates its first.
		wasm_mmx_load(src); wasm_mmx_load(dst); wasm_simd(0x4f);
		wasm_mmx_store();
		return true;
	}
	if (op == 0x6e) {
		wasm_addr(reg_mmx[dst]);
		if (memory) wasm_get(WL_TMP); else wasm_addr(&cpu_regs.regs[src].dword[0]);
		wasm_simd(0x5c); wasm_memarg(2);
		wasm_mmx_store();
		return true;
	}
	if (op == 0x7e) {
		if (memory) wasm_get(WL_TMP); else wasm_addr(&cpu_regs.regs[src].dword[0]);
		wasm_addr(reg_mmx[dst]); wasm_load32(); wasm_store32();
		return true;
	}
	if (op == 0x6f || op == 0x7f) {
		if (memory && op == 0x7f) wasm_get(WL_TMP);
		else wasm_addr(reg_mmx[op == 0x6f ? dst : src]);
		wasm_mmx_load(op == 0x6f ? src : dst); wasm_mmx_store();
		return true;
	}
	if (op == 0x63 || op == 0x67 || op == 0x6b) {
		wasm_addr(reg_mmx[dst]);
		wasm_mmx_load(dst); wasm_mmx_load(src); wasm_simd(0x0d);
		for (unsigned i = 0; i < 8; i++) cache_addb(i);
		for (unsigned i = 0; i < 8; i++) cache_addb(16 + i);
		wasm_i32_const(0); wasm_simd(0x0f);
		wasm_simd(op == 0x63 ? 0x65 : op == 0x67 ? 0x66 : 0x85);
		wasm_mmx_store();
		return true;
	}
	if (op == 0xe5) {
		wasm_addr(reg_mmx[dst]);
		wasm_mmx_load(dst); wasm_mmx_load(src); wasm_simd(0xbc);
		wasm_i32_const(16); wasm_simd(0xac);
		wasm_i32_const(0); wasm_simd(0x0f); wasm_simd(0x85);
		wasm_mmx_store();
		return true;
	}
	if ((op >= 0x60 && op <= 0x62) || (op >= 0x68 && op <= 0x6a)) {
		unsigned width = 1u << (op & 3), start = op >= 0x68 ? 4 : 0;
		wasm_addr(reg_mmx[dst]);
		wasm_mmx_load(dst); wasm_mmx_load(src); wasm_simd(0x0d);
		for (unsigned i = 0; i < 8; i++)
			cache_addb(start + (i / (2 * width)) * width + i % width + ((i / width) & 1) * 16);
		for (unsigned i = 0; i < 8; i++) cache_addb(8);
		wasm_mmx_store();
		return true;
	}
	if (op >= 0x71 && op <= 0x73) {
		if (memory) return false;
		unsigned bits = 16u << (op - 0x71);
		if (dst != 2 && dst != 6 && !(dst == 4 && op != 0x73)) return false;
		wasm_addr(reg_mmx[src]);
		if (imm >= bits && dst != 4) {
			wasm_i32_const(0); wasm_simd(0x0f);
		} else {
			wasm_mmx_load(src);
			// MMX saturates oversized shift counts; Wasm masks them.
			wasm_i32_const(imm >= bits ? bits - 1 : imm);
			wasm_simd(0x8b + (op - 0x71) * 0x20 + (dst == 6 ? 0 : dst == 4 ? 1 : 2));
		}
		wasm_mmx_store();
		return true;
	}
	return false;
}

#ifndef FURY_MMX_EMITTER_TEST
static bool wasm_mmx_memory(Bitu op, Bitu rm, Bitu imm, Bitu (*fn)(Bitu, PhysPt, Bitu)) {
	uint8_t* start = cache.pos;
	bool supported = wasm_mmx_register(op, rm, imm, true);
	cache.pos = start;
	if (!supported) return false;
	bool write = op == 0x7e || op == 0x7f;
	unsigned size = op == 0x6e || op == 0x7e ? 4 : 8;
	cache_addb(W_BLOCK); cache_addb(W_BLOCKTYPE_VOID);
	cache_addb(W_BLOCK); cache_addb(W_BLOCKTYPE_VOID);
	// Cross-page and special-memory accesses retain the checked helper.
	wasm_get(FC_ADDR); wasm_i32_const(0xfff); cache_addb(W_I32_AND);
	wasm_i32_const(0x1000 - size); cache_addb(0x4b);
	cache_addb(W_BR_IF); wasm_uleb(0);
	wasm_addr(write ? (const void*)paging.tlb.write : (const void*)paging.tlb.read);
	wasm_get(FC_ADDR); wasm_i32_const(12); cache_addb(W_I32_SHR_U);
	wasm_i32_const(2); cache_addb(W_I32_SHL); cache_addb(W_I32_ADD);
	wasm_load32(); wasm_tee(WL_TMP); cache_addb(W_I32_EQZ);
	cache_addb(W_BR_IF); wasm_uleb(0);
	wasm_get(WL_TMP); wasm_get(FC_ADDR); cache_addb(W_I32_ADD); wasm_set(WL_TMP);
	wasm_mmx_register(op, rm, imm, true);
	wasm_i32_const(0); wasm_set(FC_RETOP);
	cache_addb(W_BR); wasm_uleb(1);
	cache_addb(W_END);
	gen_load_param_imm(rm, 0); gen_load_param_reg(FC_ADDR, 1); gen_load_param_imm(imm, 2);
	gen_call_function_setup(fn, 3);
	cache_addb(W_END);
	return true;
}
#endif
