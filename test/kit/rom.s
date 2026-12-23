| Tiny test ROMs for the test-run options (test/kit/run.sh). One source, MODE picks the ROM:
| 0 pass: ROMTEST_EXIT 0   1 fail: ROMTEST_EXIT 1   2 hang: no exit line
| 3 screen: green backdrop, prints READY, then waits for START on pad 1 and prints START
| 4 bench: BENCH lines, then ROMTEST_EXIT 0   5 freeze: unmapped VDP read
| 6 blank: 20 frames display off (red/blue backdrop), 20 frames display on (green only), then a white tile
| 7 divu: DIVU.W (incl. the overflow boundary n == d << 16) and DIVS.W cases; ROMTEST_EXIT 0 if result and CCR match, else 1
| 8 odd: word/long accesses to odd addresses for --odd-check, and legal byte ones; ROMTEST_EXIT 0
| 9 halt: KMod halt (VDP register 29) enters the debugger, then ROMTEST_EXIT 0
	.equ VDP_DATA, 0xC00000
	.equ VDP_CTRL, 0xC00004

	.org 0
	.long 0x00FFFE00, start
	.rept 62
	.long idle
	.endr

	.org 0x100
	.ascii "SEGA MEGA DRIVE "
	.ascii "(C)TEST 2026.DEC"
	.ascii "BLASTEM KIT TEST ROM                            "
	.ascii "BLASTEM KIT TEST ROM                            "
	.ascii "GM 00000000-00"
	.word 0
	.ascii "J               "
	.long 0, 0x1FFF, 0xFF0000, 0xFFFFFF
	.ascii "            "
	.ascii "            "
	.ascii "                                        "
	.ascii "JUE             "

	.org 0x200
start:
	move.w #0x2700, sr
	move.b 0xA10001, d0          | TMSS: write "SEGA" when the console has it
	andi.b #0x0F, d0
	beq.s 1f
	move.l #0x53454741, 0xA14000
1:	move.w #0x8004, VDP_CTRL     | mode 1
	move.w #0x8104, VDP_CTRL     | mode 5, display off
	move.w #0x8700, VDP_CTRL     | backdrop = color 0
	.if MODE == 0
	lea msg_pass, a0
	bsr.s print
	.elseif MODE == 1
	lea msg_fail, a0
	bsr.s print
	.elseif MODE == 3
	move.l #0xC0000000, VDP_CTRL | CRAM 0
	move.w #0x00E0, VDP_DATA     | green
	move.w #0x8144, VDP_CTRL     | display on
	move.b #0x40, 0xA10009       | pad 1: TH is an output
	lea msg_ready, a0
	bsr.s print
2:	move.b #0x00, 0xA10003       | TH low: START in bit 5
	nop
	nop
	move.b 0xA10003, d0
	btst #5, d0
	bne.s 2b
	lea msg_start, a0
	bsr.s print
	.elseif MODE == 4
	moveq #4, d2
3:	lea msg_bench, a0
	bsr.s print
	dbra d2, 3b
	lea msg_pass, a0
	bsr.s print
	.elseif MODE == 5
	move.w 0xC00020, d0
	.elseif MODE == 6
	moveq #19, d2
5:	moveq #0xE0-256, d1
	bsr wait_line
	move.l #0xC0000000, VDP_CTRL
	move.w #0x000E, VDP_DATA     | red from line 0xE0
	moveq #0x70, d1
	bsr wait_line
	move.l #0xC0000000, VDP_CTRL
	move.w #0x0E00, VDP_DATA     | blue from line 0x70
	dbra d2, 5b
	move.l #0xC0000000, VDP_CTRL
	move.w #0x00E0, VDP_DATA     | green
	move.w #0x8144, VDP_CTRL     | display on
	moveq #19, d2
6:	moveq #0xE0-256, d1
	bsr wait_line
	dbra d2, 6b
	move.w #0x8F02, VDP_CTRL     | autoincrement 2
	move.w #0x8230, VDP_CTRL     | plane A at 0xC000
	move.l #0xC0020000, VDP_CTRL | CRAM 1
	move.w #0x0EEE, VDP_DATA     | white
	move.l #0x40200000, VDP_CTRL | VRAM 0x20: tile 1
	moveq #15, d0
7:	move.w #0x1111, VDP_DATA
	dbra d0, 7b
	move.l #0x42940003, VDP_CTRL | VRAM 0xC294: plane A row 10, column 10
	move.w #1, VDP_DATA
	.elseif MODE == 7
	lea divu_tab, a1
	moveq #(divu_end-divu_tab)/16-1, d7
8:	movem.l (a1)+, d0-d3         | dividend, divisor, expected result, expected CCR
	move #0x1F, ccr
	divu.w d1, d0
	move sr, d4
	andi.w #0x1F, d4
	cmp.l d2, d0
	bne.s 9f
	cmp.w d3, d4
	bne.s 9f
	dbra d7, 8b
	lea divs_tab, a1
	moveq #(divs_end-divs_tab)/16-1, d7
