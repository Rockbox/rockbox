;             __________               __   ___.
;   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
;   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
;   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
;   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
;                     \/            \/     \/    \/            \/
;
; Copyright (C) 2026 Viktor Krapivin
;
; This program is free software; you can redistribute it and/or
; modify it under the terms of the GNU General Public License
; as published by the Free Software Foundation; either version 2
; of the License, or (at your option) any later version.
;
; This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
; KIND, either express or implied.
;
;
; Program P_COUNT pages of 4 * P_CHUNKS BCH codewords (2, 4 or 8 KiB for
; P_CHUNKS = 1, 2 or 4) on any chip enables. A chip is not polled after its
; 10h: the next page goes to the next chip while it programs, and a chip is
; polled (70h, status latch) only before it gets another page and, for every
; chip still programming, at the end. After a chip reports FAIL no further
; page is started.
;
; P_CEMASKS -> list of CE bits; P_ROWS -> list of pages; P_DMALIST -> list of
; contiguous data addresses; P_META -> list of 12-byte metadata addresses
; (10 bytes stored); P_TIMING = timing; P_CHUNKS (0xd28) = 2 KiB chunks per
; page, at least 1. ECCMODE/ECCCFG are the encode modes without/with
; metadata; HDRLEN/PARLEN the transmitted header/parity byte counts minus
; one. P_COUNT counts down the pages started (10h sent). P_BUSY: CE bits of
; chips still programming from an earlier run (polled like the others).
; Result r6: bits 7..0 the CE bits of the chips that reported FAIL, bit 27 a
; sequencer fault. Sequencer RAM: V_D7C CE bits of the chips programming,
; 0xd74 chunks of the page left to send.
;
; The order is that of Apple's WRITE program: a sector's data goes to the
; chip while the next sector is DMAed into the other buffer and encoded, and
; a page's last sector goes out while the next page's metadata is latched and
; its sector 0 DMAed and encoded; that encode and the last data transfer are
; waited for before the 10h, the chip enable switch and the next chip's status
; poll. The chip of a page is selected before its sector 0 is encoded, and its
; 80h and address go out while that encode runs. A buffer is DMAed into only
; after its transmission and its encode have finished. A page is sent as
; P_CHUNKS copies of one four-sector chunk; each chunk after the first starts
; a new 2 KiB DMA window.
;
; r7 != 0: the next page's sector 0 is prepared; r5 DMA source address of the
; sector DMAed last, r3 CE bit of the page, r6 FAIL CE bits (bit 27 sequencer
; fault), r0..r2 scratch.
    wr   [CS_IRQ], #0xff
    wr   [FMSS_C10], #1
    wr   [FMSS_C58], #4
    wr   [FMSS_C4C], #fault
    wr   [FMCTRL1], #0x33338e0
    wr   [FMC_STATUS], #0xff00ffe
    ld   r0, [P_TIMING]
    or   r0, r0, #0x801
    st   [FMC_CTRL0], r0            ; no chip selected
    movi r6, #0
    ld   r0, [P_BUSY]
    st   [V_D7C], r0                ; chips still programming from an earlier run
    ld   r0, [P_COUNT]
    bz   r0, drain
    wr   [0x038], #7               ; memory-to-controller DMA
    wr   [0x028], #0               ; page transfer setup
    wr   [FMC_18], #1               ; once per run
    movi r7, #0                     ; the first page: sector 0 not prepared yet
