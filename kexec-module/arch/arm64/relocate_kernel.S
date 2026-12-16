/*
 * Chapter 23 phase D variant (real route, built from the C9 tree).
 *   - Only the tail after MARKV changed: the C7 MARKX block and the PS_HOLD
 *     exit are gone.  The relocator now ends like the B84 baseline:
 *     x0..x3 = 0, br x17 (purgatory entry, then the second image).
 *   - Everything before MARKV is the C9 code (MARKL, cbz x6 checkpoint,
 *     copy loop with head check, MARKR, C5 result block at +0xD40).
 *   - Name clash fixed in the phase D documents: the C5 result block at
 *     pmsg +0xD40 and the purgatory pre-verify block at +0xA00 both carry
 *     the magic "XZSMRKV0".  They are told apart by address only.
 * kexec for arm64
 *
 * Copyright (C) Linaro.
 * Copyright (C) Huawei Futurewei Technologies.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * Chapter 23 phase C8 diagnostic variant (entry marker MARKL added to C7).
 *   - MARKL at pmsg +0xDC0 (magic XZSMRKL0, word1 = count 1, word2 = x17,
 *     word3 = tag 0x20), written before the copy loop.  Nothing else changed:
 *     MARKR, MARKV, MARKX and the PS_HOLD exit are the C7 code.
 *
 * Chapter 23 phase C7 diagnostic variant (PS_HOLD exit).
 *
 * Differences from the C5 variant (relocate_kernel.S in
 * ../c5-return-variant/tree): only the tail after MARKV changed.
 *   - MARKX at pmsg +0xD80 (magic XZSMRKX0, word1 = MARKV result, tag 0x24).
 *   - The C5 PSCI SYSTEM_RESET smc is replaced by the PS_HOLD release of
 *     do_msm_restart(): restart_reason, scm_disable_sdi, halt_spmi, SCM
 *     deassert PS_HOLD, then the fall-through 32-bit store to 0x004AB000.
 *
 * C5 base (relocate_kernel-phaseB-civac.S differences, still valid):
 *   - No branch back to the old kernel after the copy.  Nothing in the old
 *     kernel or in the module (br x22, printk, emergency_restart, idmap,
 *     saved TTBR0/TCR) is needed after the copy.
 *   - During the copy loop, the first page of each of the four segments
 *     (dest 0x80080000, 0x80090000, 0x80156000, 0x801C2000) is compared
 *     with its own source page (the image kexec actually loaded) while the
 *     source page is still valid.  x24 = match bits, x25 = checked bits
 *     (bit k = segment k).
 *   - After MARKR (unchanged, +0x800), MARKV is written to pmsg +0xD40:
 *       word0 magic "XZSMRKV0", word1 result = checked<<8 | match,
 *       word2 kimage start, word3 tag 0x23, word4 checksum, word5..7 zero.
 *     Each store is preceded by dc civac and followed by dc cvac + dsb.
 *   - The entry checkpoint (cbz x6) is kept unchanged.
 */

#include <linux/linkage.h>

#include <asm/assembler.h>
#include "kexec_arch_compat.h"
#include <asm/sysreg.h>

/* Linux v4.9 assembler helpers absent from Sony's 3.18 tree. */
	.macro kexec_raw_dcache_line_size, reg, tmp
	mrs	\tmp, ctr_el0
	ubfm	\tmp, \tmp, #16, #19
	mov	\reg, #4
	lsl	\reg, \reg, \tmp
	.endm

	.macro kexec_copy_page dest:req src:req t1:req t2:req t3:req t4:req t5:req t6:req t7:req t8:req
