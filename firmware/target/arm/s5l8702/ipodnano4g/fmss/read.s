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
; Read pages from P_ROWS/P_CEMASKS into the DMA list; advance parameter pointers.
; Pages are transferred in order. A page has 4 * P_CHUNKS sectors of 512 bytes,
; read as P_CHUNKS chunks of 2 KiB, each with its own DMA destination from
; P_DMALIST and its own status word (P_CHUNKS = 1, 2 or 4: 2, 4 or 8 KiB pages).
; Sector transfers alternate buffers A/B to overlap NAND transfers with ECC and
; DMA. Sector 0 includes 10 metadata bytes. The READ (00h - address - 30h) of
; the next page is issued before the current page is transferred when the next
; page is on another chip enable, so that chip loads its page while this one is
; read out; V_D7C holds its CE mask until it becomes the current page (0: not
; issued ahead). A chip is only addressed while no other chip is transferring
; data.
;
; Pipelined in the order of Apple's READ program: the decode of a page's last
; sector (buffer B) is started when its data has arrived, and the next page's
; READ is issued meanwhile. When the next page was issued ahead on another chip
; enable, that chip is also polled (70h, status latch, release) and its sector 0
; transfer into buffer A started before the previous page is finished; when it
; is issued only now (same chip enable), the previous page is finished before
; the poll. V_D40 != 0 marks the pending decode. The finished page's status
; word, metadata and data are delivered as in read.s.
;
; The sector stages of one chunk are written out once: sector 0 (with the
; metadata and the first DMA destination) before the loop, then per chunk the
; stages that decode its sectors 1..3 and the next chunk's sector 0, which
; first stores the chunk's status word and fetches the next DMA destination.
; The last chunk leaves the loop before its sector 3, the page's last sector.
;
; r7: pages left to issue; r6: FMC_CTRL0 until completion, then status summary;
; r5: four packed sector statuses; r4: CE mask of the current page; r0..r3: scratch;
; sequencer RAM 0xd74 (V_CHUNKS): chunks of the current page not yet finished.
; Result bits: 30 uncorrectable, 29 erased, 0..16 corrected-bit counts,
; 27 sequencer fault. Each page returns 12 metadata bytes, padded with 0xff.
; Optional sector status: 0xff uncorrectable, 0xfe erased, else corrected bits.
; Four statuses per u32, first sector in the most significant byte.
;
    wr   [CS_IRQ], #0xff               ; clear sequencer interrupts
    wr   [FMSS_C10], #0x1              ; sequencer enable
    wr   [FMSS_C58], #0x4              ; event timeout scale
    wr   [FMSS_C4C], #fault            ; fault vector: byte offset of 'fault' below
    wr   [FMCTRL1], #0x33338e0         ; transfer engine idle setup
    wr   [FMC_STATUS], #0xff00ffe      ; clear FMC status
    wr   [0x81c], #0x1                 ; reset the decode result ring (read and write slot)
; r6 = FMC_CTRL0 image for the whole run; only its chip-enable bits change per page
    ld   r6, [P_TIMING], 0xffffffff    ; timing fields 30:28 / 18:16 / 14:12 (computed by the CPU)
    or   r6, r6, #0x1000801            ; + DMA path, no chip selected
    st   [FMC_CTRL0], r6               ; (bit 24 = DMA path, bits 11 and 0 always set)
    wr   [V_D3C], #0x0                 ; V_SUM = 0 (summary of all pages)
    wr   [V_D7C], #0x0                 ; no page issued ahead
    wr   [V_D40], #0x0                 ; no last-sector decode pending
    ld   r7, [P_COUNT], 0xffffffff     ; r7 = pages left to issue
; ---- per page: the current page was issued ahead (V_D7C), or fetch and issue it now
page:
    ld   r4, [V_D7C], 0xffffffff       ; r4 = CE mask of a page issued ahead
    bnz  r4, issued
    bz   r7, finish                    ; no pages left (also P_COUNT = 0)
    ld   r0, [P_CEMASKS], 0xffffffff   ; r4 = *P_CEMASKS++ (1 << chip)
    ldi  r4, [r0]
    add  r0, r0, #0x4
    st   [P_CEMASKS], r0
    mov  r2, r4                        ; issue it on chip r2
    bnz  r6, issue                     ; (r6 != 0: jump) -> issue, then back to 'issued'
