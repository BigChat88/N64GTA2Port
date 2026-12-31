/* The map, on the RSP. The CPU keeps a list of the ground tiles and of the upright sides of the blocks around the camera, one 32-bit word each, and
 * makes it again only when the camera gets to its edge. In each frame it only says where the grid lines of each layer fall on the screen; this
 * microcode finds the corners, drops what is not seen, loads the textures and sends the rectangles and triangles to the RDP. See map_n64 in render_n64.c.
 *
 * Word of a tile: texture (31..22), column (21..16), row (15..10), how the picture is turned (9..6), side (5..4), with holes (3). */
#include <rsp_queue.inc>

#define LINES      32                       /* grid lines per table */
#define VAR        (LINES * 2)              /* lower, as is, higher */
#define LEVEL      (VAR * 3)                /* top, bottom of the layer */
#define AXIS       (LEVEL * 2)              /* x, y */
#define PARAM_SIZE (AXIS * 2 + 336)

    .data
    RSPQ_BeginOverlayHeader
        RSPQ_DefineCommand GM_Faces, 16     # 0
        RSPQ_DefineCommand GM_Lids,  16     # 1
    RSPQ_EndOverlayHeader

    RSPQ_BeginSavedState
        .quad 0
    RSPQ_EndSavedState

    .align 4
    /* vertices as RDPQ_Triangle wants them: XY, Z and clip codes, RGBA, ST, W, 1/W */
GM_VTX:
    .rept 4
    .word 0, 0x000000FF, 0, 0, 0x00010000, 0x00010000, 0, 0
    .endr
    /* loading a texture: w0 of the 4th, 5th and 7th, and w1 of the 4th, 6th and 8th are filled in for each one. By rows: loaded in one block, a width that
     * is not a power of two adds up an error and the ends of some rows come out wrong */
GM_LOAD:
    .word 0xE7000000, 0                     # sync pipe
    .word 0xE8000000, 0                     # sync tile
    .word 0xE6000000, 0                     # sync load
    .word 0xFD100000, 0                     # texture image: RGBA 16
    .word 0xF5100000, 0x07000000            # tile 7
    .word 0xF4000000, 0                     # load tile
    .word 0xF5100000, 0                     # tile 0
    .word 0xF2000000, 0                     # its size
GM_LOAD_END:

    /* 63 texels of 64 over n pixels, in 1/1024: times 128, for n = 0..383: from the ground, the roof of the highest
     * buildings is over 350 wide. MapReady (MapRenderer.cpp) does not let anything wider get here */
GM_STEP:
    .half 0xFFFF, 0xFFFF
    .set n, 2
    .rept 382
    .half (129022 / n)
    .set n, n + 1
    .endr

    /* where each corner is in the tables, x and y: side (left, right, top, bottom), then the four corners in the order of the engine */
#define CX(line, level, var)  ((line) * 2 + (level) * LEVEL + (var) * VAR)
GM_CORNER:
    .half CX(0,1,0), CX(0,1,0),  CX(0,0,2), CX(0,0,0),  CX(0,0,2), CX(1,0,2),  CX(0,1,0), CX(1,1,2)
    .half CX(1,0,0), CX(0,0,0),  CX(1,1,2), CX(0,1,0),  CX(1,1,2), CX(1,1,2),  CX(1,0,0), CX(1,0,2)
    .half CX(0,1,0), CX(0,1,0),  CX(1,1,2), CX(0,1,0),  CX(1,0,2), CX(0,0,2),  CX(0,0,0), CX(0,0,2)
    .half CX(0,0,0), CX(1,0,0),  CX(1,0,2), CX(1,0,0),  CX(1,1,2), CX(1,1,2),  CX(0,1,0), CX(1,1,2)
    /* the ones with holes: exactly in their place */
    .half CX(0,1,1), CX(0,1,1),  CX(0,0,1), CX(0,0,1),  CX(0,0,1), CX(1,0,1),  CX(0,1,1), CX(1,1,1)
    .half CX(1,0,1), CX(0,0,1),  CX(1,1,1), CX(0,1,1),  CX(1,1,1), CX(1,1,1),  CX(1,0,1), CX(1,0,1)
    .half CX(0,1,1), CX(0,1,1),  CX(1,1,1), CX(0,1,1),  CX(1,0,1), CX(0,0,1),  CX(0,0,1), CX(0,0,1)
    .half CX(0,0,1), CX(1,0,1),  CX(1,0,1), CX(1,0,1),  CX(1,1,1), CX(1,1,1),  CX(0,1,1), CX(1,1,1)
    /* the ground, as triangles: where the coloured lights reach it */
    .half CX(0,0,0), CX(0,0,0),  CX(1,0,2), CX(0,0,0),  CX(1,0,2), CX(1,0,2),  CX(0,0,0), CX(1,0,2)
    .half CX(0,0,1), CX(0,0,1),  CX(1,0,1), CX(0,0,1),  CX(1,0,1), CX(1,0,1),  CX(0,0,1), CX(1,0,1)
    /* corner of the picture at each corner of a side, 2 bits each (kOrder in gbh_n64.cpp) */