9998:	ldp	\t1, \t2, [\src]
	ldp	\t3, \t4, [\src, #16]
	ldp	\t5, \t6, [\src, #32]
	ldp	\t7, \t8, [\src, #48]
	add	\src, \src, #64
	stnp	\t1, \t2, [\dest]
	stnp	\t3, \t4, [\dest, #16]
	stnp	\t5, \t6, [\dest, #32]
	stnp	\t7, \t8, [\dest, #48]
	add	\dest, \dest, #64
	tst	\src, #(KEXEC_PAGE_SIZE - 1)
	b.ne	9998b
	.endm

/*
 * arm64_relocate_new_kernel - Put a 2nd stage image in place and boot it.
 *
 * The memory that the old kernel occupies may be overwritten when coping the
 * new image to its final location.  To assure that the
 * arm64_relocate_new_kernel routine which does that copy is not overwritten,
 * all code and data needed by arm64_relocate_new_kernel must be between the
 * symbols arm64_relocate_new_kernel and arm64_relocate_new_kernel_end.  The
 * machine_kexec() routine will copy arm64_relocate_new_kernel to the kexec
 * control_code_page, a special page which has been set up to be preserved
 * during the copy operation.
 */
ENTRY(arm64_relocate_new_kernel)

	/*
	 * C9 MARKL (moved above the entry checkpoint).  Same record as C8:
	 * 64 B block at 0xA7FFFDC0 (pmsg +0xDC0), magic "XZSMRKL0", word1 =
	 * count 1, word2 = kimage start, word3 = tag 0x20, word4 = magic ^ w1 ^
	 * w2 ^ w3 ^ salt.  It runs before "cbz x6" so the control path (x6 != 0)
	 * writes it too.  x15 and x17 are not set yet at this point, so word2
	 * is taken from x1 (kimage start at entry, the value C8 copies to x17)
	 * and the cache-line stride is 64 B (the block is one aligned line).
	 * Written registers: x3, x4, x8, x9, x10, x12, x20, x21 only.  x0, x1,
	 * x6 and x11 are preserved for the checkpoint return path.
	 */
	movz	x8, #0xFDC0
	movk	x8, #0xA7FF, lsl #16
	movz	x10, #0x5A58			/* "XZ" */
	movk	x10, #0x4D53, lsl #16		/* "SM" */
	movk	x10, #0x4B52, lsl #32		/* "RK" */
	movk	x10, #0x304C, lsl #48		/* "L0" */
	movz	x12, #1				/* word1 = count */
	movz	x9, #0x20			/* word3 = tag */
	movz	x3, #0xA5A5
	movk	x3, #0xA5A5, lsl #16
	movk	x3, #0xA5A5, lsl #32
	movk	x3, #0xA5A5, lsl #48
	eor	x4, x10, x12
	eor	x4, x4, x1
	eor	x4, x4, x9
	eor	x4, x4, x3
	mov	x21, x8
	add	x20, x8, #64
10:	dc	civac, x21
	add	x21, x21, #64
	cmp	x21, x20
	b.lo	10b
	dsb	sy
	str	x10, [x8]
	str	x12, [x8, #8]
	str	x1, [x8, #16]
	str	x9, [x8, #24]
	str	x4, [x8, #32]
	str	xzr, [x8, #40]
	str	xzr, [x8, #48]
	str	xzr, [x8, #56]
	mov	x21, x8
	add	x20, x8, #64
11:	dc	cvac, x21
	add	x21, x21, #64
	cmp	x21, x20
	b.lo	11b
	dsb	sy
	/*
	 * Diagnostic-only reversible checkpoint (relocator entry).  Unchanged
	 * from the phase B variants.
	 */
	cbz	x6, 0f
	msr	sctlr_el1, x11
	isb
	br	x6
0:

	/* Setup the list loop variables. */
	mov	x17, x1				/* x17 = kimage_start */
	mov	x16, x0				/* x16 = kimage_head */
	kexec_raw_dcache_line_size x15, x0	/* x15 = dcache line size */
	mov	x14, xzr			/* x14 = entry ptr */
	mov	x13, xzr			/* x13 = copy dest */
	mov	x24, xzr			/* C5: segment head match bits */
	mov	x25, xzr			/* C5: segment head checked bits */


	/* Clear the sctlr_el2 flags. */
	mrs	x0, CurrentEL
	cmp	x0, #KEXEC_CURRENTEL_EL2
	b.ne	1f
	mrs	x0, sctlr_el2
	ldr	x1, =KEXEC_SCTLR_ELX_FLAGS
	bic	x0, x0, x1
	msr	sctlr_el2, x0
	isb
1:

	/* Check if the new image needs relocation. */
	tbnz	x16, IND_DONE_BIT, .Ldone

.Lloop:
	and	x12, x16, KEXEC_PAGE_MASK	/* x12 = addr */

	/* Test the entry flags. */
.Ltest_source:
	tbz	x16, IND_SOURCE_BIT, .Ltest_indirection

	/* Invalidate dest page to PoC. */
	mov     x0, x13
	add     x20, x0, #KEXEC_PAGE_SIZE
	sub     x1, x15, #1
	bic     x0, x0, x1
2:	dc      ivac, x0
	add     x0, x0, x15
	cmp     x0, x20
	b.lo    2b
	dsb     sy

	mov x20, x13
	mov x21, x12
	kexec_copy_page x20, x21, x0, x1, x2, x3, x4, x5, x6, x7

	/*
	 * C5 head check.  x13 = dest page start, x12 = source page start
	 * (both still valid here).  Only the four segment-start pages are
	 * compared.  A page that is not a segment start leaves x24/x25 alone.
	 */
	ldr	x4, =0x80080000
	cmp	x13, x4
	b.eq	.Lhead_seg0
	ldr	x4, =0x80090000
	cmp	x13, x4
	b.eq	.Lhead_seg1
	ldr	x4, =0x80156000
	cmp	x13, x4
	b.eq	.Lhead_seg2
	ldr	x4, =0x801C2000
	cmp	x13, x4
	b.eq	.Lhead_seg3
	b	.Lhead_none
.Lhead_seg0:
	mov	x5, #1
	b	.Lhead_cmp
.Lhead_seg1:
	mov	x5, #2
	b	.Lhead_cmp
.Lhead_seg2:
	mov	x5, #4
	b	.Lhead_cmp
.Lhead_seg3:
	mov	x5, #8
.Lhead_cmp:
	ldp	x0, x1, [x12]
	ldp	x2, x3, [x13]
	eor	x0, x0, x2
	eor	x1, x1, x3
	orr	x0, x0, x1
	orr	x25, x25, x5
	cbnz	x0, .Lhead_none
	orr	x24, x24, x5
.Lhead_none:

	/* dest += PAGE_SIZE */
	add	x13, x13, KEXEC_PAGE_SIZE
	b	.Lnext

.Ltest_indirection:
	tbz	x16, IND_INDIRECTION_BIT, .Ltest_destination

	/* ptr = addr */
	mov	x14, x12
	b	.Lnext

.Ltest_destination:
	tbz	x16, IND_DESTINATION_BIT, .Lnext

	/* dest = addr */
	mov	x13, x12

.Lnext:
	/* entry = *ptr++ */
	ldr	x16, [x14], #8

	/* while (!(entry & DONE)) */
	tbz	x16, IND_DONE_BIT, .Lloop

.Ldone:
	/* wait for writes from copy_page to finish */
	dsb	nsh
	ic	iallu
	dsb	nsh
	isb

	/*
	 * MARKR (unchanged from the chapter 23 B variant): 64 B block at
	 * 0xA7FFF800 with the el tag 0x21, stale lines discarded first and
	 * cleaned after the stores.
	 */
	movz	x14, #0xF800
	movk	x14, #0xA7FF, lsl #16
	movz	x9, #0x21
	movz	x10, #0x5A58			/* "XZ" */
	movk	x10, #0x4D53, lsl #16		/* "SM" */
	movk	x10, #0x4B52, lsl #32		/* "RK" */
	movk	x10, #0x3052, lsl #48		/* "R0" */
	movz	x13, #0xA5A5
	movk	x13, #0xA5A5, lsl #16
	movk	x13, #0xA5A5, lsl #32
	movk	x13, #0xA5A5, lsl #48
	eor	x12, x17, x10
	eor	x12, x12, x9
	eor	x12, x12, x13
	mov	x21, x14
	add	x20, x14, #64
4:	dc	civac, x21
	add	x21, x21, x15
	cmp	x21, x20
	b.lo	4b
	dsb	sy
	str	x10, [x14]
	str	xzr, [x14, #8]
	str	x17, [x14, #16]
	str	x9, [x14, #24]
	str	x12, [x14, #32]
	str	xzr, [x14, #40]
	str	xzr, [x14, #48]
	str	xzr, [x14, #56]
	mov	x21, x14
	add	x20, x14, #64
1:	dc	cvac, x21
	add	x21, x21, x15
	cmp	x21, x20
	b.lo	1b
	dsb	sy

	/*
	 * C5 MARKV: 64 B block at 0xA7FFFD40 (pmsg +0xD40).  Written only
	 * after MARKR is clean.  x24/x25 are the head-check results.
	 */
	movz	x14, #0xFD40
	movk	x14, #0xA7FF, lsl #16
	movz	x10, #0x5A58			/* "XZ" */
	movk	x10, #0x4D53, lsl #16		/* "SM" */
	movk	x10, #0x4B52, lsl #32		/* "RK" */
	movk	x10, #0x3056, lsl #48		/* "V0" */
	movz	x9, #0x23
	lsl	x12, x25, #8			/* checked << 8 */
	orr	x12, x12, x24			/* | match */
	movz	x13, #0xA5A5
	movk	x13, #0xA5A5, lsl #16
	movk	x13, #0xA5A5, lsl #32
	movk	x13, #0xA5A5, lsl #48
	eor	x4, x10, x12
	eor	x4, x4, x17
	eor	x4, x4, x9
	eor	x4, x4, x13
	mov	x21, x14
	add	x20, x14, #64
5:	dc	civac, x21
	add	x21, x21, x15
	cmp	x21, x20
	b.lo	5b
	dsb	sy
	str	x10, [x14]
	str	x12, [x14, #8]
	str	x17, [x14, #16]
	str	x9, [x14, #24]
	str	x4, [x14, #32]
	str	xzr, [x14, #40]
	str	xzr, [x14, #48]
	str	xzr, [x14, #56]
	mov	x21, x14
	add	x20, x14, #64
6:	dc	cvac, x21
	add	x21, x21, x15
	cmp	x21, x20
	b.lo	6b
	dsb	sy

	/*
	 * Chapter 23 phase D: real route.  The C7 MARKX block and the PS_HOLD
	 * exit are removed.  Control leaves the relocator the same way the B84
	 * baseline does (relocate_kernel-b84-pmsg21-baseline.S): x0..x3 = 0 and
	 * br x17.  x17 (kimage_start) is not written after MARKR, so it still
	 * holds the purgatory entry address here.
	 */
	mov	x0, xzr
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x17


ENDPROC(arm64_relocate_new_kernel)

.ltorg

.align 3	/* To keep the 64-bit values below naturally aligned. */

.Lcopy_end:
.org	KEXEC_CONTROL_PAGE_SIZE

/*
 * arm64_relocate_new_kernel_size - Number of bytes to copy to the
 * control_code_page.
 */
.globl arm64_relocate_new_kernel_size
arm64_relocate_new_kernel_size:
	.quad	.Lcopy_end - arm64_relocate_new_kernel