; ---- the next page: issue it ahead if it is on another chip enable, else leave it in the lists
issued:
    wr   [V_D7C], #0x0
    bz   r7, select                    ; no further page
    ld   r0, [P_CEMASKS], 0xffffffff   ; r2 = *P_CEMASKS (next page's chip)
    ldi  r2, [r0]
    mov  r1, r2
    sub  r1, r4                        ; r1 = 0: same chip as the current page
    bz   r1, select
    add  r0, r0, #0x4                  ; P_CEMASKS++
    st   [P_CEMASKS], r0
    st   [V_D7C], r2                   ; the next page is issued ahead
; ---- issue the page of chip r2: r1 = *P_ROWS++, 5 address cycles, 00h - address - 30h
issue:
    ld   r0, [P_ROWS], 0xffffffff      ; r1 = *P_ROWS++ (page within the chip)
    ldi  r1, [r0]
    add  r0, r0, #0x4
    st   [P_ROWS], r0
    sub  r7, r7, #0x1                  ; count this page
; ---- 5 address cycles: 2 column bytes (0) + 3 row bytes (row = block * 128 + page), select the chip
    wr   [FMC_ANUM], #0x4              ; 5 address cycles
    shl  r0, r1, #0x10                 ; cycles 1..4 = column lo, column hi, row b7..0, row b15..8
    st   [FMC_ADDR0], r0               ; column 0, row bits 15..0
    shr  r0, r1, #0x10                 ; cycle 5 = row b23..16
    st   [FMC_ADDR1], r0               ; row bits 23..16
    shl  r0, r2, #0x1                  ; CE n select = FMC_CTRL0 bit (n + 1)
    and  r6, r6, #0xfffffe01           ; clear CE bits 8..1, keep timing / DMA path
    or   r6, r0
    st   [FMC_CTRL0], r6               ; select the chip
; ---- 00h - address - 30h: the chip loads the page into its page register (busy for tR);
;      each step: start it, wait for its event, clear the event's FMC_STATUS bit
    wr   [FMC_CMD], #0x0               ; READ (00h)
    wait 0                             ; command sent
    wr   [FMC_STATUS], #0x2
    wr   [FMCTRL1], #0x1               ; send the 5 address cycles
    wait 1                             ; address sent
    wr   [FMC_STATUS], #0x4
    wr   [FMC_CMD], #0x30              ; READ confirm (30h): the chip loads the page
    wait 0                             ; command sent
    wr   [FMC_STATUS], #0x2
    mov  r0, r2
    sub  r0, r4                        ; r0 = 0: this was the current page
    bnz  r0, select                    ; a page issued ahead goes on to 'select'
; The current page was issued only now (the run's first page, or on the previous page's chip): the
; previous page is finished before this chip is polled, as Apple's READ orders the same-CE case
    ld   r0, [V_D40], 0xffffffff
    bz   r0, issued                    ; nothing pending: look ahead
; ---- the last sector of the previous page: its decode was started at the end of that page
    wait 4                             ; decoder done
    wr   [ECC_STATUS], #0x1            ; acknowledge the decoder (write 1 to clear)
; classify the last sector: r2 = ECC_RESULT | (ECC_STATUS & 0x40): b0 uncorrectable, b6 erased, b20..16 count;
;   r0 = status byte 0xff / 0xfe / count, r3 = summary bit b30 / b29 / 1 << count
    ld   r2, [ECC_RESULT], 0xffffffff  ; b0 uncorrectable, b20..16 corrected bits
    ld   r1, [ECC_STATUS], 0x40        ; b6: the sector is all 0xff (erased)
    or   r2, r1                        ; r2 = decode result of the last sector
    and  r1, r2, #0x1                  ; b0: uncorrectable?
    bz   r1, q7_ok
    movi r0, #0xff                     ; status byte: uncorrectable
    movi r3, #0x40000000               ; summary: some sector uncorrectable
    bnz  r1, q7_byte                   ; (r1 != 0 here: unconditional jump)
q7_ok:
    and  r1, r2, #0x40                 ; b6: erased?
    bz   r1, q7_corr
    movi r3, #0x20000000               ; summary: some sector erased (r0 is set to 0xfe below)
    bnz  r1, q7_byte                   ; (r1 != 0: jump)
q7_corr:
    shr  r0, r2, #0x10                 ; ECC_RESULT b20..16
    and  r0, r0, #0x1f                 ; status byte: corrected bits
    movi r3, #0x1
    shl  r3, r0                        ; summary: bit n = some sector had n corrections
q7_byte:
    and  r1, r2, #0x40                 ; erased overrides the byte chosen above
    bz   r1, q7_add
    movi r0, #0xfe                     ; status byte: erased (also if uncorrectable)
q7_add:
    shl  r5, r5, #0x8                  ; r5 = (r5 << 8) | status byte:
    or   r5, r0                        ; append to this group's status word
    ld   r1, [V_D3C], 0xffffffff       ; V_SUM is kept in sequencer RAM, not in a register
    or   r1, r3
    st   [V_D3C], r1                   ; V_SUM |= summary bit
    ld   r1, [P_STATS], 0xffffffff     ; histogram (optional): r1 = &histogram[0], 0 = none
    bz   r1, q7_done
    and  r0, r2, #0x1
    bz   r0, q7_hcorr
    add  r1, r1, #0x44                 ; entry 17 (byte offset 0x44): uncorrectable sectors
    bnz  r1, q7_inc                    ; (r1 != 0: jump)
q7_hcorr:
    shr  r0, r2, #0xe                  ; count (b20..16) >> 14 = count * 4 in b6..2
    and  r0, r0, #0x7c                 ; entry n (offset 4n): sectors with n corrections
    add  r1, r0                        ; r1 = &histogram[n]
q7_inc:
    ldi  r0, [r1]                      ; histogram[entry] += 1 (system memory)
    add  r0, r0, #0x1
    sti  [r1], r0
q7_done:
    wr   [FMC_5C], #0x200              ; last DMA of the page
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMCTRL1], #0x180             ; DMA the last sector out
    ld   r0, [P_ECCBUF], 0xffffffff    ; status bytes of 4 sectors -> *P_ECCBUF++ (optional)
    bz   r0, q7_st                     ; P_ECCBUF = 0: no status bytes wanted
    sti  [r0], r5
    add  r0, r0, #0x4
    st   [P_ECCBUF], r0
q7_st:
    wait 2                             ; DMA done
    wr   [FMC_STATUS], #0x100000
    wr   [V_D40], #0x0                 ; no last-sector decode pending
    bnz  r6, issued                    ; (r6 != 0: jump) then look ahead
; ---- select the current page's chip again
select:
    shl  r0, r4, #0x1                  ; CE n select = FMC_CTRL0 bit (n + 1)
    and  r6, r6, #0xfffffe01
    or   r6, r0
; ---- wait for ready: 70h, then the controller polls the status byte (FMCTRL1 0xca)
    st   [FMC_CTRL0], r6               ; select the current page's chip
    wr   [FMC_CMD], #0x70              ; READ STATUS (70h)
    wait 0                             ; command sent
    wr   [FMC_STATUS], #0x2
    wr   [FMCTRL1], #0xca              ; poll the status byte ...
    wait 12, arg=0x40, mask=0x40       ; ... until bit 6 (ready) is set
    wr   [FMCTRL1], #0x10020           ; release the status latch (READ status release)
    wr   [FMC_STATUS], #0x1800000      ; clear status bits 23 + 24 after the ready poll (w1c; as original)
    wr   [FMC_CMD], #0x0               ; back to data output (00h)
    wait 0                             ; command sent
    wr   [FMC_STATUS], #0x2