; ---- per page: select its chip; a chip still programming its previous page is polled first
page:
    ld   r0, [P_CEMASKS]
    ldi  r3, [r0]
    add  r0, r0, #4
    st   [P_CEMASKS], r0
    ld   r1, [P_TIMING]             ; select the chip, DMA path on
    or   r1, r1, #0x1000801
    shl  r0, r3, #1
    or   r1, r0
    st   [FMC_CTRL0], r1
    ld   r0, [V_D7C]
    and  r0, r3
    bz   r0, prepared               ; the chip is not programming
    wr   [FMC_CMD], #0x70           ; its previous page: wait for ready, keep FAIL
    wait 0
    wr   [FMC_STATUS], #2
    wr   [FMCTRL1], #0xca
    wait 12, arg=0x40, mask=0x40
    ld   r0, [0x04c], 1             ; NAND status FAIL
    wr   [FMCTRL1], #0x30020
    wr   [FMC_STATUS], #0x1800000
    ld   r1, [V_D7C]
    sub  r1, r3
    st   [V_D7C], r1                ; not programming any more
    bz   r0, prepared
    or   r6, r3
    bnz  r3, drain                  ; (r3 != 0: jump) FAIL: start no further page
prepared:
    bnz  r7, start                  ; sector 0 was prepared during the previous page
; The run's first page: metadata latched, sector 0 DMAed into buffer A, encode started.
    ld   r0, [P_DMALIST]
    ldi  r5, [r0]
    add  r0, r0, #4
    st   [P_DMALIST], r0
    st   [FMC_DMA_ADDR], r5
    ld   r1, [P_META]
    ldi  r0, [r1]
    add  r1, r1, #4
    st   [P_META], r1
    ldi  r1, [r0]
    st   [FMC_DATA0?], r1
    add  r0, r0, #4
    ldi  r1, [r0]
    st   [FMC_64], r1
    add  r0, r0, #4
    ldi  r1, [r0]
    st   [FMC_68], r1
    wr   [FMC_40], #0xc1
first_meta_busy:
    ld   r0, [FMC_40], 1
    bnz  r0, first_meta_busy
    wr   [FMC_DATA_SEL], #0x1       ; into buffer A
    wr   [FMC_DNUM], #0x1ff
    wr   [FMCTRL1], #0x2e0
    wait 2
    wr   [FMC_STATUS], #0x100000
    wr   [ECC_STATUS], #0x1ff
    wr   [FMC_1C], #0
    ld   r0, [P_ECCCFG]             ; with the ten metadata bytes
    st   [ECC_CTRL], r0
; ---- 80h and the address go out while sector 0 is encoded
start:
    wr   [FMC_CMD], #0x80
    wait 0
    wr   [FMC_STATUS], #2
    ld   r0, [P_ROWS]
    ldi  r2, [r0]
    add  r0, r0, #4
    st   [P_ROWS], r0
    shl  r1, r2, #16
    st   [FMC_ADDR0], r1
    shr  r1, r2, #16
    st   [FMC_ADDR1], r1
    wr   [FMC_ANUM], #4             ; column zero + three row bytes
    wr   [FMCTRL1], #1
    wait 1
    wr   [FMC_STATUS], #4
    wait 4                          ; sector 0 encoded (at once if prepared during the previous page)
    wr   [ECC_STATUS], #1
; Each sector is represented on flash as parity then data. Sector zero's
; parity FIFO additionally starts with the ten metadata bytes.
    ld   r0, [P_HDRLEN]
    st   [FMC_DNUM], r0
    wr   [FMC_DATA_SEL], #0x1000
    wr   [FMCTRL1], #0x34
    wait 3
    wr   [FMC_STATUS], #8
    ld   r0, [P_CHUNKS]
    st   [0xd74], r0                ; chunks left (sequencer RAM word, free in all programs)