7:	movem.l (a1)+, d0-d3
	move #0x1F, ccr
	divs.w d1, d0
	move sr, d4
	andi.w #0x1F, d4
	cmp.l d2, d0
	bne.s 9f
	cmp.w d3, d4
	bne.s 9f
	dbra d7, 7b
	lea msg_pass, a0
	bsr print
	bra.s idle
9:	lea msg_divu, a0
	bsr print
	lea msg_fail, a0
	bsr print
	.elseif MODE == 8
	lea 0xFF0101, a0
	move.b (a0), d0              | legal: bytes and MOVEP
	move.b d0, (a0)
	movep.l 0(a0), d0
	movep.w d0, 0(a0)
	move.w 0xFF0100, d0          | legal: even
	moveq #1, d2
odd_loop:                            | twice, reported once
	move.w (a0), d0              | read 16
	dbra d2, odd_loop
	move.w d0, 2(a0)             | write 16
	move.l (a0), d0              | read 32
	move.l d0, 4(a0)             | write 32
	move.l d0, -(a0)             | write 32, low word first
	lea 0xFF0101, a0
	movem.w d0-d1, (a0)          | write 16
	movem.l (a0), d0-d1          | read 32
	addq.w #1, (a0)              | read 16 (then the write)
	cmpm.w (a0)+, (a0)+          | read 16, twice
	move.b (a0)+, d0             | a0 even again: legal
	move.w (a0), d0
	move.l #odd_ret, 0xFF0200    | what the odd rts below pops: BlastEm's reads ignore bit 0
	lea 0xFF0301, a7
	bsr.s odd_sub                | write 32
	nop
odd_sub:
	lea 0xFF0201, a7
	rts                          | read 32
odd_ret:
	lea 0x00FFFE00, a7
	lea 0xFF0400, a1             | in RAM, where BlastEm's fetches ignore bit 0, so the odd PC can come back
	move.w #0x3039, (a1)+        | move.w 0xFF0101, d0 (PC odd: not reported)
	move.l #0xFF0101, (a1)+
	move.w #0x4EF9, (a1)+        | jmp odd_even
	move.l #odd_even, (a1)
	lea 0xFF0401, a1
	jmp (a1)                     | fetch
odd_even:
	lea msg_pass, a0
	bsr print
	.elseif MODE == 9
	move.w #0x9D00, VDP_CTRL
	lea msg_pass, a0
	bsr print
	.endif
idle:
	bra.s idle

| print the zero-terminated string at a0 as one KDEBUG message (VDP register 30)
print:
	move.w #0x9E00, d1
	move.b (a0)+, d1
	beq.s 4f
	move.w d1, VDP_CTRL
	bra.s print
4:	move.w #0x9E00, VDP_CTRL
	rts

	.if MODE == 6
| wait for the start of V counter line d1.b
wait_line:
	cmp.b 0xC00008, d1
	beq.s wait_line
1:	cmp.b 0xC00008, d1
	bne.s 1b
	rts
	.endif

	.if MODE == 7
divu_tab:                            | CCR set to 0x1F before: X stays, C is cleared; overflow: V and N set, Z clear (0x1A)
	.long 0x00010000, 1, 0x00010000, 0x1A
	.long 0x00020000, 2, 0x00020000, 0x1A
	.long 0xFFFF0000, 0xFFFF, 0xFFFF0000, 0x1A
	.long 0x80000000, 0x8000, 0x80000000, 0x1A
	.long 0x00010001, 1, 0x00010001, 0x1A
	.long 0x0000FFFF, 1, 0x0000FFFF, 0x18
	.long 0x0001FFFF, 2, 0x0001FFFF, 0x18
	.long 0xFFFEFFFF, 0xFFFF, 0xFFFEFFFF, 0x18
	.long 0x7FFF0000, 0x8000, 0x0000FFFE, 0x18
	.long 100, 7, 0x0002000E, 0x10
	.long 5, 10, 0x00050000, 0x14
	.long 0, 5, 0, 0x14
divu_end:
divs_tab:
	.long 0x00010000, 1, 0x00010000, 0x1A
	.long 100, 7, 0x0002000E, 0x10
	.long -100, 7, 0xFFFEFFF2, 0x18
	.long 0, 5, 0, 0x14
divs_end:
msg_divu:  .asciz "DIVU CASE FAILED"
	.endif
msg_pass:  .asciz "ROMTEST_EXIT 0"
msg_fail:  .asciz "ROMTEST_EXIT 1"
msg_ready: .asciz "READY"
msg_start: .asciz "START"
msg_bench: .asciz "BENCH total=1000 n=7"
	.align 2
	.org 0x1FFF
	.byte 0