GM_ORDER:
    .byte 0xE4, 0xB1, 0x1B, 0x4E, 0x93, 0x6C, 0xC6, 0x39, 0x4E, 0x1B, 0xB1, 0xE4, 0x39, 0xC6, 0x6C, 0x93
    /* the same for the ground: 1 = turned by a quarter, 2 and 4 = s and t start at the far end */
GM_TURN:
    .byte 0, 2, 4, 6, 5, 1, 7, 3, 6, 4, 2, 0, 3, 7, 1, 5

    .bss
    .align 4
GM_PARAM:   .ds.b PARAM_SIZE
#define GM_X      GM_PARAM
#define GM_Y      GM_PARAM + AXIS
#define GM_COLOUR GM_PARAM + AXIS * 2       /* of each side */
#define GM_W      GM_PARAM + AXIS * 2 + 16  /* at the bottom: W, 1/W */
#define GM_SCREEN GM_PARAM + AXIS * 2 + 24  /* width and height, in quarters of a pixel */
#define GM_K      GM_PARAM + AXIS * 2 + 32  /* how much light each side takes, then each shade of the ground */
#define GM_AMB    GM_PARAM + AXIS * 2 + 48  /* light everywhere, as luv would load it */
#define GM_LTAB   GM_PARAM + AXIS * 2 + 64  /* light at the corners of the blocks: 32 x 32 for each level, this one and the next */
#define GM_LX     GM_PARAM + AXIS * 2 + 68  /* where the grid starts in it, x 2 */
#define GM_LY     GM_PARAM + AXIS * 2 + 70
#define GM_MSIDE  GM_PARAM + AXIS * 2 + 80  /* blocks reached by some light, a bit each: the sides, then the ground */
#define GM_MLID   GM_PARAM + AXIS * 2 + 208
GM_LIST:    .ds.b 128 + 8
GM_TEX:     .ds.b 16 + 8
GM_ST:      .ds.b 16                        /* S and T at the four corners of the picture */
GM_MODE:    .ds.w 1                         /* sides: 0. Ground: 1 | with holes 2 | shade 4 */
    .align 4
GM_LCOL:    .ds.b 16
GM_LIN:     .ds.b 32
GM_LAT:     .ds.b 8
    .align 4
GM_OUT:     .ds.b 0xB0 * 2

    .text

    /* kept throughout: s1 word being drawn, s2 end of those in DMEM, s5 words still in RDRAM, s6 where, s7 textures, fp the one loaded,
     * k0 where the output goes, k1 the loop (GM_Face or GM_Lid), v1 (ground) VAR with holes, 0 without */
#define eword t8

    .func GM_Faces
GM_Faces:
    srl t0, a0, 16
    andi t0, t0, 0xFF
    sw t0, %lo(GM_MODE)
    li k1, %lo(GM_Face)
    b GM_Start
    li k0, 0
    .endfunc

    .func GM_Lids
GM_Lids:
    li k1, %lo(GM_Lid)
    li k0, %lo(GM_OUT)
    srl v1, a0, 10                          # bit 16: with holes -> 64
    andi v1, v1, VAR