; ---- chunk of sectors 4k..4k+3: sector 4k (buffer A) is encoded and its parity sent. Each
;      step sends the data of one sector while the next sector is DMAed into the other buffer
;      and encoded, then sends that sector's parity. Even sectors are in buffer A, odd ones in
;      buffer B.
chunk:
    add  r5, r5, #512               ; sector 4k out of A, 4k + 1 into B
    wr   [FMC_DATA_SEL], #0x102
    wr   [FMC_DNUM], #0x1ff
    wr   [FMCTRL1], #0x2e4
    wait 2                          ; next sector in buffer B
    wr   [FMC_STATUS], #0x100000
    wr   [ECC_STATUS], #0x1ff
    wr   [FMC_1C], #1
    ld   r0, [P_ECCMODE]
    st   [ECC_CTRL], r0
    wait 4                          ; encoded
    wr   [ECC_STATUS], #1
    ld   r1, [P_PARLEN]
    wait 3                          ; data of sector 4k sent
    wr   [FMC_STATUS], #8
    wr   [FMC_DATA_SEL], #0x2000    ; parity of buffer B
    st   [FMC_DNUM], r1
    wr   [FMCTRL1], #0x34
    wait 3
    wr   [FMC_STATUS], #8
    add  r5, r5, #512               ; sector 4k + 1 out of B, 4k + 2 into A
    wr   [FMC_DATA_SEL], #0x201
    wr   [FMC_DNUM], #0x1ff
    wr   [FMCTRL1], #0x2e4
    wait 2                          ; next sector in buffer A
    wr   [FMC_STATUS], #0x100000
    wr   [ECC_STATUS], #0x1ff
    wr   [FMC_1C], #0
    ld   r0, [P_ECCMODE]
    st   [ECC_CTRL], r0
    wait 4                          ; encoded
    wr   [ECC_STATUS], #1
    ld   r1, [P_PARLEN]
    wait 3                          ; data of sector 4k + 1 sent
    wr   [FMC_STATUS], #8
    wr   [FMC_DATA_SEL], #0x1000    ; parity of buffer A
    st   [FMC_DNUM], r1
    wr   [FMCTRL1], #0x34
    wait 3
    wr   [FMC_STATUS], #8
    add  r5, r5, #512               ; sector 4k + 2 out of A, 4k + 3 into B
    wr   [FMC_DATA_SEL], #0x102
    wr   [FMC_DNUM], #0x1ff
    wr   [FMCTRL1], #0x2e4
    wait 2                          ; next sector in buffer B
    wr   [FMC_STATUS], #0x100000
    wr   [ECC_STATUS], #0x1ff
    wr   [FMC_1C], #1
    ld   r0, [P_ECCMODE]
    st   [ECC_CTRL], r0
    wait 4                          ; encoded
    wr   [ECC_STATUS], #1
    ld   r1, [P_PARLEN]
    wait 3                          ; data of sector 4k + 2 sent
    wr   [FMC_STATUS], #8
    wr   [FMC_DATA_SEL], #0x2000    ; parity of buffer B
    st   [FMC_DNUM], r1
    wr   [FMCTRL1], #0x34
    wait 3
    wr   [FMC_STATUS], #8
    ld   r0, [0xd74]
    sub  r0, r0, #1
    st   [0xd74], r0
    bz   r0, last                   ; sector 4k + 3 is the page's last
    add  r5, r5, #512               ; sector 4k + 3 out of B, 4k + 4 into A
    st   [FMC_DMA_ADDR], r5         ; in the next 2 KiB DMA window
    wr   [FMC_DATA_SEL], #0x201
    wr   [FMC_DNUM], #0x1ff
    wr   [FMCTRL1], #0x2e4
    wait 2                          ; next sector in buffer A
    wr   [FMC_STATUS], #0x100000
    wr   [ECC_STATUS], #0x1ff
    wr   [FMC_1C], #0
    ld   r0, [P_ECCMODE]
    st   [ECC_CTRL], r0
    wait 4                          ; encoded
    wr   [ECC_STATUS], #1
    ld   r1, [P_PARLEN]
    wait 3                          ; data of sector 4k + 3 sent
    wr   [FMC_STATUS], #8
    wr   [FMC_DATA_SEL], #0x1000    ; parity of buffer A
    st   [FMC_DNUM], r1
    wr   [FMCTRL1], #0x34
    wait 3
    wr   [FMC_STATUS], #8
    bnz  r3, chunk                  ; (r3 != 0: jump)
