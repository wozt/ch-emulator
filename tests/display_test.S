.syntax unified
.arm
.global _start
_start:
#ifdef HDMI3_TEST
    ldr r4, =0x1f240400
    mov r5, #1920/2
    strh r5, [r4, #0xc0]
    movw r5, #1080
    strh r5, [r4, #0xc4]
    mov r5, #0x800
    strh r5, [r4, #0xd4]
    strh r5, [r4, #0xd8]
    ldr r4, =0x1f240600
    mov r5, #0x300
    strh r5, [r4, #0x08]
    mov r5, #1920
    strh r5, [r4, #0x14]
    strh r5, [r4, #0x24]
    movw r5, #1080
    strh r5, [r4, #0x20]
    movw r5, #0x4051
    strh r5, [r4]
    ldr r4, =0x1f279080
1:  ldrh r5, [r4]            @ PCMonitor horizontal period poll
    b 1b
#else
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
    mov r5, #0x300
    strh r5, [r4, #0x08]     @ framebuffer address high bytes: 0x03000000
    mov r5, #0
    strh r5, [r4, #0x10]     @ H start
    mov r5, #640
    strh r5, [r4, #0x14]     @ H end in pixels
    mov r5, #0
    strh r5, [r4, #0x18]     @ V start
    mov r5, #480
    strh r5, [r4, #0x20]     @ V end
    mov r5, #640
    strh r5, [r4, #0x24]     @ pitch in pixels
    mov r5, #0xff
    strh r5, [r4, #0x28]     @ opaque constant alpha
    mov r5, #0x51            @ enable + ARGB8888 format field
    strh r5, [r4, #0x00]
1:  b 1b
#endif