GM_Start:
    andi s5, a0, 0xFFFF
    move s6, a1
    move s7, a3
    li fp, -1
    move s0, a2
    li s4, %lo(GM_PARAM)
    jal DMAIn
    li t0, DMA_SIZE(PARAM_SIZE, 1)
GM_Fetch:
    beqz s5, GM_End
    move s0, s6
    li s4, %lo(GM_LIST)
    jal DMAIn
    li t0, DMA_SIZE(128, 1)
    li t1, 32
    addiu s6, s6, 128
    slt t0, s5, t1
    beqz t0, 1f
    move s1, s4
    move t1, s5
1:  sub s5, s5, t1
    sll t1, t1, 2
    jr k1
    add s2, s1, t1

GM_End:
    li t0, %lo(GM_Face)
    beq k1, t0, 2f
    nop
    jal GM_Flush
    nop
    j RSPQ_Loop
    nop
2:  jal RDPQ_Triangle_Send_End
    nop
    j RSPQ_Loop
    nop
    .endfunc

    /* rectangles waiting in GM_OUT */
    .func GM_Flush
GM_Flush:
    li s4, %lo(GM_OUT)
    move s3, k0
    j RDPQ_Send
    li k0, %lo(GM_OUT)
    .endfunc

    /* loads the texture of eword. Keeps nothing but the registers of the loop. $v28 = its size x 512 */
    .func GM_LoadTex
GM_LoadTex:
    move t9, ra
    srl fp, eword, 22
    sll s0, fp, 4
    addu s0, s0, s7
    li s4, %lo(GM_TEX)
    jal DMAIn
    li t0, DMA_SIZE(16, 1)
    lw a0, %lo(GM_TEX) + 0
    lw a1, %lo(GM_TEX) + 4
    lw a2, %lo(GM_TEX) + 8
    lw a3, %lo(GM_TEX) + 12
    sw a0, %lo(GM_LOAD) + 28
    sw a1, %lo(GM_LOAD) + 44
    sw a2, %lo(GM_LOAD) + 32
    sw a2, %lo(GM_LOAD) + 48
    srl t1, a1, 14
    andi t1, t1, 0x3FF
    lui t0, 0xFD10
    or t0, t0, t1
    sw t0, %lo(GM_LOAD) + 24
    sw a3, %lo(GM_LOAD) + 60
    srl t0, a3, 12
    addiu t0, t0, 4                         # width x 4
    andi t1, a3, 0xFFF
    addiu t1, t1, 4                         # height x 4
    sll t2, t0, 7
    mtc2 t2, $v28.e0
    sll t2, t1, 7
    mtc2 t2, $v28.e1
    srl t2, t0, 4                           # half a texel of 64, in 1/32
    sll t0, t0, 3
    sub t0, t0, t2
    addiu t0, t0, -1                        # 63.5 of 64
    srl t3, t1, 4
    sll t1, t1, 3
    sub t1, t1, t3
    addiu t1, t1, -1
    sh t2, %lo(GM_ST) + 0
    sh t3, %lo(GM_ST) + 2
    sh t0, %lo(GM_ST) + 4
    sh t3, %lo(GM_ST) + 6
    sh t0, %lo(GM_ST) + 8
    sh t1, %lo(GM_ST) + 10
    sh t2, %lo(GM_ST) + 12
    sh t1, %lo(GM_ST) + 14
    li s4, %lo(GM_LOAD)
    li s3, %lo(GM_LOAD_END)
    j RDPQ_Send
    move ra, t9
    .endfunc

    #############################################################
    # The ground
    #############################################################
    .func GM_Lid
GM_LidTex:
    jal GM_Flush
    nop
    jal GM_LoadTex
    nop