; ---- sector 0: 10 meta bytes + parity into parity buffer A, then 512 data bytes into data buffer A
    ld   r0, [P_SPARELEN], 0xffffffff  ; = P_HDRLEN (same word, +0xd34)
    st   [FMC_DNUM], r0                ; meta + parity bytes - 1
    wr   [FMC_58], #0x10               ; into parity buffer A
    wr   [FMCTRL1], #0x12              ; read meta + parity of sector 0
    wait 3                             ; transferred
    wr   [FMC_STATUS], #0x8
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMC_58], #0x1                ; into data buffer A
    wr   [FMCTRL1], #0x42              ; read data of sector 0
    ld   r0, [V_D40], 0xffffffff       ; the last sector of the previous page pending?
    bz   r0, s0_new
; ---- the last sector of the previous page: its decode was started at the end of that page
    wait 4                             ; decoder done
    wr   [ECC_STATUS], #0x1            ; acknowledge the decoder (write 1 to clear)
; classify the last sector: r2 = ECC_RESULT | (ECC_STATUS & 0x40): b0 uncorrectable, b6 erased, b20..16 count;
;   r0 = status byte 0xff / 0xfe / count, r3 = summary bit b30 / b29 / 1 << count
    ld   r2, [ECC_RESULT], 0xffffffff  ; b0 uncorrectable, b20..16 corrected bits
    ld   r1, [ECC_STATUS], 0x40        ; b6: the sector is all 0xff (erased)
    or   r2, r1                        ; r2 = decode result of the last sector
    and  r1, r2, #0x1                  ; b0: uncorrectable?
    bz   r1, p7_ok
    movi r0, #0xff                     ; status byte: uncorrectable
    movi r3, #0x40000000               ; summary: some sector uncorrectable
    bnz  r1, p7_byte                   ; (r1 != 0 here: unconditional jump)
p7_ok:
    and  r1, r2, #0x40                 ; b6: erased?
    bz   r1, p7_corr
    movi r3, #0x20000000               ; summary: some sector erased (r0 is set to 0xfe below)
    bnz  r1, p7_byte                   ; (r1 != 0: jump)
p7_corr:
    shr  r0, r2, #0x10                 ; ECC_RESULT b20..16
    and  r0, r0, #0x1f                 ; status byte: corrected bits
    movi r3, #0x1
    shl  r3, r0                        ; summary: bit n = some sector had n corrections
p7_byte:
    and  r1, r2, #0x40                 ; erased overrides the byte chosen above
    bz   r1, p7_add
    movi r0, #0xfe                     ; status byte: erased (also if uncorrectable)
p7_add:
    shl  r5, r5, #0x8                  ; r5 = (r5 << 8) | status byte:
    or   r5, r0                        ; append to this group's status word
    ld   r1, [V_D3C], 0xffffffff       ; V_SUM is kept in sequencer RAM, not in a register
    or   r1, r3
    st   [V_D3C], r1                   ; V_SUM |= summary bit
    ld   r1, [P_STATS], 0xffffffff     ; histogram (optional): r1 = &histogram[0], 0 = none
    bz   r1, p7_done
    and  r0, r2, #0x1
    bz   r0, p7_hcorr
    add  r1, r1, #0x44                 ; entry 17 (byte offset 0x44): uncorrectable sectors
    bnz  r1, p7_inc                    ; (r1 != 0: jump)
p7_hcorr:
    shr  r0, r2, #0xe                  ; count (b20..16) >> 14 = count * 4 in b6..2
    and  r0, r0, #0x7c                 ; entry n (offset 4n): sectors with n corrections
    add  r1, r0                        ; r1 = &histogram[n]
p7_inc:
    ldi  r0, [r1]                      ; histogram[entry] += 1 (system memory)
    add  r0, r0, #0x1
    sti  [r1], r0
p7_done:
    wr   [FMC_5C], #0x200              ; last DMA of the page
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMCTRL1], #0x180             ; DMA the last sector out
    ld   r0, [P_ECCBUF], 0xffffffff    ; status bytes of 4 sectors -> *P_ECCBUF++ (optional)
    bz   r0, p7_st                     ; P_ECCBUF = 0: no status bytes wanted
    sti  [r0], r5
    add  r0, r0, #0x4
    st   [P_ECCBUF], r0
p7_st:
    wait 2                             ; DMA done
    wr   [FMC_STATUS], #0x100000
    wr   [V_D40], #0x0                 ; no last-sector decode pending
s0_new:
    movi r5, #0x0                      ; status bytes of this page start empty
; ---- sector 1 in (buffer B), sector 0 decoded and DMAed (buffer A); the first DMA destination
    wait 3                             ; sector 0 data transferred
    wr   [FMC_STATUS], #0x8
    wr   [FMCTRL1], #0x20020           ; as the original program after sector 0 (meaning unknown)
; sector 1 parity -> parity buffer B
    ld   r0, [P_PARLEN], 0xffffffff
    st   [FMC_DNUM], r0                ; parity bytes - 1 (12 BCH8 / 25 BCH16)
    wr   [FMC_58], #0x20               ; into parity buffer B
    wr   [FMCTRL1], #0x12              ; read parity of sector 1
    ld   r0, [P_DMALIST], 0xffffffff   ; next 2 KiB DMA destination: r1 = *P_DMALIST++
    ldi  r1, [r0]
    add  r0, r0, #0x4
    st   [P_DMALIST], r0
    st   [FMC_DMA_ADDR], r1            ; the controller advances it by itself within the chunk
    wait 3                             ; parity transferred
    wr   [FMC_STATUS], #0x8            ; clear the transfer-done bit
    wr   [FMC_DATA_SEL], #0x102        ; data into buffer B
    wr   [FMC_18], #0x1                ; as the original program (meaning unknown)
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMCTRL1], #0xe2              ; read data of sector 1 (runs while sector 0 is decoded)
; decode sector 0 (buffer A)
    wr   [ECC_STATUS], #0x1ff          ; clear the decoder
    wr   [FMC_1C], #0                  ; decode the buffer of sector 0
    ld   r0, [P_ECCCFG], 0xffffffff    ; BCH mode incl. the 10 meta bytes
    st   [ECC_CTRL], r0                ; start decoding
    wait 4                             ; decoder done
    wr   [ECC_STATUS], #0x1            ; acknowledge the decoder (write 1 to clear)