; ---- the last sector (buffer B): with a further page to start, its sector 0 comes into
;      buffer A and is encoded meanwhile; the encode and the transfer are waited for before
;      the 10h
last:
    ld   r0, [P_COUNT]
    sub  r0, r0, #1
    bz   r0, last_only              ; this is the last page
    ld   r0, [P_DMALIST]
    ldi  r5, [r0]
    add  r0, r0, #4
    st   [P_DMALIST], r0
    st   [FMC_DMA_ADDR], r5
    wr   [FMC_DATA_SEL], #0x201     ; buffer B to the chip, DMA into buffer A
    wr   [FMC_DNUM], #0x1ff
    wr   [FMCTRL1], #0x2e4
    ld   r1, [P_META]               ; the next page's metadata
    ldi  r0, [r1]
    add  r1, r1, #4
    st   [P_META], r1
    ldi  r1, [r0]
    st   [FMC_DATA0?], r1
    add  r0, r0, #4
    ldi  r1, [r0]
    st   [FMC_64], r1
    add  r0, r0, #4
    ldi  r1, [r0]
    st   [FMC_68], r1
    wr   [FMC_40], #0xc1
next_meta_busy:
    ld   r0, [FMC_40], 1
    bnz  r0, next_meta_busy
    wait 2                          ; next page's sector 0 in buffer A
    wr   [FMC_STATUS], #0x100000
    wr   [ECC_STATUS], #0x1ff
    wr   [FMC_1C], #0
    ld   r0, [P_ECCCFG]
    st   [ECC_CTRL], r0
    wait 4                          ; encoded
    wr   [ECC_STATUS], #1
    wait 3                          ; data of the last sector sent
    wr   [FMC_STATUS], #8
    movi r7, #1                     ; then on to that page, its sector 0 prepared
    bnz  r7, program
last_only:
    ld   r0, [FMC_CTRL0], 0xfeffffff
    st   [FMC_CTRL0], r0            ; DMA path off
    wr   [FMC_DATA_SEL], #0x200     ; buffer B to the chip
    wr   [FMC_DNUM], #0x1ff
    wr   [FMCTRL1], #0xe4
    wait 3
    wr   [FMC_STATUS], #8
    movi r7, #0
program:
    wr   [FMC_CMD], #0x10
    wait 0
    wr   [FMC_STATUS], #2
; The chip programs now: count the page
    ld   r1, [V_D7C]
    or   r1, r3
    st   [V_D7C], r1
    ld   r0, [P_COUNT]
    sub  r0, r0, #1
    st   [P_COUNT], r0
    bnz  r7, page                   ; a further page was prepared

; Poll every chip still programming, CE0 first.
drain:
    movi r3, #1
    movi r7, #8
drain_ce:
    ld   r0, [V_D7C]
    and  r0, r3
    bz   r0, drain_next
    ld   r1, [P_TIMING]
    or   r1, r1, #0x801
    shl  r0, r3, #1
    or   r1, r0
    st   [FMC_CTRL0], r1
    wr   [FMC_CMD], #0x70
    wait 0
    wr   [FMC_STATUS], #2
    wr   [FMCTRL1], #0xca
    wait 12, arg=0x40, mask=0x40
    ld   r0, [0x04c], 1             ; NAND status FAIL
    wr   [FMCTRL1], #0x30020
    wr   [FMC_STATUS], #0x1800000
    ld   r1, [V_D7C]
    sub  r1, r3
    st   [V_D7C], r1
    bz   r0, drain_next
    or   r6, r3
drain_next:
    shl  r3, r3, #1
    sub  r7, r7, #1
    bnz  r7, drain_ce
done:
    ld   r0, [FMC_CTRL0], 0xfefffe01
    st   [FMC_CTRL0], r0
    end
fault:
    wr   [FMSS_C50], #1
    ld   r0, [FMC_CTRL0], 0xfefffe01
    st   [FMC_CTRL0], r0
    movi r6, #0x8000000             ; controller fault, never NAND FAIL
    end