GM_Lid:
    lw eword, 0(s1)
    srl t0, eword, 15
    andi t0, t0, 0x7E                       # column x 2
    srl t1, eword, 9
    andi t1, t1, 0x7E                       # row x 2
    sll t2, t1, 1
    lw t2, %lo(GM_MLID)(t2)
    srl t3, t0, 1
    sllv t2, t2, t3
    bltz t2, GM_LidNext                     # with light on it: drawn later, by GM_Faces
    li t6, VAR * 2
    sub t6, t6, v1
    add t2, t0, v1
    add t3, t0, t6
    add t4, t1, v1
    add t5, t1, t6
    lh a0, %lo(GM_X)(t2)                    # left
    lh a1, %lo(GM_X) + 2(t3)                # right
    lh a2, %lo(GM_Y)(t4)                    # top
    lh a3, %lo(GM_Y) + 2(t5)                # bottom
    lh s0, %lo(GM_SCREEN) + 0
    lh s4, %lo(GM_SCREEN) + 2
    blez a1, GM_LidNext
    sub t2, a1, a0
    blez a3, GM_LidNext
    sub t3, a3, a2
    bge a0, s0, GM_LidNext
    srl t0, eword, 22
    bge a2, s4, GM_LidNext
    nop
    blez t2, GM_LidNext
    nop
    blez t3, GM_LidNext
    nop
    bne t0, fp, GM_LidTex
    # cut at the edges of the screen
    li t4, 0
    bgez a0, 1f
    li t5, 0
    sub t4, zero, a0
    srl t4, t4, 2
    li a0, 0
1:  bgez a2, 2f
    slt t0, s0, a1
    sub t5, zero, a2
    srl t5, t5, 2
    li a2, 0
2:  beqz t0, 3f
    slt t0, s4, a3
    move a1, s0
3:  beqz t0, 4f
    srl t2, t2, 1                           # pixels x 2
    move a3, s4
4:  srl t3, t3, 1
    lhu t2, %lo(GM_STEP)(t2)
    lhu t3, %lo(GM_STEP)(t3)
    srl t6, eword, 6
    andi t6, t6, 15
    lbu t6, %lo(GM_TURN)(t6)
    andi t0, t6, 1
    beqz t0, 5f
    li t7, 0xE4
    li t7, 0xE5                             # turned: s runs down and t to the right
    move t1, t2
    move t2, t3
    move t3, t1
    move t1, t4
    move t4, t5
    move t5, t1
5:  mtc2 t2, $v01.e0
    mtc2 t3, $v01.e1
    vmudm $v02, $v28, $v01
    andi t0, t6, 2
    lhu s0, %lo(GM_ST) + 0
    mfc2 t2, $v02.e0
    beqz t0, 6f
    andi t1, t6, 4
    lhu s0, %lo(GM_ST) + 4
    sub t2, zero, t2
6:  lhu s4, %lo(GM_ST) + 2
    beqz t1, 7f
    mfc2 t3, $v02.e1
    lhu s4, %lo(GM_ST) + 10
    sub t3, zero, t3
7:  or t0, t4, t5
    beqz t0, 8f
    sll t0, t2, 3
    mtc2 t0, $v03.e0
    sll t0, t3, 3
    mtc2 t0, $v03.e1
    sll t4, t4, 8
    mtc2 t4, $v04.e0
    sll t5, t5, 8
    mtc2 t5, $v04.e1
    vmudm $v05, $v03, $v04
    mfc2 t0, $v05.e0
    add s0, s0, t0
    mfc2 t0, $v05.e1
    add s4, s4, t0
8:  sll t7, t7, 24
    sll a1, a1, 12
    or t7, t7, a1
    or t7, t7, a3
    sw t7, 0(k0)
    sll a0, a0, 12
    or a0, a0, a2
    sw a0, 4(k0)
    sh s0, 8(k0)
    sh s4, 10(k0)
    sh t2, 12(k0)
    sh t3, 14(k0)
    addiu k0, k0, 16
    li t0, %lo(GM_OUT) + 0xB0 * 2
    bne k0, t0, GM_LidNext
    nop
    jal GM_Flush
    nop
GM_LidNext:
    addiu s1, s1, 4
    bne s1, s2, GM_Lid
    nop
    j GM_Fetch
    nop
    .endfunc

    #############################################################
    # The sides
    #############################################################
    .func GM_Face