; classify sector 0: r2 = ECC_RESULT | (ECC_STATUS & 0x40): b0 uncorrectable, b6 erased, b20..16 count;
;   r0 = status byte 0xff / 0xfe / count, r3 = summary bit b30 / b29 / 1 << count
    ld   r2, [ECC_RESULT], 0xffffffff  ; b0 uncorrectable, b20..16 corrected bits
    ld   r1, [ECC_STATUS], 0x40        ; b6: the sector is all 0xff (erased)
    or   r2, r1                        ; r2 = decode result of sector 0
    and  r1, r2, #0x1                  ; b0: uncorrectable?
    bz   r1, s0_ok
    movi r0, #0xff                     ; status byte: uncorrectable
    movi r3, #0x40000000               ; summary: some sector uncorrectable
    bnz  r1, s0_byte                   ; (r1 != 0 here: unconditional jump)
s0_ok:
    and  r1, r2, #0x40                 ; b6: erased?
    bz   r1, s0_corr
    movi r3, #0x20000000               ; summary: some sector erased (r0 is set to 0xfe below)
    bnz  r1, s0_byte                   ; (r1 != 0: jump)
s0_corr:
    shr  r0, r2, #0x10                 ; ECC_RESULT b20..16
    and  r0, r0, #0x1f                 ; status byte: corrected bits
    movi r3, #0x1
    shl  r3, r0                        ; summary: bit n = some sector had n corrections
s0_byte:
    and  r1, r2, #0x40                 ; erased overrides the byte chosen above
    bz   r1, s0_add
    movi r0, #0xfe                     ; status byte: erased (also if uncorrectable)
s0_add:
    shl  r5, r5, #0x8                  ; r5 = (r5 << 8) | status byte:
    or   r5, r0                        ; append to this group's status word
    ld   r1, [V_D3C], 0xffffffff       ; V_SUM is kept in sequencer RAM, not in a register
    or   r1, r3
    st   [V_D3C], r1                   ; V_SUM |= summary bit
    ld   r1, [P_STATS], 0xffffffff     ; histogram (optional): r1 = &histogram[0], 0 = none
    bz   r1, s0_done
    and  r0, r2, #0x1
    bz   r0, s0_hcorr
    add  r1, r1, #0x44                 ; entry 17 (byte offset 0x44): uncorrectable sectors
    bnz  r1, s0_inc                    ; (r1 != 0: jump)
s0_hcorr:
    shr  r0, r2, #0xe                  ; count (b20..16) >> 14 = count * 4 in b6..2
    and  r0, r0, #0x7c                 ; entry n (offset 4n): sectors with n corrections
    add  r1, r0                        ; r1 = &histogram[n]
s0_inc:
    ldi  r0, [r1]                      ; histogram[entry] += 1 (system memory)
    add  r0, r0, #0x1
    sti  [r1], r0
s0_done:
    wr   [FMCTRL1], #0x100             ; DMA sector 0 out
; corrected meta bytes of sector 0 -> *P_META++ (12 bytes)
    wr   [FMC_40], #0xc2               ; latch the corrected meta bytes
meta_busy:
    ld   r0, [FMC_40], 0x2             ; bit 1: latch busy
    bnz  r0, meta_busy
    ld   r1, [P_META], 0xffffffff      ; *P_META++ = 3 words, the last | 0xffff0000
    ld   r0, [FMC_DATA0?], 0xffffffff  ; meta bytes 0..3
    sti  [r1], r0
    add  r1, r1, #0x4
    ld   r0, [FMC_64], 0xffffffff      ; meta bytes 4..7
    sti  [r1], r0
    add  r1, r1, #0x4
    ld   r0, [FMC_68], 0xffffffff      ; meta bytes 8..9
    or   r0, r0, #0xffff0000           ; bytes 10..11 = 0xff
    sti  [r1], r0
    add  r1, r1, #0x4
    st   [P_META], r1
    ld   r0, [P_CHUNKS], 0xffffffff    ; V_CHUNKS = 2 KiB chunks per page
    st   [0xd74], r0
; ---- per chunk: sector k = 4 * chunk + 1 .. 4 * chunk + 4 decoded and DMAed (the last one is
;      the next chunk's sector 0); sector k is in buffer b = k & 1 (A = 0, B = 1)
; ---- sector k + 1 in (buffer A), sector k = 4 * chunk + 1 decoded and DMAed (buffer B)
chunk:
    wait 2                             ; DMA of sector k - 1 done: buffer A is free again
    wr   [FMC_STATUS], #0x100000       ; clear the DMA-done bit
    wait 3                             ; sector k data transferred
    wr   [FMC_STATUS], #0x8
; sector k + 1 parity -> parity buffer A
    ld   r0, [P_PARLEN], 0xffffffff
    st   [FMC_DNUM], r0                ; parity bytes - 1 (12 BCH8 / 25 BCH16)
    wr   [FMC_58], #0x10               ; into parity buffer A
    wr   [FMCTRL1], #0x12              ; read parity of sector k + 1
    wait 3                             ; parity transferred
    wr   [FMC_STATUS], #0x8            ; clear the transfer-done bit
    wr   [FMC_DATA_SEL], #0x201        ; data into buffer A
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMCTRL1], #0xe2              ; read data of sector k + 1 (runs while sector k is decoded)
; decode sector k (buffer B)
    wr   [ECC_STATUS], #0x1ff          ; clear the decoder
    wr   [FMC_1C], #1                  ; decode the buffer of sector k
    ld   r0, [P_ECCMODE], 0xffffffff   ; BCH mode
    st   [ECC_CTRL], r0                ; start decoding
    wait 4                             ; decoder done
    wr   [ECC_STATUS], #0x1            ; acknowledge the decoder (write 1 to clear)
