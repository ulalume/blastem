| Tiny test ROMs for the test-run options (test/kit/run.sh). One source, MODE picks the ROM:
| 0 pass: ROMTEST_EXIT 0   1 fail: ROMTEST_EXIT 1   2 hang: no exit line
| 3 screen: green backdrop, prints READY, then waits for START on pad 1 and prints START
| 4 bench: BENCH lines, then ROMTEST_EXIT 0   5 freeze: unmapped VDP read
| 6 blank: 20 frames display off (red/blue backdrop), 20 frames display on (green only), then a white tile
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

msg_pass:  .asciz "ROMTEST_EXIT 0"
msg_fail:  .asciz "ROMTEST_EXIT 1"
msg_ready: .asciz "READY"
msg_start: .asciz "START"
msg_bench: .asciz "BENCH total=1000 n=7"
	.align 2
	.org 0x1FFF
	.byte 0