GM_FaceTex:
    jal RDPQ_Triangle_Send_End
    nop
    jal GM_LoadTex
    nop
GM_Face:
    lw eword, 0(s1)
    srl t0, eword, 15
    andi t0, t0, 0x7E                       # column x 2
    srl t1, eword, 9
    andi t1, t1, 0x7E                       # row x 2
    lw t7, %lo(GM_MODE)
    beqz t7, 0f
    srl t2, eword, 4
    # the ground: only where there is light
    sll t4, t1, 1
    lw t4, %lo(GM_MLID)(t4)
    srl t5, t0, 1
    sllv t4, t4, t5
    bgez t4, GM_FaceNext
    srl t3, eword, 22
    bne t3, fp, GM_FaceTex
    andi t3, t7, 2
    sll t3, t3, 3
    addiu t3, t3, %lo(GM_CORNER) + 128
    srl t2, t7, 2
    b GM_FaceLit
    addiu t2, t2, 4
0:  andi t2, t2, 3                          # side
    # seen only if its bottom is nearer to the centre than its top
    slti t3, t2, 2
    bnez t3, 1f
    move t4, t0
    addiu t4, t1, AXIS
1:  andi t5, t2, 1
    sll t6, t5, 1
    add t4, t4, t6
    lh a0, %lo(GM_X) + VAR(t4)
    lh a1, %lo(GM_X) + VAR + LEVEL(t4)
    beqz t5, 2f
    sub t6, a0, a1
    sub t6, a1, a0
2:  bltz t6, GM_FaceNext
    srl t3, eword, 22
    bne t3, fp, GM_FaceTex
    sll t3, t2, 4                           # corners: 16 bytes a side, 64 more with holes
    andi t4, eword, 8
    sll t4, t4, 3
    add t3, t3, t4
    addiu t3, t3, %lo(GM_CORNER)
    sll t4, t1, 1
    lw t4, %lo(GM_MSIDE)(t4)
    srl t5, t0, 1
    sllv t4, t4, t5
    bltz t4, GM_FaceLit
    sll t4, t2, 2
    lw a0, %lo(GM_COLOUR)(t4)
    sw a0, %lo(GM_VTX) + 8
    sw a0, %lo(GM_VTX) + 40
    sw a0, %lo(GM_VTX) + 72
    b GM_FaceGo
    sw a0, %lo(GM_VTX) + 104

    # its four corners in the table of the lights
GM_FaceLit:
    sll a2, t2, 1
    move a0, t0
    move a1, t1
    li a3, 0
1:  sll t6, a3, 2
    add t6, t6, t3
    lhu t7, 2(t6)
    lhu t6, 0(t6)
    slti s3, t6, LEVEL                      # at the top: the next level
    sll s3, s3, 12
    andi t6, t6, VAR - 1
    andi t7, t7, VAR - 1
    add t6, t6, a0
    add t7, t7, a1
    lh t4, %lo(GM_LX)
    lh t5, %lo(GM_LY)
    add t6, t6, t4
    add t7, t7, t5
    andi t6, t6, 0x3E
    andi t7, t7, 0x3E
    sll t6, t6, 1
    sll t7, t7, 6
    lw s0, %lo(GM_LTAB)
    add s0, s0, s3
    add s0, s0, t6
    add s0, s0, t7
    sll s4, a3, 3
    addiu s4, s4, %lo(GM_LIN)
    jal DMAInAsync
    li t0, DMA_SIZE(8, 1)
    sll t6, a3, 1
    sh s4, %lo(GM_LAT)(t6)
    li t6, 3
    bne a3, t6, 1b
    addiu a3, a3, 1
    jal DMAWaitIdle
    nop
    lhu t4, %lo(GM_LAT) + 0
    lhu t5, %lo(GM_LAT) + 2
    lhu t6, %lo(GM_LAT) + 4
    lhu t7, %lo(GM_LAT) + 6
    lw t4, 0(t4)
    lw t5, 0(t5)
    lw t6, 0(t6)
    lw t7, 0(t7)
    li s0, %lo(GM_LCOL)
    sw t4, 0(s0)
    sw t5, 4(s0)
    sw t6, 8(s0)
    sw t7, 12(s0)
    luv $v01, 0,s0
    luv $v02, 8,s0
    lhu t4, %lo(GM_K)(a2)
    mtc2 t4, $v03.e0
    li t5, %lo(GM_AMB)
    lqv $v04, 0,t5
    vsubc $v05, $v05, $v05
    vmulf $v01, $v01, $v03.e0
    vmulf $v02, $v02, $v03.e0
    vadd $v01, $v01, $v01
    vadd $v02, $v02, $v02
    vadd $v01, $v01, $v04
    vadd $v02, $v02, $v04
    suv $v01, 0,s0
    suv $v02, 8,s0
    lw t4, 0(s0)
    lw t5, 4(s0)
    lw t6, 8(s0)
    lw t7, 12(s0)
    sw t4, %lo(GM_VTX) + 8
    sw t5, %lo(GM_VTX) + 40
    sw t6, %lo(GM_VTX) + 72
    sw t7, %lo(GM_VTX) + 104
    move t0, a0
    move t1, a1