; classify sector k: r2 = ECC_RESULT | (ECC_STATUS & 0x40): b0 uncorrectable, b6 erased, b20..16 count;
;   r0 = status byte 0xff / 0xfe / count, r3 = summary bit b30 / b29 / 1 << count
    ld   r2, [ECC_RESULT], 0xffffffff  ; b0 uncorrectable, b20..16 corrected bits
    ld   r1, [ECC_STATUS], 0x40        ; b6: the sector is all 0xff (erased)
    or   r2, r1                        ; r2 = decode result of sector k
    and  r1, r2, #0x1                  ; b0: uncorrectable?
    bz   r1, ka_ok
    movi r0, #0xff                     ; status byte: uncorrectable
    movi r3, #0x40000000               ; summary: some sector uncorrectable
    bnz  r1, ka_byte                   ; (r1 != 0 here: unconditional jump)
ka_ok:
    and  r1, r2, #0x40                 ; b6: erased?
    bz   r1, ka_corr
    movi r3, #0x20000000               ; summary: some sector erased (r0 is set to 0xfe below)
    bnz  r1, ka_byte                   ; (r1 != 0: jump)
ka_corr:
    shr  r0, r2, #0x10                 ; ECC_RESULT b20..16
    and  r0, r0, #0x1f                 ; status byte: corrected bits
    movi r3, #0x1
    shl  r3, r0                        ; summary: bit n = some sector had n corrections
ka_byte:
    and  r1, r2, #0x40                 ; erased overrides the byte chosen above
    bz   r1, ka_add
    movi r0, #0xfe                     ; status byte: erased (also if uncorrectable)
ka_add:
    shl  r5, r5, #0x8                  ; r5 = (r5 << 8) | status byte:
    or   r5, r0                        ; append to this group's status word
    ld   r1, [V_D3C], 0xffffffff       ; V_SUM is kept in sequencer RAM, not in a register
    or   r1, r3
    st   [V_D3C], r1                   ; V_SUM |= summary bit
    ld   r1, [P_STATS], 0xffffffff     ; histogram (optional): r1 = &histogram[0], 0 = none
    bz   r1, ka_done
    and  r0, r2, #0x1
    bz   r0, ka_hcorr
    add  r1, r1, #0x44                 ; entry 17 (byte offset 0x44): uncorrectable sectors
    bnz  r1, ka_inc                    ; (r1 != 0: jump)
ka_hcorr:
    shr  r0, r2, #0xe                  ; count (b20..16) >> 14 = count * 4 in b6..2
    and  r0, r0, #0x7c                 ; entry n (offset 4n): sectors with n corrections
    add  r1, r0                        ; r1 = &histogram[n]
ka_inc:
    ldi  r0, [r1]                      ; histogram[entry] += 1 (system memory)
    add  r0, r0, #0x1
    sti  [r1], r0
ka_done:
    wr   [FMCTRL1], #0x100             ; DMA sector k out
; ---- sector k + 1 in (buffer B), sector k = 4 * chunk + 2 decoded and DMAed (buffer A)
    wait 2                             ; DMA of sector k - 1 done: buffer B is free again
    wr   [FMC_STATUS], #0x100000       ; clear the DMA-done bit
    wait 3                             ; sector k data transferred
    wr   [FMC_STATUS], #0x8
; sector k + 1 parity -> parity buffer B
    ld   r0, [P_PARLEN], 0xffffffff
    st   [FMC_DNUM], r0                ; parity bytes - 1 (12 BCH8 / 25 BCH16)
    wr   [FMC_58], #0x20               ; into parity buffer B
    wr   [FMCTRL1], #0x12              ; read parity of sector k + 1
    wait 3                             ; parity transferred
    wr   [FMC_STATUS], #0x8            ; clear the transfer-done bit
    wr   [FMC_DATA_SEL], #0x102        ; data into buffer B
    wr   [FMC_18], #0x1                ; as the original program (meaning unknown)
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMCTRL1], #0xe2              ; read data of sector k + 1 (runs while sector k is decoded)
; decode sector k (buffer A)
    wr   [ECC_STATUS], #0x1ff          ; clear the decoder
    wr   [FMC_1C], #0                  ; decode the buffer of sector k
    ld   r0, [P_ECCMODE], 0xffffffff   ; BCH mode
    st   [ECC_CTRL], r0                ; start decoding
    wait 4                             ; decoder done
    wr   [ECC_STATUS], #0x1            ; acknowledge the decoder (write 1 to clear)
; classify sector k: r2 = ECC_RESULT | (ECC_STATUS & 0x40): b0 uncorrectable, b6 erased, b20..16 count;
;   r0 = status byte 0xff / 0xfe / count, r3 = summary bit b30 / b29 / 1 << count
    ld   r2, [ECC_RESULT], 0xffffffff  ; b0 uncorrectable, b20..16 corrected bits
    ld   r1, [ECC_STATUS], 0x40        ; b6: the sector is all 0xff (erased)
    or   r2, r1                        ; r2 = decode result of sector k
    and  r1, r2, #0x1                  ; b0: uncorrectable?
    bz   r1, kb_ok
    movi r0, #0xff                     ; status byte: uncorrectable
    movi r3, #0x40000000               ; summary: some sector uncorrectable
    bnz  r1, kb_byte                   ; (r1 != 0 here: unconditional jump)
