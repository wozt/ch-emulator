.syntax unified
.arm
.global _start
_start:
    ldr r4, =0x1f240400      @ GOP0 control bank
    mov r5, #0
    strh r5, [r4, #0x7c]     @ MIU0
    mov r5, #320
    strh r5, [r4, #0xc0]     @ stretch width: 640/2
    mov r5, #480
    strh r5, [r4, #0xc4]     @ stretch height
    mov r5, #0
    strh r5, [r4, #0xc8]     @ horizontal output start
    strh r5, [r4, #0xd0]     @ vertical output start

    ldr r4, =0x1f240600      @ GOP0 GWIN0 bank
    mov r5, #0
    strh r5, [r4, #0x04]     @ framebuffer address low units
    mov r5, #0x18
    strh r5, [r4, #0x08]     @ framebuffer address high units: 0x03000000/32
    mov r5, #0
    strh r5, [r4, #0x10]     @ H start
    mov r5, #80
    strh r5, [r4, #0x14]     @ H end: 640 pixels / 8 per unit
    mov r5, #0
    strh r5, [r4, #0x18]     @ V start
    mov r5, #480
    strh r5, [r4, #0x20]     @ V end
    mov r5, #80
    strh r5, [r4, #0x24]     @ pitch: 640*4/32
    mov r5, #0xff
    strh r5, [r4, #0x28]     @ opaque constant alpha
    mov r5, #0x51            @ enable + ARGB8888 format field
    strh r5, [r4, #0x00]
1:  b 1b