GM_FaceGo:
    srl t4, eword, 6
    andi t4, t4, 15
    lbu t4, %lo(GM_ORDER)(t4)
    li t5, %lo(GM_VTX)
    li a1, 0x7FFF
    li a2, -0x8000
    li a3, 0x7FFF
    li v0, -0x8000
3:  lhu t6, 0(t3)
    lhu t7, 2(t3)
    addiu t3, t3, 4
    add s0, t6, t0
    lh s0, %lo(GM_X)(s0)
    add s4, t7, t1
    lh s4, %lo(GM_Y)(s4)
    sh s0, 0(t5)
    sh s4, 2(t5)
    slt t2, s0, a1
    beqz t2, 4f
    slt t2, a2, s0
    move a1, s0
4:  beqz t2, 5f
    slt t2, s4, a3
    move a2, s0
5:  beqz t2, 6f
    slt t2, v0, s4
    move a3, s4
6:  beqz t2, 7f
    andi t2, t4, 3
    move v0, s4
7:  sll t2, t2, 2
    lw t2, %lo(GM_ST)(t2)
    srl t4, t4, 2
    sw t2, 12(t5)
    slti t6, t6, LEVEL
    bnez t6, 8f
    lui s0, 1
    lw s0, %lo(GM_W) + 0
    b 9f
    lw s4, %lo(GM_W) + 4
8:  move s4, s0
9:  sw s0, 16(t5)
    sw s4, 20(t5)
    li t2, %lo(GM_VTX) + 96
    bne t5, t2, 3b
    addiu t5, t5, 32
    # on the screen, and not a line
    lh t0, %lo(GM_SCREEN) + 0
    lh t1, %lo(GM_SCREEN) + 2
    blez a2, GM_FaceNext
    nop
    blez v0, GM_FaceNext
    nop
    bge a1, t0, GM_FaceNext
    nop
    bge a3, t1, GM_FaceNext
    nop
    bge a1, a2, GM_FaceNext
    nop
    bge a3, v0, GM_FaceNext
    nop
    li a0, 0x0E00
    li a1, %lo(GM_VTX)
    li a2, %lo(GM_VTX) + 32
    li a3, %lo(GM_VTX) + 64
    li v0, 2
    jal RDPQ_Triangle_Send_Async
    addiu s3, k0, %lo(GM_OUT)
    xori k0, k0, 0xB0
    li a0, 0x0E00
    li a1, %lo(GM_VTX)
    li a2, %lo(GM_VTX) + 96
    li a3, %lo(GM_VTX) + 64
    li v0, 2
    jal RDPQ_Triangle_Send_Async
    addiu s3, k0, %lo(GM_OUT)
    xori k0, k0, 0xB0
GM_FaceNext:
    addiu s1, s1, 4
    bne s1, s2, GM_Face
    nop
    j GM_Fetch
    nop
    .endfunc

RDPQ_Triangle_Cull:
RDPQ_Triangle_Clip:
    jr ra
    nop

#include <rsp_rdpq.inc>