kb_ok:
    and  r1, r2, #0x40                 ; b6: erased?
    bz   r1, kb_corr
    movi r3, #0x20000000               ; summary: some sector erased (r0 is set to 0xfe below)
    bnz  r1, kb_byte                   ; (r1 != 0: jump)
kb_corr:
    shr  r0, r2, #0x10                 ; ECC_RESULT b20..16
    and  r0, r0, #0x1f                 ; status byte: corrected bits
    movi r3, #0x1
    shl  r3, r0                        ; summary: bit n = some sector had n corrections
kb_byte:
    and  r1, r2, #0x40                 ; erased overrides the byte chosen above
    bz   r1, kb_add
    movi r0, #0xfe                     ; status byte: erased (also if uncorrectable)
kb_add:
    shl  r5, r5, #0x8                  ; r5 = (r5 << 8) | status byte:
    or   r5, r0                        ; append to this group's status word
    ld   r1, [V_D3C], 0xffffffff       ; V_SUM is kept in sequencer RAM, not in a register
    or   r1, r3
    st   [V_D3C], r1                   ; V_SUM |= summary bit
    ld   r1, [P_STATS], 0xffffffff     ; histogram (optional): r1 = &histogram[0], 0 = none
    bz   r1, kb_done
    and  r0, r2, #0x1
    bz   r0, kb_hcorr
    add  r1, r1, #0x44                 ; entry 17 (byte offset 0x44): uncorrectable sectors
    bnz  r1, kb_inc                    ; (r1 != 0: jump)
kb_hcorr:
    shr  r0, r2, #0xe                  ; count (b20..16) >> 14 = count * 4 in b6..2
    and  r0, r0, #0x7c                 ; entry n (offset 4n): sectors with n corrections
    add  r1, r0                        ; r1 = &histogram[n]
kb_inc:
    ldi  r0, [r1]                      ; histogram[entry] += 1 (system memory)
    add  r0, r0, #0x1
    sti  [r1], r0
kb_done:
    wr   [FMCTRL1], #0x100             ; DMA sector k out
    ld   r0, [0xd74], 0xffffffff       ; V_CHUNKS -= 1
    sub  r0, r0, #0x1
    st   [0xd74], r0
    bnz  r0, chunk_next                ; not the last chunk: on to its sector 3
; ---- end of page: the last sector decoded and DMAed, the status word of its chunk stored
    wait 2                             ; DMA of the second to last sector done
    wr   [FMC_STATUS], #0x100000
    wait 3                             ; last sector data transferred
    wr   [FMC_STATUS], #0x8
; decode the last sector (buffer B); the next page is addressed and its sector 0 transferred meanwhile
    wr   [ECC_STATUS], #0x1ff          ; clear the decoder
    wr   [FMC_1C], #1                  ; decode the buffer of the last sector
    ld   r0, [P_ECCMODE], 0xffffffff   ; BCH mode
    st   [ECC_CTRL], r0                ; start decoding
    wr   [V_D40], #0x1                 ; last sector pending: finished after the next page's sector 0 starts
    bnz  r6, page                      ; next page (r6 != 0: jump)
; ---- sector k + 1 in (buffer A), sector k = 4 * chunk + 3 decoded and DMAed (buffer B)
chunk_next:
    wait 2                             ; DMA of sector k - 1 done: buffer A is free again
    wr   [FMC_STATUS], #0x100000       ; clear the DMA-done bit
    wait 3                             ; sector k data transferred
    wr   [FMC_STATUS], #0x8
; sector k + 1 parity -> parity buffer A
    ld   r0, [P_PARLEN], 0xffffffff
    st   [FMC_DNUM], r0                ; parity bytes - 1 (12 BCH8 / 25 BCH16)
    wr   [FMC_58], #0x10               ; into parity buffer A
    wr   [FMCTRL1], #0x12              ; read parity of sector k + 1
    wait 3                             ; parity transferred
    wr   [FMC_STATUS], #0x8            ; clear the transfer-done bit
    wr   [FMC_DATA_SEL], #0x201        ; data into buffer A
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMCTRL1], #0xe2              ; read data of sector k + 1 (runs while sector k is decoded)
; decode sector k (buffer B)
    wr   [ECC_STATUS], #0x1ff          ; clear the decoder
    wr   [FMC_1C], #1                  ; decode the buffer of sector k
    ld   r0, [P_ECCMODE], 0xffffffff   ; BCH mode
    st   [ECC_CTRL], r0                ; start decoding
    wait 4                             ; decoder done
    wr   [ECC_STATUS], #0x1            ; acknowledge the decoder (write 1 to clear)
; classify sector k: r2 = ECC_RESULT | (ECC_STATUS & 0x40): b0 uncorrectable, b6 erased, b20..16 count;
;   r0 = status byte 0xff / 0xfe / count, r3 = summary bit b30 / b29 / 1 << count
    ld   r2, [ECC_RESULT], 0xffffffff  ; b0 uncorrectable, b20..16 corrected bits
    ld   r1, [ECC_STATUS], 0x40        ; b6: the sector is all 0xff (erased)
    or   r2, r1                        ; r2 = decode result of sector k
    and  r1, r2, #0x1                  ; b0: uncorrectable?
    bz   r1, kc_ok
    movi r0, #0xff                     ; status byte: uncorrectable
    movi r3, #0x40000000               ; summary: some sector uncorrectable
    bnz  r1, kc_byte                   ; (r1 != 0 here: unconditional jump)
kc_ok:
    and  r1, r2, #0x40                 ; b6: erased?
    bz   r1, kc_corr
    movi r3, #0x20000000               ; summary: some sector erased (r0 is set to 0xfe below)
    bnz  r1, kc_byte                   ; (r1 != 0: jump)
kc_corr:
    shr  r0, r2, #0x10                 ; ECC_RESULT b20..16
    and  r0, r0, #0x1f                 ; status byte: corrected bits
    movi r3, #0x1
    shl  r3, r0                        ; summary: bit n = some sector had n corrections
kc_byte:
    and  r1, r2, #0x40                 ; erased overrides the byte chosen above
    bz   r1, kc_add
    movi r0, #0xfe                     ; status byte: erased (also if uncorrectable)
kc_add:
    shl  r5, r5, #0x8                  ; r5 = (r5 << 8) | status byte:
    or   r5, r0                        ; append to this group's status word
    ld   r1, [V_D3C], 0xffffffff       ; V_SUM is kept in sequencer RAM, not in a register
    or   r1, r3
    st   [V_D3C], r1                   ; V_SUM |= summary bit
    ld   r1, [P_STATS], 0xffffffff     ; histogram (optional): r1 = &histogram[0], 0 = none
    bz   r1, kc_done
    and  r0, r2, #0x1
    bz   r0, kc_hcorr
    add  r1, r1, #0x44                 ; entry 17 (byte offset 0x44): uncorrectable sectors
    bnz  r1, kc_inc                    ; (r1 != 0: jump)
kc_hcorr:
    shr  r0, r2, #0xe                  ; count (b20..16) >> 14 = count * 4 in b6..2
    and  r0, r0, #0x7c                 ; entry n (offset 4n): sectors with n corrections
    add  r1, r0                        ; r1 = &histogram[n]
kc_inc:
    ldi  r0, [r1]                      ; histogram[entry] += 1 (system memory)
    add  r0, r0, #0x1
    sti  [r1], r0
kc_done:
    wr   [FMCTRL1], #0x100             ; DMA sector k out
; ---- sector k + 1 in (buffer B), sector k = 4 * chunk + 4 (the next chunk's sector 0) decoded
;      and DMAed (buffer A)
    wait 2                             ; DMA of sector k - 1 done: buffer B is free again
    wr   [FMC_STATUS], #0x100000       ; clear the DMA-done bit
; the chunk's 4 sectors done: store their status word, DMA the next chunk to its own 2 KiB
    ld   r0, [P_ECCBUF], 0xffffffff    ; status bytes of 4 sectors -> *P_ECCBUF++ (optional)
    bz   r0, kd_st                     ; P_ECCBUF = 0: no status bytes wanted
    sti  [r0], r5
    add  r0, r0, #0x4
    st   [P_ECCBUF], r0
kd_st:
    ld   r0, [P_DMALIST], 0xffffffff   ; next 2 KiB DMA destination: r1 = *P_DMALIST++
    ldi  r1, [r0]
    add  r0, r0, #0x4
    st   [P_DMALIST], r0
    st   [FMC_DMA_ADDR], r1            ; the controller advances it by itself within the chunk
    wait 3                             ; sector k data transferred
    wr   [FMC_STATUS], #0x8
; sector k + 1 parity -> parity buffer B
    ld   r0, [P_PARLEN], 0xffffffff
    st   [FMC_DNUM], r0                ; parity bytes - 1 (12 BCH8 / 25 BCH16)
    wr   [FMC_58], #0x20               ; into parity buffer B
    wr   [FMCTRL1], #0x12              ; read parity of sector k + 1
    wait 3                             ; parity transferred
    wr   [FMC_STATUS], #0x8            ; clear the transfer-done bit
    wr   [FMC_DATA_SEL], #0x102        ; data into buffer B
    wr   [FMC_18], #0x1                ; as the original program (meaning unknown)
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMCTRL1], #0xe2              ; read data of sector k + 1 (runs while sector k is decoded)
; decode sector k (buffer A)
    wr   [ECC_STATUS], #0x1ff          ; clear the decoder
    wr   [FMC_1C], #0                  ; decode the buffer of sector k
    ld   r0, [P_ECCMODE], 0xffffffff   ; BCH mode
    st   [ECC_CTRL], r0                ; start decoding
    wait 4                             ; decoder done
    wr   [ECC_STATUS], #0x1            ; acknowledge the decoder (write 1 to clear)
; classify sector k: r2 = ECC_RESULT | (ECC_STATUS & 0x40): b0 uncorrectable, b6 erased, b20..16 count;
;   r0 = status byte 0xff / 0xfe / count, r3 = summary bit b30 / b29 / 1 << count
    ld   r2, [ECC_RESULT], 0xffffffff  ; b0 uncorrectable, b20..16 corrected bits
    ld   r1, [ECC_STATUS], 0x40        ; b6: the sector is all 0xff (erased)
    or   r2, r1                        ; r2 = decode result of sector k
    and  r1, r2, #0x1                  ; b0: uncorrectable?
    bz   r1, kd_ok
    movi r0, #0xff                     ; status byte: uncorrectable
    movi r3, #0x40000000               ; summary: some sector uncorrectable
    bnz  r1, kd_byte                   ; (r1 != 0 here: unconditional jump)
kd_ok:
    and  r1, r2, #0x40                 ; b6: erased?
    bz   r1, kd_corr
    movi r3, #0x20000000               ; summary: some sector erased (r0 is set to 0xfe below)
    bnz  r1, kd_byte                   ; (r1 != 0: jump)
kd_corr:
    shr  r0, r2, #0x10                 ; ECC_RESULT b20..16
    and  r0, r0, #0x1f                 ; status byte: corrected bits
    movi r3, #0x1
    shl  r3, r0                        ; summary: bit n = some sector had n corrections
kd_byte:
    and  r1, r2, #0x40                 ; erased overrides the byte chosen above
    bz   r1, kd_add
    movi r0, #0xfe                     ; status byte: erased (also if uncorrectable)
kd_add:
    shl  r5, r5, #0x8                  ; r5 = (r5 << 8) | status byte:
    or   r5, r0                        ; append to this group's status word
    ld   r1, [V_D3C], 0xffffffff       ; V_SUM is kept in sequencer RAM, not in a register
    or   r1, r3
    st   [V_D3C], r1                   ; V_SUM |= summary bit
    ld   r1, [P_STATS], 0xffffffff     ; histogram (optional): r1 = &histogram[0], 0 = none
    bz   r1, kd_done
    and  r0, r2, #0x1
    bz   r0, kd_hcorr
    add  r1, r1, #0x44                 ; entry 17 (byte offset 0x44): uncorrectable sectors
    bnz  r1, kd_inc                    ; (r1 != 0: jump)
kd_hcorr:
    shr  r0, r2, #0xe                  ; count (b20..16) >> 14 = count * 4 in b6..2
    and  r0, r0, #0x7c                 ; entry n (offset 4n): sectors with n corrections
    add  r1, r0                        ; r1 = &histogram[n]
kd_inc:
    ldi  r0, [r1]                      ; histogram[entry] += 1 (system memory)
    add  r0, r0, #0x1
    sti  [r1], r0
kd_done:
    wr   [FMCTRL1], #0x100             ; DMA sector k out
    bnz  r6, chunk                     ; (r6 != 0: jump) the next chunk's sectors 1..4
; ---- all pages done: deselect, r6 = V_SUM (bits: see RESULT above)
finish:
    ld   r0, [V_D40], 0xffffffff       ; last sector of the last page pending?
    bz   r0, done
; ---- the last sector of the previous page: its decode was started at the end of that page
    wait 4                             ; decoder done
    wr   [ECC_STATUS], #0x1            ; acknowledge the decoder (write 1 to clear)
; classify the last sector: r2 = ECC_RESULT | (ECC_STATUS & 0x40): b0 uncorrectable, b6 erased, b20..16 count;
;   r0 = status byte 0xff / 0xfe / count, r3 = summary bit b30 / b29 / 1 << count
    ld   r2, [ECC_RESULT], 0xffffffff  ; b0 uncorrectable, b20..16 corrected bits
    ld   r1, [ECC_STATUS], 0x40        ; b6: the sector is all 0xff (erased)
    or   r2, r1                        ; r2 = decode result of the last sector
    and  r1, r2, #0x1                  ; b0: uncorrectable?
    bz   r1, f7_ok
    movi r0, #0xff                     ; status byte: uncorrectable
    movi r3, #0x40000000               ; summary: some sector uncorrectable
    bnz  r1, f7_byte                   ; (r1 != 0 here: unconditional jump)
f7_ok:
    and  r1, r2, #0x40                 ; b6: erased?
    bz   r1, f7_corr
    movi r3, #0x20000000               ; summary: some sector erased (r0 is set to 0xfe below)
    bnz  r1, f7_byte                   ; (r1 != 0: jump)
f7_corr:
    shr  r0, r2, #0x10                 ; ECC_RESULT b20..16
    and  r0, r0, #0x1f                 ; status byte: corrected bits
    movi r3, #0x1
    shl  r3, r0                        ; summary: bit n = some sector had n corrections
f7_byte:
    and  r1, r2, #0x40                 ; erased overrides the byte chosen above
    bz   r1, f7_add
    movi r0, #0xfe                     ; status byte: erased (also if uncorrectable)
f7_add:
    shl  r5, r5, #0x8                  ; r5 = (r5 << 8) | status byte:
    or   r5, r0                        ; append to this group's status word
    ld   r1, [V_D3C], 0xffffffff       ; V_SUM is kept in sequencer RAM, not in a register
    or   r1, r3
    st   [V_D3C], r1                   ; V_SUM |= summary bit
    ld   r1, [P_STATS], 0xffffffff     ; histogram (optional): r1 = &histogram[0], 0 = none
    bz   r1, f7_done
    and  r0, r2, #0x1
    bz   r0, f7_hcorr
    add  r1, r1, #0x44                 ; entry 17 (byte offset 0x44): uncorrectable sectors
    bnz  r1, f7_inc                    ; (r1 != 0: jump)
f7_hcorr:
    shr  r0, r2, #0xe                  ; count (b20..16) >> 14 = count * 4 in b6..2
    and  r0, r0, #0x7c                 ; entry n (offset 4n): sectors with n corrections
    add  r1, r0                        ; r1 = &histogram[n]
f7_inc:
    ldi  r0, [r1]                      ; histogram[entry] += 1 (system memory)
    add  r0, r0, #0x1
    sti  [r1], r0
f7_done:
    wr   [FMC_5C], #0x200              ; last DMA of the page
    wr   [FMC_DNUM], #0x1ff            ; 512 bytes
    wr   [FMCTRL1], #0x180             ; DMA the last sector out
    ld   r0, [P_ECCBUF], 0xffffffff    ; status bytes of 4 sectors -> *P_ECCBUF++ (optional)
    bz   r0, f7_st                     ; P_ECCBUF = 0: no status bytes wanted
    sti  [r0], r5
    add  r0, r0, #0x4
    st   [P_ECCBUF], r0
f7_st:
    wait 2                             ; DMA done
    wr   [FMC_STATUS], #0x100000
    wr   [V_D40], #0x0                 ; no last-sector decode pending
done:
    and  r6, r6, #0xfefffe01           ; clear CE bits 8..1 and bit 24
    st   [FMC_CTRL0], r6               ; deselect, DMA path off
    ld   r6, [V_D3C], 0xffffffff       ; result = V_SUM
    end                                ; raises interrupt bit 0 (done)
; ---- fault handler: entered through FMSS_C4C when a WAIT times out (the engine also raises interrupt
;      bit 2). Deselect, return the summary so far with bit 27 set; the CPU resets the chips.
fault:
    ld   r2, [FMSS_C3C], 0xffffffff    ; fault info (read as the original handlers do, unused)
    ld   r1, [FMC_CTRL0], 0xfefffe01   ; current FMC_CTRL0 without CE bits and DMA path
    st   [FMC_CTRL0], r1               ; deselect
    ld   r6, [V_D3C], 0xffffffff
    or   r6, r6, #0x8000000            ; result: fault flag
    end
