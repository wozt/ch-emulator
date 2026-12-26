#include "ch_emulator.h"
#include "audio/audio.h"
#include "target/arm/internals.h"
#include "sysemu/tcg.h"
#include "net/net.h"
#include "hw/usb.h"
#include "hw/usb/hcd-ehci.h"
#include "../usb/desc.h"

void helper_rebuild_hflags_a64(CPUARMState *env, int el);

static uint8_t *ch_sram_ptr;
static uint64_t ch_sram_size = 64 * 1024;
static uint8_t *ch_rsa_keybuf;
static uint16_t ch_sec_cmd_code;
static ARMCPU *ch_m7322_cpus[8];
static unsigned ch_m7322_ncpus;
/* Park stub kept for the legacy loader layout: if a secondary core is
 * ever pointed at CH_M7322_PARK_ADDR it spins on `b .` in MIU1. With
 * -smp N >= 2 SBoot itself parks secondaries via MPIDR + wfi instead. */
#define CH_M7322_PARK_ADDR 0xAFFFF000ULL
#define CH_M7322_SBOOT_ENTRY 0x1fc00000ULL
/* SBoot parks secondaries at `wfi` (0x1fc000b0) after writing 0xff to
 * SECOND_START_ADDR_LO; the halted PC reads as the following
 * `ldr pc, =Bootram_SecondaryCore` at 0x1fc000b4. On real hardware the
 * SGI wake is taken as an exception that lands the core in AArch64
 * EL3 at Bootram_SecondaryCore (0x20100a80 in DRAM). Our GIC/exception
 * path cannot reproduce that transition (the EL3 IRQ slots are `b .`),
 * so perform the equivalent state switch directly: the stub then polls
 * the MCT mailbox for {target_pc, 0xfac0|cpuid} itself. */
#define CH_M7322_PARK_PC 0x1fc000b4ULL
#define CH_M7322_SEC_STUB 0x20100a80ULL
#define CH_M7322_SEC_SP 0x20103000ULL

static void ch_m7322_kick_parked(void)
{
    /* The stub caches [0x20080000] (the MCT pointer) once at entry and
     * then polls MCT+4 forever; entering before SBoot primary fills it
     * leaves the core polling address 4. Wait until it is non-zero. */
    uint32_t mct = 0;
    address_space_rw(&address_space_memory, 0x20080000ULL,
                     MEMTXATTRS_UNSPECIFIED, (uint8_t *)&mct, sizeof(mct),
                     false);
    if (mct == 0) {
        return;
    }
    for (unsigned c = 1; c < ch_m7322_ncpus; c++) {
        ARMCPU *cpu = ch_m7322_cpus[c];
        /* Parked cores run AArch32: their PC lives in regs[15], not the
         * AArch64 env->pc field. */
        if (cpu && !cpu->env.aarch64 &&
            (cpu->env.regs[15] & ~1ULL) == CH_M7322_PARK_PC) {
            CPUARMState *env = &cpu->env;
            aarch64_sync_32_to_64(env);
            env->aarch64 = true;
            pstate_write(env, PSTATE_DAIF | PSTATE_MODE_EL3h);
            env->sp_el[3] = CH_M7322_SEC_SP;
            aarch64_restore_sp(env, 3);
            env->pc = CH_M7322_SEC_STUB;
            if (tcg_enabled()) {
                helper_rebuild_hflags_a64(env, 3);
            }
            cpu_interrupt(CPU(cpu), CPU_INTERRUPT_EXITTB);
        }
    }
}

static QEMUTimer *ch_m7322_kick_timer;

/* Minimal emulation of the internal MediaTek MT7668 USB combo dongle.
 * This is intentionally a USB enumeration/transport facade, not a wireless
 * or Bluetooth protocol implementation. Its descriptors match the stock
 * device closely enough for usbcore to emit the interface uevents consumed
 * by MStar MountNotifier: interface 0 is Bluetooth HCI, interface 1 carries
 * the SCO alternate settings, and interface 2 is the vendor wireless
 * function whose addition triggers the stock Bluetooth initialisation. */
#define TYPE_USB_MT7668 "usb-mt7668"
#define CH_MT7668_INTR_QUEUE_LEN 8
#define CH_MT7668_INTR_EVENT_MAX 260
#define CH_MT7668_CTRL_EVENT_MAX 128
#define CH_MT7668_ACL_QUEUE_LEN 8
#define CH_MT7668_ACL_PACKET_MAX 1024
#define CH_MT7668_L2CAP_CHANNELS 4
#define CH_MT7668_WIFI_QUEUE_LEN 16
#define CH_MT7668_WIFI_EVENT_MAX 2048
#define CH_MT7668_REG_COUNT 32
#define WIFI_FUNC_INIT_DONE (1u << 0)
#define WIFI_FUNC_N9_DONE (1u << 1)
#define WIFI_FUNC_CR4_READY (1u << 2)

#define MT7668_INIT_CMD_DOWNLOAD_CONFIG 1
#define MT7668_INIT_CMD_WIFI_START 2
#define MT7668_INIT_CMD_ACCESS_REG 3
#define MT7668_INIT_CMD_QUERY_PENDING_ERROR 4
#define MT7668_INIT_CMD_PATCH_START 5
#define MT7668_INIT_CMD_PATCH_WRITE 6
#define MT7668_INIT_CMD_PATCH_FINISH 7
#define MT7668_INIT_CMD_PATCH_SEMAPHORE_CONTROL 0x10
#define MT7668_INIT_CMD_DECOMPRESSED_WIFI_START 0xff

#define MT7668_INIT_EVENT_CMD_RESULT 1
#define MT7668_INIT_EVENT_ACCESS_REG 2
#define MT7668_INIT_EVENT_PENDING_ERROR 3
#define MT7668_INIT_EVENT_PATCH_SEMA_CTRL 4
#define MT7668_PATCH_STATUS_NO_NEED_TO_PATCH 1
#define MT7668_START_WORKING_PDA_OPTION (1u << 2)

typedef struct ChMt7668State {
    USBDevice dev;
    uint8_t ctrl_event[CH_MT7668_CTRL_EVENT_MAX];
    unsigned ctrl_event_len;
    uint8_t intr_queue[CH_MT7668_INTR_QUEUE_LEN][CH_MT7668_INTR_EVENT_MAX];
    uint16_t intr_len[CH_MT7668_INTR_QUEUE_LEN];
    unsigned intr_head;
    unsigned intr_count;
    uint8_t wifi_queue[CH_MT7668_WIFI_QUEUE_LEN][CH_MT7668_WIFI_EVENT_MAX];
    uint16_t wifi_len[CH_MT7668_WIFI_QUEUE_LEN];
    unsigned wifi_head;
    unsigned wifi_count;
    bool bt_powered;
    uint8_t inquiry_mode;
    bool acl_connected;
    uint16_t acl_handle;
    uint8_t acl_bdaddr[6];
    uint8_t remote_ext_page;
    uint8_t acl_rx_queue[CH_MT7668_ACL_QUEUE_LEN][CH_MT7668_ACL_PACKET_MAX];
    uint16_t acl_rx_len[CH_MT7668_ACL_QUEUE_LEN];
    unsigned acl_rx_head;
    unsigned acl_rx_count;
    uint16_t l2cap_next_cid;
    uint16_t hid_control_remote_cid;
    uint16_t hid_interrupt_remote_cid;
    bool hid_input_armed;
    unsigned hid_key_phase;
    uint8_t hid_key_kind;
    uint16_t hid_key_usage;
    QEMUTimer *hid_timer;
    struct {
        bool used;
        uint16_t psm;
        uint16_t local_cid;
        uint16_t remote_cid;
    } l2cap[CH_MT7668_L2CAP_CHANNELS];
    bool wifi_powered;
    uint32_t wifi_ready_bits;
    struct {
        uint32_t addr;
        uint32_t value;
    } regs[CH_MT7668_REG_COUNT];
} ChMt7668State;
OBJECT_DECLARE_SIMPLE_TYPE(ChMt7668State, USB_MT7668)

enum {
    CH_MT7668_STR_MANUFACTURER = 1,
    CH_MT7668_STR_PRODUCT,
    CH_MT7668_STR_SERIAL,
};

static const USBDescStrings ch_mt7668_strings = {
    [CH_MT7668_STR_MANUFACTURER] = "MediaTek",
    [CH_MT7668_STR_PRODUCT]      = "MT7668",
    [CH_MT7668_STR_SERIAL]       = "000000000000",
};

static const USBDescIface ch_mt7668_ifaces[] = {
    {
        /* Bluetooth HCI command/event/ACL interface. */
        .bInterfaceNumber    = 0,
        .bAlternateSetting   = 0,
        .bNumEndpoints       = 3,
        .bInterfaceClass     = 0xe0,
        .bInterfaceSubClass  = 0x01,
        .bInterfaceProtocol  = 0x01,
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress = USB_DIR_IN | 0x01,
                .bmAttributes     = USB_ENDPOINT_XFER_INT,
                .wMaxPacketSize   = 16,
                .bInterval        = 1,
            }, {
                .bEndpointAddress = USB_DIR_OUT | 0x02,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            }, {
                .bEndpointAddress = USB_DIR_IN | 0x02,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            },
        },
    }, {
        /* Bluetooth SCO interface, default altsetting. */
        .bInterfaceNumber    = 1,
        .bAlternateSetting   = 0,
        .bNumEndpoints       = 0,
        .bInterfaceClass     = 0xe0,
        .bInterfaceSubClass  = 0x01,
        .bInterfaceProtocol  = 0x01,
    }, {
        /* Altsetting 4 is the operating mode selected by btmtk_usb.ko. */
        .bInterfaceNumber    = 1,
        .bAlternateSetting   = 4,
        .bNumEndpoints       = 2,
        .bInterfaceClass     = 0xe0,
        .bInterfaceSubClass  = 0x01,
        .bInterfaceProtocol  = 0x01,
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress = USB_DIR_IN | 0x03,
                .bmAttributes     = USB_ENDPOINT_XFER_ISOC,
                .wMaxPacketSize   = 99,
                .bInterval        = 1,
            }, {
                .bEndpointAddress = USB_DIR_OUT | 0x03,
                .bmAttributes     = USB_ENDPOINT_XFER_ISOC,
                .wMaxPacketSize   = 99,
                .bInterval        = 1,
            },
        },
    }, {
        /* Wireless function. The stock MountNotifier event names 1-1:1.2.
         * The MT7668 datasheet exposes six bulk OUT endpoints (4-9) and
         * two IN endpoints (0x84 data, 0x85 event) for the WiFi function;
         * the stock wlan driver panics if the event endpoint is absent. */
        .bInterfaceNumber    = 2,
        .bAlternateSetting   = 0,
        .bNumEndpoints       = 8,
        .bInterfaceClass     = 0xff,
        .bInterfaceSubClass  = 0xff,
        .bInterfaceProtocol  = 0xff,
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress = USB_DIR_IN | 0x04,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            }, {
                .bEndpointAddress = USB_DIR_IN | 0x05,
                .bmAttributes     = USB_ENDPOINT_XFER_INT,
                .wMaxPacketSize   = 64,
                .bInterval        = 1,
            }, {
                .bEndpointAddress = USB_DIR_OUT | 0x04,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            }, {
                .bEndpointAddress = USB_DIR_OUT | 0x05,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            }, {
                .bEndpointAddress = USB_DIR_OUT | 0x06,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            }, {
                .bEndpointAddress = USB_DIR_OUT | 0x07,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            }, {
                .bEndpointAddress = USB_DIR_OUT | 0x08,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            }, {
                .bEndpointAddress = USB_DIR_OUT | 0x09,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = 512,
            },
        },
    },
};

static const USBDescDevice ch_mt7668_device = {
    .bcdUSB              = 0x0200,
    .bDeviceClass        = 0xe0,
    .bDeviceSubClass     = 0x01,
    .bDeviceProtocol     = 0x01,
    .bMaxPacketSize0     = 64,
    .bNumConfigurations  = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 3,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE,
            .bMaxPower           = 250,
            .nif                 = ARRAY_SIZE(ch_mt7668_ifaces),
            .ifs                 = ch_mt7668_ifaces,
        },
    },
};

static const USBDesc ch_mt7668_desc = {
    .id = {
        .idVendor       = 0x0e8d,
        .idProduct      = 0x7668,
        .bcdDevice      = 0x0100,
        .iManufacturer  = CH_MT7668_STR_MANUFACTURER,
        .iProduct       = CH_MT7668_STR_PRODUCT,
        .iSerialNumber  = CH_MT7668_STR_SERIAL,
    },
    .high = &ch_mt7668_device,
    .str  = ch_mt7668_strings,
};

static bool ch_mt7668_trace_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        enabled = getenv("CH_USB_MT_TRACE") != NULL;
    }
    return enabled != 0;
}

static uint32_t ch_mt7668_reg_read(ChMt7668State *s, uint32_t addr)
{
    uint32_t v;

    if (addr == 0x80000008 || addr == 0x80021008) {
        return 0x7668;
    }
    if (addr == 0x80000004) {
        return 0x8b01;
    }
    /* MT7668 E2 hardware revision, matching the Bluetooth firmware version
     * reported above. */
    if (addr == 0x80021000) {
        return 0x0b10;
    }
    /* MT7668 E2 ROM/factory firmware revision. Together with TOP_HVR this
     * selects Eco version E2 in the stock wireless driver. */
    if (addr == 0x80021004) {
        return 1;
    }
    /* WIFI_RGU_SW_SYNC0. BIT(0) is WIFI_FUNC_INIT_DONE for MT7668. */
    if (addr == 0x81021250) {
        return s->wifi_powered ?
            (WIFI_FUNC_INIT_DONE | s->wifi_ready_bits) : 0;
    }
    for (unsigned i = 0; i < CH_MT7668_REG_COUNT; i++) {
        if (s->regs[i].addr == addr) {
            v = s->regs[i].value;
            goto out;
        }
    }
    v = 0;
out:
    if (ch_mt7668_trace_enabled() &&
            ((addr & 0xffff0000) == 0x80020000 ||
             (addr & 0xffff0000) == 0x81020000 ||
             (addr & 0xffff0000) == 0x50020000)) {
        qemu_log_mask(LOG_UNIMP, "usb-mt7668: reg read %08x -> %08x\n", addr, v);
    }
    return v;
}

static void ch_mt7668_reg_write(ChMt7668State *s, uint32_t addr, uint32_t value)
{
    unsigned slot = CH_MT7668_REG_COUNT - 1;

    for (unsigned i = 0; i < CH_MT7668_REG_COUNT; i++) {
        if (s->regs[i].addr == addr || !s->regs[i].addr) {
            slot = i;
            break;
        }
    }
    s->regs[slot].addr = addr;
    s->regs[slot].value = value;
    if (ch_mt7668_trace_enabled() &&
            ((addr & 0xffff0000) == 0x80020000 ||
             (addr & 0xffff0000) == 0x81020000 ||
             (addr & 0xffff0000) == 0x50020000)) {
        qemu_log_mask(LOG_UNIMP, "usb-mt7668: reg write %08x = %08x\n", addr, value);
    }
}

static void ch_mt7668_set_ctrl_event(ChMt7668State *s,
                                     const uint8_t *event, unsigned len)
{
    if (len > sizeof(s->ctrl_event)) {
        len = sizeof(s->ctrl_event);
    }
    memcpy(s->ctrl_event, event, len);
    s->ctrl_event_len = len;
}

static void ch_mt7668_queue_intr(ChMt7668State *s,
                                 const uint8_t *event, unsigned len)
{
    unsigned slot;

    if (len > CH_MT7668_INTR_EVENT_MAX ||
            s->intr_count == CH_MT7668_INTR_QUEUE_LEN) {
        return;
    }
    slot = (s->intr_head + s->intr_count) % CH_MT7668_INTR_QUEUE_LEN;
    memcpy(s->intr_queue[slot], event, len);
    s->intr_len[slot] = len;
    s->intr_count++;
    if (ch_mt7668_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP,
                      "usb-mt7668: hci evt len=%u queued=%u data=",
                      len, s->intr_count);
        for (unsigned i = 0; i < len && i < 24; i++) {
            qemu_log_mask(LOG_UNIMP, "%02x", event[i]);
        }
        qemu_log_mask(LOG_UNIMP, "\n");
    }
}

/* Minimal WMT responder used during the stock btmtk_usb probe. The facade
 * reports that the ROM patch is already active, which avoids implementing
 * the large firmware-download state machine while still exercising the
 * stock power-on/HCI initialization path. */
static void ch_mt7668_handle_wmt(ChMt7668State *s,
                                 const uint8_t *cmd, unsigned len)
{
    static const uint8_t patch_ready[] = {
        0xe4, 0x05, 0x02, 0x17, 0x01, 0x00, 0x01
    };
    uint8_t event[16] = { 0xe4, 0x05, 0x02, 0x06, 0x01, 0x00, 0x00 };

    if (len == 8 && cmd[0] == 0x6f && cmd[1] == 0xfc &&
            cmd[3] == 0x01 && cmd[4] == 0x17) {
        ch_mt7668_set_ctrl_event(s, patch_ready, sizeof(patch_ready));
        return;
    }

    if (len == 9 && cmd[0] == 0x6f && cmd[1] == 0xfc &&
            cmd[3] == 0x01 && cmd[4] == 0x06) {
        if (cmd[7] == 0x04) {
            uint8_t power_event[] = {
                0xe4, 0x07, 0x02, 0x06, 0x03, 0x00, 0x00, 0x04, 0x00
            };
            power_event[8] = s->bt_powered ? 0x04 : 0x00;
            ch_mt7668_set_ctrl_event(s, power_event, sizeof(power_event));
            return;
        }
        s->bt_powered = cmd[8] != 0;
        ch_mt7668_set_ctrl_event(s, event, 7);
        return;
    }

    if (ch_mt7668_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP, "usb-mt7668: unhandled WMT command");
        for (unsigned i = 0; i < len; i++) {
            qemu_log_mask(LOG_UNIMP, " %02x", cmd[i]);
        }
        qemu_log_mask(LOG_UNIMP, "\n");
    }
}

/* HCI commands are carried by class-specific control-out transfers. This is
 * a small controller facade: enough standard command state for Bluedroid's
 * initialization and scan bookkeeping, plus deterministic empty discovery
 * results. It is not yet a radio or HID peer implementation. */
static void ch_mt7668_queue_hci_cc(ChMt7668State *s, uint16_t opcode,
                                   const uint8_t *ret, unsigned ret_len)
{
    uint8_t event[CH_MT7668_INTR_EVENT_MAX] = { 0 };
    unsigned plen = 3 + ret_len;
    unsigned len = 2 + plen;

    if (len > sizeof(event)) {
        return;
    }
    event[0] = 0x0e; /* HCI Command Complete */
    event[1] = plen;
    event[2] = 1;    /* Num_HCI_Command_Packets */
    event[3] = opcode & 0xff;
    event[4] = opcode >> 8;
    if (ret_len) {
        memcpy(event + 5, ret, ret_len);
    }
    ch_mt7668_queue_intr(s, event, len);
}

static void ch_mt7668_queue_hci_cc_status(ChMt7668State *s, uint16_t opcode)
{
    uint8_t ret[1] = { 0 };

    ch_mt7668_queue_hci_cc(s, opcode, ret, sizeof(ret));
}

static void ch_mt7668_queue_hci_cs(ChMt7668State *s, uint16_t opcode)
{
    uint8_t event[] = {
        0x0f, 0x04, 0x00, 0x01,
        opcode & 0xff, opcode >> 8,
    };

    ch_mt7668_queue_intr(s, event, sizeof(event));
}

static void ch_mt7668_queue_hci_event(ChMt7668State *s,
                                      const uint8_t *event, unsigned len)
{
    ch_mt7668_queue_intr(s, event, len);
}

static void ch_mt7668_queue_peer_event(ChMt7668State *s, uint8_t code,
                                       uint8_t status)
{
    uint8_t event[260] = { 0 };
    const uint8_t *bdaddr = s->acl_bdaddr;
    uint16_t handle = s->acl_handle;

    event[0] = code;
    switch (code) {
    case 0x03: /* Connection Complete */
        event[1] = 11;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        memcpy(event + 5, bdaddr, 6);
        event[11] = 1; /* ACL */
        event[12] = 0; /* encryption disabled */
        ch_mt7668_queue_hci_event(s, event, 13);
        break;
    case 0x05: /* Disconnection Complete */
        event[1] = 4;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        event[5] = 0x13; /* remote user terminated connection */
        ch_mt7668_queue_hci_event(s, event, 6);
        break;
    case 0x06: /* Authentication Complete */
    case 0x30: /* Key Refresh Complete */
        event[1] = 3;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        ch_mt7668_queue_hci_event(s, event, 5);
        break;
    case 0x07: { /* Remote Name Request Complete */
        static const char name[] = "MTKRC";
        event[1] = 255;
        event[2] = status;
        memcpy(event + 3, bdaddr, 6);
        memcpy(event + 9, name, sizeof(name));
        ch_mt7668_queue_hci_event(s, event, 257);
        break;
    }
    case 0x08: /* Encryption Change */
        event[1] = 4;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        event[5] = 1; /* link-level encryption on */
        ch_mt7668_queue_hci_event(s, event, 6);
        break;
    case 0x0b: { /* Remote Supported Features Complete */
        static const uint8_t features[8] = {
            0xbf, 0xff, 0x8f, 0xfe, 0xdb, 0xff, 0x7b, 0x87
        };
        event[1] = 11;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        memcpy(event + 5, features, sizeof(features));
        ch_mt7668_queue_hci_event(s, event, 13);
        break;
    }
    case 0x0c: /* Remote Version Information Complete */
        event[1] = 8;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        event[5] = 9;      /* Bluetooth 5.1 */
        event[6] = 0xe5;   /* MediaTek */
        event[7] = 0x02;
        event[8] = 1;
        event[9] = 0;
        ch_mt7668_queue_hci_event(s, event, 10);
        break;
    case 0x17: /* Link Key Request */
        event[1] = 6;
        memcpy(event + 2, bdaddr, 6);
        ch_mt7668_queue_hci_event(s, event, 8);
        break;
    case 0x18: { /* Link Key Notification */
        event[1] = 23;
        memcpy(event + 2, bdaddr, 6);
        for (unsigned i = 0; i < 16; i++) {
            event[8 + i] = 0x40 + i;
        }
        event[24] = 5; /* authenticated combination key */
        ch_mt7668_queue_hci_event(s, event, 25);
        break;
    }
    case 0x1d: /* Packet Type Change */
        event[1] = 5;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        event[5] = 0x18;
        event[6] = 0xcc;
        ch_mt7668_queue_hci_event(s, event, 7);
        break;
    case 0x1c: /* Read Clock Offset Complete */
        event[1] = 5;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        event[5] = 0;
        event[6] = 0;
        ch_mt7668_queue_hci_event(s, event, 7);
        break;
    case 0x23: { /* Remote Extended Features Complete */
        static const uint8_t features[8] = {
            0xbf, 0xff, 0x8f, 0xfe, 0xdb, 0xff, 0x7b, 0x87
        };
        uint8_t page_features[8] = { 0 };
        event[1] = 13;
        event[2] = status;
        event[3] = handle & 0xff;
        event[4] = handle >> 8;
        event[5] = s->remote_ext_page;
        event[6] = 1;
        if (s->remote_ext_page == 0) {
            memcpy(page_features, features, sizeof(page_features));
        } else if (s->remote_ext_page == 1) {
            page_features[0] = 0x01; /* Secure Simple Pairing host support */
        }
        memcpy(event + 7, page_features, sizeof(page_features));
        ch_mt7668_queue_hci_event(s, event, 15);
        break;
    }
    case 0x31: /* IO Capability Request */
        event[1] = 6;
        memcpy(event + 2, bdaddr, 6);
        ch_mt7668_queue_hci_event(s, event, 8);
        break;
    case 0x32: /* IO Capability Response: no input/no output. */
        event[1] = 9;
        memcpy(event + 2, bdaddr, 6);
        event[8] = 0; /* DisplayYesNo */
        event[9] = 0; /* no OOB data */
        event[10] = 3; /* bonding with MITM protection required */
        ch_mt7668_queue_hci_event(s, event, 11);
        break;
    case 0x33: /* User Confirmation Request: numeric comparison value 000000. */
        event[1] = 10;
        memcpy(event + 2, bdaddr, 6);
        event[8] = 0;
        event[9] = 0;
        event[10] = 0;
        event[11] = 0;
        ch_mt7668_queue_hci_event(s, event, 12);
        break;
    case 0x36: /* Simple Pairing Complete */
        event[1] = 7;
        event[2] = status;
        memcpy(event + 3, bdaddr, 6);
        ch_mt7668_queue_hci_event(s, event, 9);
        break;
    }
}

static void ch_mt7668_queue_acl_frame(ChMt7668State *s, uint16_t cid,
                                      const uint8_t *payload, unsigned len)
{
    uint8_t frame[CH_MT7668_ACL_PACKET_MAX] = { 0 };
    unsigned total = 4 + 4 + len;
    unsigned slot;
    uint16_t handle_flags = (s->acl_handle & 0x0fff) | 0x2000;

    if (!s->acl_connected || total > sizeof(frame) ||
            s->acl_rx_count == CH_MT7668_ACL_QUEUE_LEN) {
        return;
    }
    frame[0] = handle_flags & 0xff;
    frame[1] = handle_flags >> 8;
    frame[2] = (len + 4) & 0xff;
    frame[3] = (len + 4) >> 8;
    frame[4] = len & 0xff;
    frame[5] = len >> 8;
    frame[6] = cid & 0xff;
    frame[7] = cid >> 8;
    memcpy(frame + 8, payload, len);

    slot = (s->acl_rx_head + s->acl_rx_count) % CH_MT7668_ACL_QUEUE_LEN;
    memcpy(s->acl_rx_queue[slot], frame, total);
    s->acl_rx_len[slot] = total;
    s->acl_rx_count++;
    if (ch_mt7668_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP,
                      "usb-mt7668: acl rx len=%u queued=%u data=",
                      total, s->acl_rx_count);
        for (unsigned i = 0; i < total && i < 24; i++) {
            qemu_log_mask(LOG_UNIMP, "%02x", frame[i]);
        }
        qemu_log_mask(LOG_UNIMP, "\n");
    }
}

static const uint8_t ch_mt7668_sdp_hid_attrs[] = {
    0x35,0xbf,0x35,0xbd,0x09,0x00,0x00,0x0a,0x00,0x01,0x00,0x00,0x09,0x00,0x01,0x35,
    0x03,0x19,0x11,0x24,0x09,0x00,0x04,0x35,0x0d,0x35,0x06,0x19,0x01,0x00,0x09,0x00,
    0x11,0x35,0x03,0x19,0x00,0x11,0x09,0x00,0x05,0x35,0x03,0x19,0x10,0x02,0x09,0x00,
    0x0d,0x35,0x0f,0x35,0x0d,0x35,0x06,0x19,0x01,0x00,0x09,0x00,0x13,0x35,0x03,0x19,
    0x00,0x11,0x09,0x02,0x01,0x09,0x01,0x11,0x09,0x02,0x02,0x08,0x4c,0x09,0x02,0x03,
    0x08,0x21,0x09,0x02,0x04,0x28,0x01,0x09,0x02,0x05,0x28,0x01,0x09,0x02,0x06,0x35,
    0x60,0x35,0x5e,0x08,0x22,0x25,0x5a,0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x01,0x05,
    0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x08,0x81,0x02,0x95,
    0x01,0x75,0x08,0x81,0x01,0x95,0x05,0x75,0x01,0x05,0x08,0x19,0x01,0x29,0x05,0x91,
    0x02,0x95,0x01,0x75,0x03,0x91,0x01,0x95,0x06,0x75,0x08,0x15,0x00,0x25,0x65,0x05,
    0x07,0x19,0x00,0x29,0x65,0x81,0x00,0xc0,0x05,0x0c,0x09,0x01,0xa1,0x01,0x85,0x02,
    0x15,0x00,0x26,0xff,0x03,0x19,0x00,0x2a,0xff,0x03,0x75,0x10,0x95,0x01,0x81,0x00,
    0xc0,
};

static const uint8_t ch_mt7668_sdp_pnp_attrs[] = {
    0x35,0x56,0x35,0x54,0x09,0x00,0x00,0x0a,0x00,0x01,0x00,0x01,0x09,0x00,0x01,0x35,
    0x03,0x19,0x12,0x00,0x09,0x00,0x04,0x35,0x0d,0x35,0x06,0x19,0x01,0x00,0x09,0x00,
    0x01,0x35,0x03,0x19,0x00,0x01,0x09,0x00,0x05,0x35,0x03,0x19,0x10,0x02,0x09,0x00,
    0x09,0x35,0x08,0x35,0x06,0x19,0x12,0x00,0x09,0x01,0x03,0x09,0x02,0x00,0x09,0x01,
    0x03,0x09,0x02,0x01,0x09,0x0e,0x8d,0x09,0x02,0x02,0x09,0x76,0x68,0x09,0x02,0x04,
    0x28,0x01,0x09,0x02,0x05,0x09,0x00,0x01,
};

static void ch_mt7668_sdp_attribute_response(ChMt7668State *s, uint16_t cid,
                                             uint8_t pdu, uint16_t tid,
                                             const uint8_t *attrs,
                                             unsigned attrs_len)
{
    uint8_t rsp[320] = { 0 };
    unsigned params_len = 2 + attrs_len + 1;
    unsigned total = 5 + params_len;

    if (total > sizeof(rsp)) {
        return;
    }
    rsp[0] = pdu;
    rsp[1] = tid >> 8;
    rsp[2] = tid & 0xff;
    rsp[3] = params_len >> 8;
    rsp[4] = params_len & 0xff;
    rsp[5] = attrs_len >> 8;
    rsp[6] = attrs_len & 0xff;
    memcpy(rsp + 7, attrs, attrs_len);
    rsp[7 + attrs_len] = 0; /* no continuation state */
    ch_mt7668_queue_acl_frame(s, cid, rsp, total);
}

static bool ch_mt7668_sdp_has_uuid16(const uint8_t *data, unsigned len,
                                     uint16_t uuid)
{
    for (unsigned i = 0; i + 2 < len; i++) {
        if (data[i] == 0x19 && data[i + 1] == (uuid >> 8) &&
                data[i + 2] == (uuid & 0xff)) {
            return true;
        }
    }
    return false;
}

static void ch_mt7668_sdp_service_attr_response(ChMt7668State *s, uint16_t cid,
                                                uint16_t tid, const uint8_t *attrs,
                                                unsigned attrs_len)
{
    uint8_t rsp[340];
    unsigned total;

    if (attrs_len + 8 > sizeof(rsp) || attrs_len > 0xffff) {
        return;
    }
    total = attrs_len + 3;
    rsp[0] = 0x05;
    rsp[1] = tid >> 8;
    rsp[2] = tid & 0xff;
    rsp[3] = total >> 8;
    rsp[4] = total & 0xff;
    rsp[5] = attrs_len >> 8;
    rsp[6] = attrs_len & 0xff;
    memcpy(rsp + 7, attrs, attrs_len);
    rsp[7 + attrs_len] = 0;
    ch_mt7668_queue_acl_frame(s, cid, rsp, attrs_len + 8);
}

static void ch_mt7668_handle_sdp(ChMt7668State *s, uint16_t cid,
                                 const uint8_t *sdp, unsigned len)
{
    uint8_t pdu;
    uint16_t tid;
    bool wants_pnp, wants_hid;

    if (len < 5) {
        return;
    }
    pdu = sdp[0];
    tid = ((uint16_t)sdp[1] << 8) | sdp[2];
    wants_pnp = ch_mt7668_sdp_has_uuid16(sdp, len, 0x1200);
    wants_hid = ch_mt7668_sdp_has_uuid16(sdp, len, 0x1124);

    if (pdu == 0x06) { /* ServiceSearchAttributeRequest */
        const uint8_t *attrs = ch_mt7668_sdp_hid_attrs;
        unsigned attrs_len = sizeof(ch_mt7668_sdp_hid_attrs);
        if (wants_pnp && !wants_hid) {
            attrs = ch_mt7668_sdp_pnp_attrs;
            attrs_len = sizeof(ch_mt7668_sdp_pnp_attrs);
        }
        ch_mt7668_sdp_attribute_response(s, cid, 0x07, tid, attrs, attrs_len);
        return;
    }
    if (pdu == 0x04) { /* ServiceAttributeRequest */
        const uint8_t *attrs = ch_mt7668_sdp_hid_attrs;
        unsigned attrs_len = sizeof(ch_mt7668_sdp_hid_attrs);
        uint32_t handle = 0;
        if (len >= 9) {
            handle = ((uint32_t)sdp[5] << 24) | ((uint32_t)sdp[6] << 16) |
                     ((uint32_t)sdp[7] << 8) | sdp[8];
        }
        if (handle == 0x00010001) {
            attrs = ch_mt7668_sdp_pnp_attrs;
            attrs_len = sizeof(ch_mt7668_sdp_pnp_attrs);
        }
        /* ch_mt7668_sdp_*_attrs are encoded for ServiceSearchAttribute:
         * a sequence whose payload is one record sequence. A
         * ServiceAttribute response instead carries that single record
         * sequence directly, so strip only the outer data-element header. */
        if (attrs_len >= 2 && attrs[0] == 0x35) {
            attrs += 2;
            attrs_len -= 2;
        } else if (attrs_len >= 3 && attrs[0] == 0x36) {
            attrs += 3;
            attrs_len -= 3;
        }
        ch_mt7668_sdp_service_attr_response(s, cid, tid, attrs, attrs_len);
        return;
    }
    if (pdu == 0x02) { /* ServiceSearchRequest: report both record handles. */
        uint8_t rsp[18] = {
            0x03, sdp[1], sdp[2], 0, 13,
            0, 2, 0, 2,
            0, 1, 0, 0,
            0, 1, 0, 1,
            0
        };
        ch_mt7668_queue_acl_frame(s, cid, rsp, sizeof(rsp));
        return;
    }
}

static void ch_mt7668_handle_l2cap_signal(ChMt7668State *s,
                                          const uint8_t *sig, unsigned len)
{
    uint8_t code, id;
    unsigned slen;
    const uint8_t *data;

    if (len < 4) {
        return;
    }
    code = sig[0];
    id = sig[1];
    slen = sig[2] | ((unsigned)sig[3] << 8);
    data = sig + 4;
    if (slen > len - 4) {
        return;
    }

    switch (code) {
    case 0x02: { /* Connection Request */
        uint16_t psm, remote_cid, local_cid = 0;
        unsigned slot = CH_MT7668_L2CAP_CHANNELS;
        uint8_t rsp[8];

        if (slen < 4) {
            return;
        }
        psm = data[0] | ((uint16_t)data[1] << 8);
        remote_cid = data[2] | ((uint16_t)data[3] << 8);
        for (unsigned i = 0; i < CH_MT7668_L2CAP_CHANNELS; i++) {
            if (!s->l2cap[i].used) {
                slot = i;
                break;
            }
        }
        if (slot == CH_MT7668_L2CAP_CHANNELS) {
            local_cid = 0;
        } else {
            if (!s->l2cap_next_cid) {
                s->l2cap_next_cid = 0x41;
            }
            local_cid = s->l2cap_next_cid++;
            s->l2cap[slot].used = true;
            s->l2cap[slot].psm = psm;
            s->l2cap[slot].local_cid = local_cid;
            s->l2cap[slot].remote_cid = remote_cid;
            if (psm == 0x11) {
                s->hid_control_remote_cid = remote_cid;
            } else if (psm == 0x13) {
                s->hid_interrupt_remote_cid = remote_cid;
                if (s->hid_timer && !s->hid_input_armed) {
                    s->hid_input_armed = true;
                    timer_mod(s->hid_timer,
                              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
                    if (ch_mt7668_trace_enabled()) {
                        qemu_log_mask(LOG_UNIMP,
                                      "usb-mt7668: hid input polling armed\n");
                    }
                }
            }
        }
        rsp[0] = local_cid & 0xff;
        rsp[1] = local_cid >> 8;
        rsp[2] = remote_cid & 0xff;
        rsp[3] = remote_cid >> 8;
        rsp[4] = 0;
        rsp[5] = 0;
        rsp[6] = 0;
        rsp[7] = 0;
        /* L2CAP connection response, id preserved. */
        {
            uint8_t out[12] = {
                0x03, id, 8, 0,
                rsp[0], rsp[1], rsp[2], rsp[3], rsp[4], rsp[5], rsp[6], rsp[7]
            };
            ch_mt7668_queue_acl_frame(s, 1, out, sizeof(out));
        }
        if (local_cid) {
            /* Ask the initiator to configure the reverse direction too. */
            uint8_t cfg[8] = {
                0x04, (uint8_t)(0x40 + slot), 4, 0,
                remote_cid & 0xff, remote_cid >> 8, 0, 0
            };
            ch_mt7668_queue_acl_frame(s, 1, cfg, sizeof(cfg));
        }
        return;
    }
    case 0x04: { /* Configuration Request */
        uint16_t dcid;
        uint16_t scid = 0;
        uint8_t rsp[10];

        if (slen < 4) {
            return;
        }
        dcid = data[0] | ((uint16_t)data[1] << 8);
        for (unsigned i = 0; i < CH_MT7668_L2CAP_CHANNELS; i++) {
            if (s->l2cap[i].used && s->l2cap[i].local_cid == dcid) {
                scid = s->l2cap[i].remote_cid;
                break;
            }
        }
        if (!scid) {
            scid = dcid;
        }
        rsp[0] = 0x05;
        rsp[1] = id;
        rsp[2] = 6;
        rsp[3] = 0;
        rsp[4] = scid & 0xff;
        rsp[5] = scid >> 8;
        rsp[6] = 0;
        rsp[7] = 0;
        rsp[8] = 0;
        rsp[9] = 0;
        ch_mt7668_queue_acl_frame(s, 1, rsp, sizeof(rsp));
        return;
    }
    case 0x05: /* Configuration Response: accepted; no state needed yet. */
        return;
    case 0x06: { /* Disconnection Request */
        if (slen >= 4) {
            uint16_t dcid = data[0] | ((uint16_t)data[1] << 8);
            uint8_t rsp[8] = {
                0x07, id, 4, 0, data[0], data[1], data[2], data[3]
            };
            for (unsigned i = 0; i < CH_MT7668_L2CAP_CHANNELS; i++) {
                if (s->l2cap[i].used && s->l2cap[i].local_cid == dcid) {
                    if (s->hid_control_remote_cid == s->l2cap[i].remote_cid) {
                        s->hid_control_remote_cid = 0;
                    }
                    if (s->hid_interrupt_remote_cid == s->l2cap[i].remote_cid) {
                        s->hid_interrupt_remote_cid = 0;
                    }
                    s->l2cap[i].used = false;
                    break;
                }
            }
            ch_mt7668_queue_acl_frame(s, 1, rsp, sizeof(rsp));
        }
        return;
    }
    case 0x0a: { /* Information Request */
        uint16_t type = slen >= 2 ? data[0] | ((uint16_t)data[1] << 8) : 0;
        uint8_t rsp[12] = {
            0x0b, id, 8, 0,
            type & 0xff, type >> 8, 0, 0,
            0, 0, 0, 0
        };
        if (type == 1) { /* connectionless MTU */
            rsp[2] = 6;
            rsp[8] = 0xff;
            rsp[9] = 0x02;
            ch_mt7668_queue_acl_frame(s, 1, rsp, 10);
        } else {
            /* Extended feature mask: no enhanced retransmission/streaming. */
            ch_mt7668_queue_acl_frame(s, 1, rsp, sizeof(rsp));
        }
        return;
    }
    default: { /* Command Reject, reason 0: command not understood. */
        uint8_t rsp[6] = { 0x01, id, 2, 0, 0, 0 };
        ch_mt7668_queue_acl_frame(s, 1, rsp, sizeof(rsp));
        return;
    }
    }
}

#define CH_MT7668_HID_INJECT_PATH "/tmp/ch-bt-hid-inject"

enum {
    CH_MT7668_HID_KEY_NONE = 0,
    CH_MT7668_HID_KEY_KEYBOARD = 1,
    CH_MT7668_HID_KEY_CONSUMER = 2,
};

static void ch_mt7668_queue_hid_key(ChMt7668State *s, bool press)
{
    if (s->hid_key_kind == CH_MT7668_HID_KEY_KEYBOARD) {
        uint8_t report[10] = {
            0xa1, 0x01, /* HIDP DATA input, boot keyboard report ID */
            0x00, 0x00, /* modifiers, reserved */
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        if (press) {
            report[4] = s->hid_key_usage & 0xff;
        }
        ch_mt7668_queue_acl_frame(s, s->hid_interrupt_remote_cid,
                                  report, sizeof(report));
    } else if (s->hid_key_kind == CH_MT7668_HID_KEY_CONSUMER) {
        uint8_t report[4] = {
            0xa1, 0x02, /* HIDP DATA input, consumer-control report ID */
            0x00, 0x00
        };
        if (press) {
            report[2] = s->hid_key_usage & 0xff;
            report[3] = s->hid_key_usage >> 8;
        }
        ch_mt7668_queue_acl_frame(s, s->hid_interrupt_remote_cid,
                                  report, sizeof(report));
    }
}

static bool ch_mt7668_read_hid_inject(ChMt7668State *s)
{
    const char *configured = g_getenv("CH_USB_MT_HID_INJECT_FILE");
    const char *path = configured && *configured ? configured :
                       CH_MT7668_HID_INJECT_PATH;
    char token[64];
    FILE *f = fopen(path, "r");
    char *end = NULL;
    unsigned long usage;

    if (!f) {
        return false;
    }
    token[0] = 0;
    if (fscanf(f, "%63s", token) != 1) {
        fclose(f);
        unlink(path);
        return false;
    }
    fclose(f);
    unlink(path);

    if ((token[0] == 'c' || token[0] == 'C') && token[1]) {
        usage = strtoul(token + 1, &end, 16);
        if (!end || *end || usage > 0xffff) {
            return false;
        }
        s->hid_key_kind = CH_MT7668_HID_KEY_CONSUMER;
    } else {
        usage = strtoul(token, &end, 16);
        if (!end || *end || usage > 0xff) {
            return false;
        }
        s->hid_key_kind = CH_MT7668_HID_KEY_KEYBOARD;
    }
    s->hid_key_usage = usage;
    return true;
}

static void ch_mt7668_hid_timer_cb(void *opaque)
{
    ChMt7668State *s = opaque;

    if (!s->acl_connected || !s->hid_interrupt_remote_cid) {
        return;
    }
    if (s->hid_key_phase) {
        ch_mt7668_queue_hid_key(s, false);
        s->hid_key_phase = 0;
        s->hid_key_kind = CH_MT7668_HID_KEY_NONE;
        timer_mod(s->hid_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 80);
        if (ch_mt7668_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP, "usb-mt7668: hid key release injected\n");
        }
        return;
    }

    if (ch_mt7668_read_hid_inject(s)) {
        ch_mt7668_queue_hid_key(s, true);
        s->hid_key_phase = 1;
        timer_mod(s->hid_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 120);
        if (ch_mt7668_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "usb-mt7668: hid key press injected kind=%u usage=%x\n",
                          s->hid_key_kind, s->hid_key_usage);
        }
    } else {
        timer_mod(s->hid_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
    }
}

static void ch_mt7668_handle_hid_control(ChMt7668State *s,
                                         const uint8_t *data, unsigned len)
{
    uint8_t type;

    if (!len || !s->hid_control_remote_cid) {
        return;
    }
    type = data[0] & 0xf0;
    if (type == 0x60) { /* GET_PROTOCOL: report protocol mode. */
        uint8_t rsp[2] = { 0xa0, 0x01 };
        ch_mt7668_queue_acl_frame(s, s->hid_control_remote_cid,
                                  rsp, sizeof(rsp));
    } else if (type == 0x80) { /* GET_IDLE: no idle rate limiting. */
        uint8_t rsp[2] = { 0xa0, 0x00 };
        ch_mt7668_queue_acl_frame(s, s->hid_control_remote_cid,
                                  rsp, sizeof(rsp));
    } else if (type == 0x50 || type == 0x70 || type == 0x90) {
        /* SET report/protocol/idle are all acceptable for this simple
         * always-report-mode keyboard. Handshake: successful. */
        uint8_t handshake = 0x00;
        ch_mt7668_queue_acl_frame(s, s->hid_control_remote_cid,
                                  &handshake, sizeof(handshake));
    } else if (type == 0x40) {
        /* GET_REPORT is optional here; report that this request is not
         * supported rather than leaving the host waiting forever. */
        uint8_t handshake = 0x03;
        ch_mt7668_queue_acl_frame(s, s->hid_control_remote_cid,
                                  &handshake, sizeof(handshake));
    } else if (ch_mt7668_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP,
                      "usb-mt7668: hid control len=%u hdr=%02x\n",
                      len, data[0]);
    }
}

static void ch_mt7668_queue_num_completed(ChMt7668State *s)
{
    uint8_t event[7] = {
        0x13, 0x05, 0x01,
        s->acl_handle & 0xff, s->acl_handle >> 8,
        0x01, 0x00
    };

    if (s->acl_connected) {
        ch_mt7668_queue_hci_event(s, event, sizeof(event));
    }
}

static void ch_mt7668_handle_acl(ChMt7668State *s,
                                 const uint8_t *acl, unsigned len)
{
    unsigned hci_len, l2len;
    uint16_t cid;

    if (len < 8) {
        return;
    }
    hci_len = acl[2] | ((unsigned)acl[3] << 8);
    if (hci_len + 4 > len) {
        return;
    }
    l2len = acl[4] | ((unsigned)acl[5] << 8);
    cid = acl[6] | ((uint16_t)acl[7] << 8);
    if (l2len + 4 > hci_len) {
        return;
    }
    if (cid == 1) {
        ch_mt7668_handle_l2cap_signal(s, acl + 8, l2len);
    } else {
        uint16_t psm = 0;
        uint16_t remote_cid = cid;
        for (unsigned i = 0; i < CH_MT7668_L2CAP_CHANNELS; i++) {
            if (s->l2cap[i].used && s->l2cap[i].local_cid == cid) {
                psm = s->l2cap[i].psm;
                remote_cid = s->l2cap[i].remote_cid;
                break;
            }
        }
        if (psm == 1) {
            ch_mt7668_handle_sdp(s, remote_cid, acl + 8, l2len);
        } else if (psm == 0x11) {
            ch_mt7668_handle_hid_control(s, acl + 8, l2len);
        } else if (psm == 0x13 && ch_mt7668_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "usb-mt7668: hid interrupt tx len=%u\n", l2len);
        } else if (ch_mt7668_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "usb-mt7668: l2cap tx cid=%04x psm=%04x len=%u\n",
                          cid, psm, l2len);
        }
    }
    ch_mt7668_queue_num_completed(s);
}

static void ch_mt7668_reset_acl_state(ChMt7668State *s)
{
    s->hid_control_remote_cid = 0;
    s->hid_interrupt_remote_cid = 0;
    s->hid_input_armed = false;
    s->hid_key_phase = 0;
    s->hid_key_kind = CH_MT7668_HID_KEY_NONE;
    s->hid_key_usage = 0;
    s->l2cap_next_cid = 0;
    s->acl_rx_head = 0;
    s->acl_rx_count = 0;
    memset(s->acl_rx_len, 0, sizeof(s->acl_rx_len));
    memset(s->l2cap, 0, sizeof(s->l2cap));
    if (s->hid_timer) {
        timer_del(s->hid_timer);
    }
}

static void ch_mt7668_handle_hci(ChMt7668State *s,
                                 const uint8_t *cmd, unsigned len)
{
    uint8_t ret[80] = { 0 };
    uint16_t opcode;
    unsigned rlen = 1; /* Most successful commands return one status byte. */

    if (len < 2) {
        return;
    }
    opcode = cmd[0] | ((uint16_t)cmd[1] << 8);

    if (ch_mt7668_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP,
                      "usb-mt7668: hci cmd ogf=%02x ocf=%03x opcode=%04x len=%u data=",
                      opcode >> 10, opcode & 0x3ff, opcode, len);
        for (unsigned i = 0; i < len && i < 32; i++) {
            qemu_log_mask(LOG_UNIMP, "%02x", cmd[i]);
        }
        qemu_log_mask(LOG_UNIMP, "\n");
    }

    switch (opcode) {
    case 0x0401: { /* HCI_Inquiry */
        static const uint8_t peer_bdaddr[6] = {
            0x66, 0x55, 0x44, 0x33, 0x22, 0x11
        };
        static const uint8_t inquiry_complete[] = { 0x01, 0x01, 0x00 };
        static const char peer_name[] = "MTKRC";
        uint8_t result[2 + 255] = { 0 };

        ch_mt7668_queue_hci_cs(s, opcode);
        /* The stock middleware selects extended inquiry mode. Report one
         * deterministic remote-control-class peer, then completion. This is
         * still a discovery facade only; no ACL connection exists yet. */
        if (s->inquiry_mode == 2) {
            size_t name_len = sizeof(peer_name) - 1;
            size_t eir_len = 2 + name_len;
            result[0] = 0x2f;
            result[1] = 255;
            result[2] = 1;
            memcpy(result + 3, peer_bdaddr, sizeof(peer_bdaddr));
            result[9] = 1;       /* page-scan repetition mode R1 */
            result[10] = 0;      /* reserved */
            result[11] = 0x0c;   /* remote-control peripheral CoD 0x00250c */
            result[12] = 0x25;
            result[13] = 0x00;
            result[16] = 0xd8;   /* RSSI -40 dBm */
            result[17] = 1 + name_len;
            result[18] = 0x09;   /* complete local name */
            memcpy(result + 19, peer_name, name_len);
            (void)eir_len;
            ch_mt7668_queue_hci_event(s, result, sizeof(result));
        } else {
            uint8_t rssi_result[17] = {
                0x22, 15, 1,
                peer_bdaddr[0], peer_bdaddr[1], peer_bdaddr[2],
                peer_bdaddr[3], peer_bdaddr[4], peer_bdaddr[5],
                1, 0, 0x0c, 0x25, 0x00, 0, 0, 0xd8
            };
            ch_mt7668_queue_hci_event(s, rssi_result, sizeof(rssi_result));
        }
        ch_mt7668_queue_hci_event(s, inquiry_complete,
                                  sizeof(inquiry_complete));
        return;
    }
    case 0x0403: /* HCI_Periodic_Inquiry_Mode */
    case 0x0409: /* HCI_Accept_Connection_Request */
        ch_mt7668_queue_hci_cs(s, opcode);
        return;
    case 0x0405: /* HCI_Create_Connection */
        ch_mt7668_queue_hci_cs(s, opcode);
        if (len >= 9) {
            memcpy(s->acl_bdaddr, cmd + 3, 6);
        } else {
            static const uint8_t peer_bdaddr[6] = {
                0x66, 0x55, 0x44, 0x33, 0x22, 0x11
            };
            memcpy(s->acl_bdaddr, peer_bdaddr, 6);
        }
        s->acl_handle = 1;
        ch_mt7668_reset_acl_state(s);
        s->acl_connected = true;
        ch_mt7668_queue_peer_event(s, 0x03, 0);
        return;
    case 0x040f: /* HCI_Change_Connection_Packet_Type */
        ch_mt7668_queue_hci_cs(s, opcode);
        ch_mt7668_queue_peer_event(s, 0x1d, 0);
        return;
    case 0x0406: /* HCI_Disconnect */
        ch_mt7668_queue_hci_cs(s, opcode);
        if (s->acl_connected) {
            s->acl_connected = false;
            ch_mt7668_reset_acl_state(s);
            ch_mt7668_queue_peer_event(s, 0x05, 0);
        }
        return;
    case 0x0411: /* HCI_Authentication_Requested */
        ch_mt7668_queue_hci_cs(s, opcode);
        ch_mt7668_queue_peer_event(s, 0x17, 0); /* no stored key yet */
        return;
    case 0x0413: /* HCI_Set_Connection_Encryption */
        ch_mt7668_queue_hci_cs(s, opcode);
        ch_mt7668_queue_peer_event(s, 0x08, 0);
        return;
    case 0x0419: /* HCI_Remote_Name_Request */
        ch_mt7668_queue_hci_cs(s, opcode);
        if (len >= 9) {
            memcpy(s->acl_bdaddr, cmd + 3, 6);
        }
        ch_mt7668_queue_peer_event(s, 0x07, 0);
        return;
    case 0x041b: /* HCI_Read_Remote_Supported_Features */
        ch_mt7668_queue_hci_cs(s, opcode);
        ch_mt7668_queue_peer_event(s, 0x0b, 0);
        return;
    case 0x041c: /* HCI_Read_Remote_Extended_Features */
        ch_mt7668_queue_hci_cs(s, opcode);
        s->remote_ext_page = len > 5 ? cmd[5] : 0;
        ch_mt7668_queue_peer_event(s, 0x23, 0);
        return;
    case 0x041d: /* HCI_Read_Remote_Version_Information */
        ch_mt7668_queue_hci_cs(s, opcode);
        ch_mt7668_queue_peer_event(s, 0x0c, 0);
        return;
    case 0x041f: /* HCI_Read_Clock_Offset */
        ch_mt7668_queue_hci_cs(s, opcode);
        ch_mt7668_queue_peer_event(s, 0x1c, 0);
        return;
    case 0x040c: { /* HCI_Link_Key_Negative_Reply: start SSP. */
        ret[0] = 0;
        memcpy(ret + 1, s->acl_bdaddr, 6);
        ch_mt7668_queue_hci_cc(s, opcode, ret, 7);
        ch_mt7668_queue_peer_event(s, 0x31, 0);
        return;
    }
    case 0x042b: { /* HCI_IO_Capability_Reply */
        ret[0] = 0;
        memcpy(ret + 1, s->acl_bdaddr, 6);
        ch_mt7668_queue_hci_cc(s, opcode, ret, 7);
        /* Both peers can display/confirm: use numeric comparison. The host
         * answers with HCI_User_Confirmation_Reply, which completes SSP. */
        ch_mt7668_queue_peer_event(s, 0x32, 0);
        ch_mt7668_queue_peer_event(s, 0x33, 0);
        return;
    }
    case 0x042c: { /* HCI_User_Confirmation_Reply */
        ret[0] = 0;
        memcpy(ret + 1, s->acl_bdaddr, 6);
        ch_mt7668_queue_hci_cc(s, opcode, ret, 7);
        ch_mt7668_queue_peer_event(s, 0x36, 0);
        ch_mt7668_queue_peer_event(s, 0x18, 0);
        ch_mt7668_queue_peer_event(s, 0x06, 0);
        return;
    }
    case 0x040b: /* HCI_Link_Key_Reply */
        ret[0] = 0;
        memcpy(ret + 1, s->acl_bdaddr, 6);
        ch_mt7668_queue_hci_cc(s, opcode, ret, 7);
        ch_mt7668_queue_peer_event(s, 0x06, 0);
        return;
    case 0x042d: /* HCI_User_Confirmation_Negative_Reply */
    case 0x042e: /* HCI_User_Passkey_Reply */
    case 0x042f: /* HCI_User_Passkey_Negative_Reply */
    case 0x0430: /* HCI_Remote_OOB_Data_Reply */
    case 0x0433: /* HCI_Remote_OOB_Data_Negative_Reply */
    case 0x0434: /* HCI_IO_Capability_Negative_Reply */
        ret[0] = 0;
        memcpy(ret + 1, s->acl_bdaddr, 6);
        ch_mt7668_queue_hci_cc(s, opcode, ret, 7);
        return;

    case 0x0c03: /* HCI_Reset */
        s->bt_powered = false;
        s->acl_connected = false;
        ch_mt7668_reset_acl_state(s);
        s->intr_head = 0;
        s->intr_count = 0;
        memset(s->intr_len, 0, sizeof(s->intr_len));
        ch_mt7668_queue_hci_cc_status(s, opcode);
        return;

    case 0x1001: { /* HCI_Read_Local_Version_Information */
        ret[0] = 0;      /* success */
        ret[1] = 9;      /* Bluetooth core specification 5.1 */
        ret[2] = 0;      /* HCI revision */
        ret[3] = 9;      /* LMP/PAL version */
        ret[4] = 0xe5;   /* MediaTek manufacturer, little endian */
        ret[5] = 0x02;
        ret[6] = 0x01;   /* LMP subversion */
        ret[7] = 0x00;
        rlen = 9;
        break;
    }
    case 0x1002: { /* HCI_Read_Local_Supported_Commands */
        memset(ret, 0xff, sizeof(ret));
        ret[0] = 0;      /* success; report broad controller support */
        rlen = 1 + 64;
        break;
    }
    case 0x1003: { /* HCI_Read_Local_Supported_Features */
        static const uint8_t features[8] = {
            0xbf, 0xff, 0x8f, 0xfe, 0xdb, 0xff, 0x7b, 0x87
        };
        memcpy(ret + 1, features, sizeof(features));
        rlen = 1 + sizeof(features);
        break;
    }
    case 0x1004: { /* HCI_Read_Local_Extended_Features */
        static const uint8_t features[8] = {
            0xbf, 0xff, 0x8f, 0xfe, 0xdb, 0xff, 0x7b, 0x87
        };
        ret[1] = len > 3 ? cmd[3] : 0; /* requested page number */
        ret[2] = 1;                    /* maximum page number */
        memcpy(ret + 3, features, sizeof(features));
        rlen = 1 + 2 + sizeof(features);
        break;
    }
    case 0x1005: { /* HCI_Read_Buffer_Size */
        ret[0] = 0;
        ret[1] = 0xfd;   /* ACL packet length 1021 */
        ret[2] = 0x03;
        ret[3] = 64;     /* SCO packet length */
        ret[4] = 10;     /* total ACL buffers */
        ret[5] = 0;
        ret[6] = 8;      /* total SCO buffers */
        ret[7] = 0;
        rlen = 8;
        break;
    }
    case 0x1009: { /* HCI_Read_BD_ADDR */
        static const uint8_t bdaddr[6] = { 0x01, 0x00, 0x68, 0x76, 0x00, 0x02 };
        memcpy(ret + 1, bdaddr, sizeof(bdaddr));
        rlen = 1 + sizeof(bdaddr);
        break;
    }
    case 0x100a: { /* HCI_Read_Data_Block_Size */
        ret[0] = 0;
        ret[1] = 0xfd;   /* maximum ACL data packet length */
        ret[2] = 0x03;
        ret[3] = 0xfd;   /* data block length */
        ret[4] = 0x03;
        ret[5] = 10;     /* total data blocks */
        ret[6] = 0;
        rlen = 7;
        break;
    }
    case 0x100b: /* HCI_Read_Local_Supported_Codecs: no optional codecs. */
        ret[0] = 0;
        ret[1] = 0;      /* standard codec count */
        ret[2] = 0;      /* vendor-specific codec count */
        rlen = 3;
        break;
    case 0x0c14: { /* HCI_Read_Local_Name */
        static const char name[] = "CHiQ MT7668";
        memcpy(ret + 1, name, sizeof(name));
        rlen = 1 + 248;
        break;
    }
    case 0x0c17: /* HCI_Read_Page_Timeout */
        ret[1] = 0x00;
        ret[2] = 0x20;
        rlen = 3;
        break;
    case 0x0c19: /* HCI_Read_Scan_Enable */
        ret[1] = 0;
        rlen = 2;
        break;
    case 0x0c1b: /* HCI_Read_Page_Scan_Activity */
    case 0x0c1d: /* HCI_Read_Inquiry_Scan_Activity */
        ret[1] = 0x00;
        ret[2] = 0x10;
        ret[3] = 0x00;
        ret[4] = 0x10;
        rlen = 5;
        break;
    case 0x0c23: /* HCI_Read_Class_of_Device */
        ret[1] = 0x04;   /* Audio/Video major class */
        ret[2] = 0x18;   /* television/video device */
        ret[3] = 0x0c;
        rlen = 4;
        break;
    case 0x0c25: /* HCI_Read_Voice_Setting */
        ret[1] = 0x60;
        ret[2] = 0x00;
        rlen = 3;
        break;
    case 0x0c39: /* HCI_Read_Current_IAC_LAP */
        ret[1] = 1;      /* one current IAC: GIAC */
        ret[2] = 0x33;
        ret[3] = 0x8b;
        ret[4] = 0x9e;
        rlen = 5;
        break;
    case 0x0c45: /* HCI_Write_Inquiry_Mode */
        s->inquiry_mode = len > 3 ? cmd[3] : 0;
        ch_mt7668_queue_hci_cc_status(s, opcode);
        return;
    case 0x0c52: /* HCI_Write_Extended_Inquiry_Response */
    case 0x0c56: /* HCI_Write_Simple_Pairing_Mode */
    case 0x0c63: /* HCI_Set_Event_Mask_Page_2 */
    case 0x0c6d: /* HCI_Write_LE_Host_Support */
    case 0x080f: /* HCI_Write_Default_Link_Policy_Settings */
    case 0x0c01: /* HCI_Set_Event_Mask */
    case 0x0c05: /* HCI_Set_Event_Filter */
    case 0x0c13: /* HCI_Write_Local_Name */
    case 0x0c18: /* HCI_Write_Page_Timeout */
    case 0x0c1a: /* HCI_Write_Scan_Enable */
    case 0x0c1c: /* HCI_Write_Page_Scan_Activity */
    case 0x0c1e: /* HCI_Write_Inquiry_Scan_Activity */
    case 0x0c20: /* HCI_Write_Authentication_Enable */
    case 0x0c24: /* HCI_Write_Class_of_Device */
    case 0x0c26: /* HCI_Write_Voice_Setting */
    case 0x0c28: /* HCI_Write_Automatic_Flush_Timeout */
    case 0x0c31: /* HCI_Write_SCO_Flow_Control_Enable */
    case 0x0c33: /* HCI_Host_Buffer_Size */
    case 0x0c3a: /* HCI_Write_Current_IAC_LAP */
    case 0x0c47: /* HCI_Write_Page_Scan_Type */
    case 0x0c43: /* HCI_Write_Inquiry_Scan_Type */
        ch_mt7668_queue_hci_cc_status(s, opcode);
        return;

    case 0x2001: /* HCI_LE_Set_Event_Mask */
    case 0x2005: /* HCI_LE_Set_Random_Address */
    case 0x2006: /* HCI_LE_Set_Advertising_Parameters */
    case 0x2008: /* HCI_LE_Set_Advertising_Data */
    case 0x2009: /* HCI_LE_Set_Scan_Response_Data */
    case 0x200a: /* HCI_LE_Set_Advertise_Enable */
    case 0x200b: /* HCI_LE_Set_Scan_Parameters */
    case 0x200c: /* HCI_LE_Set_Scan_Enable */
    case 0x2022: /* HCI_LE_Set_Data_Length */
    case 0x2024: /* HCI_LE_Write_Suggested_Default_Data_Length */
    case 0x2029: /* HCI_LE_Clear_Resolving_List */
    case 0x202d: /* HCI_LE_Set_Address_Resolution_Enable */
    case 0x202e: /* HCI_LE_Set_Resolvable_Private_Address_Timeout */
    case 0x2031: /* HCI_LE_Set_Default_PHY */
    case 0x2041: /* HCI_LE_Set_Extended_Scan_Parameters */
    case 0x2036: /* HCI_LE_Set_Extended_Advertising_Parameters */
    case 0x2039: /* HCI_LE_Set_Extended_Advertising_Enable */
    case 0x2042: /* HCI_LE_Set_Extended_Scan_Enable */
        ch_mt7668_queue_hci_cc_status(s, opcode);
        return;
    case 0x2002: /* HCI_LE_Read_Buffer_Size */
        ret[0] = 0;
        ret[1] = 251;
        ret[2] = 0;
        ret[3] = 4;
        rlen = 4;
        break;
    case 0x2003: /* HCI_LE_Read_Local_Supported_Features */
        ret[0] = 0;
        ret[1] = 0xff;   /* Broad BT4.2/5.0 LE controller feature set */
        rlen = 9;
        break;
    case 0x2007: /* HCI_LE_Read_Advertising_Channel_TX_Power */
        ret[1] = 0;
        rlen = 2;
        break;
    case 0x200f: /* HCI_LE_Read_White_List_Size */
        ret[1] = 16;
        rlen = 2;
        break;
    case 0x2010: /* HCI_LE_Clear_White_List */
        ch_mt7668_queue_hci_cc_status(s, opcode);
        return;
    case 0x2018: { /* HCI_LE_Rand */
        for (unsigned i = 1; i < 9; i++) {
            ret[i] = 0x30 + i + opcode;
        }
        rlen = 9;
        break;
    }
    case 0x201c: /* HCI_LE_Read_Supported_States */
        memset(ret + 1, 0xff, 8);
        rlen = 9;
        break;
    case 0x2023: /* HCI_LE_Read_Suggested_Default_Data_Length */
        ret[1] = 251;
        ret[2] = 0;
        ret[3] = 0x48;
        ret[4] = 0x08;
        rlen = 5;
        break;
    case 0x202a: /* HCI_LE_Read_Resolving_List_Size */
        ret[1] = 16;
        rlen = 2;
        break;
    case 0x202f: /* HCI_LE_Read_Maximum_Data_Length */
        ret[1] = 251;
        ret[2] = 0;
        ret[3] = 0x48;
        ret[4] = 0x08;
        rlen = 5;
        break;
    case 0x203b: /* HCI_LE_Read_Number_of_Supported_Advertising_Sets */
        ret[1] = 1;
        rlen = 2;
        break;
    case 0x203a: /* HCI_LE_Read_Maximum_Advertising_Data_Length */
        ret[1] = 31;
        ret[2] = 0;
        rlen = 3;
        break;
    case 0xfc7a: /* MTK TCI sleep setup used by the stock USB driver. */
        ch_mt7668_queue_hci_cc_status(s, opcode);
        return;
    case 0xfc5c: { /* MTK APCF-reserved setup; completion carries padding. */
        static const uint8_t apcf_event[] = {
            0x0e, 0x06, 0x01, 0x5c, 0xfc, 0x00, 0x00, 0x00
        };
        ch_mt7668_queue_hci_event(s, apcf_event, sizeof(apcf_event));
        return;
    }
    case 0xfd53: { /* MTK vendor capability query; report a zeroed bitmap. */
        uint8_t vendor_event[20] = {
            0x0e, 0x12, 0x01, 0x53, 0xfd, 0x00
        };
        ch_mt7668_queue_hci_event(s, vendor_event, sizeof(vendor_event));
        return;
    }
    default:
        /* Vendor command or an op not needed by the current probe. Treat it
         * as successful so the Bluetooth stack remains non-blocking, but log
         * it under CH_USB_MT_TRACE for the runtime-data-path bring-up. */
        if (ch_mt7668_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "usb-mt7668: unknown hci opcode=%04x len=%u data=",
                          opcode, len);
            for (unsigned i = 0; i < len && i < 32; i++) {
                qemu_log_mask(LOG_UNIMP, "%02x", cmd[i]);
            }
            qemu_log_mask(LOG_UNIMP, "\n");
        }
        break;
    }

    ch_mt7668_queue_hci_cc(s, opcode, ret, rlen);
}

static uint16_t ch_mt7668_le16(const uint8_t *p)
{
    return p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t ch_mt7668_le32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) |
        ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ch_mt7668_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = v >> 8;
}

static void ch_mt7668_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = v >> 24;
}

static void ch_mt7668_queue_wifi_event(ChMt7668State *s,
                                       uint8_t event_id, uint8_t seq,
                                       const uint8_t *payload,
                                       unsigned payload_len)
{
    uint8_t event[CH_MT7668_WIFI_EVENT_MAX] = { 0 };
    unsigned event_len = 24 + payload_len;
    unsigned usb_len;
    unsigned slot;

    /* INIT_HIF_RX_HEADER_T is 24 bytes. USB packets additionally carry a
     * four-byte trailing CSO/padding word after DWORD alignment. */
    usb_len = ((event_len + 3) & ~3u) + 4;
    if (usb_len > sizeof(event) ||
            s->wifi_count == CH_MT7668_WIFI_QUEUE_LEN) {
        return;
    }

    ch_mt7668_put_le16(event + 16, event_len);
    ch_mt7668_put_le16(event + 18, 0xe000);
    event[20] = event_id;
    event[21] = seq;
    if (payload_len) {
        memcpy(event + 24, payload, payload_len);
    }

    slot = (s->wifi_head + s->wifi_count) % CH_MT7668_WIFI_QUEUE_LEN;
    memcpy(s->wifi_queue[slot], event, usb_len);
    s->wifi_len[slot] = usb_len;
    s->wifi_count++;
}

static void ch_mt7668_queue_init_result(ChMt7668State *s, uint8_t seq)
{
    uint8_t payload[4] = { 0 };

    ch_mt7668_queue_wifi_event(s, MT7668_INIT_EVENT_CMD_RESULT,
                               seq, payload, sizeof(payload));
}


/* Runtime events use the normal HW_MAC_RX_DESC + WIFI_EVENT format, unlike
 * the 24-byte INIT_HIF_RX_HEADER_T used only while downloading firmware. */
static void ch_mt7668_queue_wifi_rx_event(ChMt7668State *s,
                                          uint8_t event_id, uint8_t seq,
                                          const uint8_t *payload,
                                          unsigned payload_len)
{
    uint8_t event[CH_MT7668_WIFI_EVENT_MAX] = { 0 };
    unsigned rx_len = 16 + 12 + payload_len;
    unsigned usb_len;
    unsigned slot;

    usb_len = ((rx_len + 3) & ~3u) + 4;
    if (usb_len > sizeof(event) ||
            s->wifi_count == CH_MT7668_WIFI_QUEUE_LEN) {
        return;
    }

    /* HW_MAC_RX_DESC_T: byte count covers the RXD itself plus the event. */
    ch_mt7668_put_le16(event + 0, rx_len);
    ch_mt7668_put_le16(event + 2, 0xe000); /* RXM_RXD_PKT_TYPE_SW_EVENT */

    /* WIFI_EVENT_T without its embedded RXD: length starts at u2PacketLength
     * and covers only the event header (12 bytes) plus payload. */
    ch_mt7668_put_le16(event + 16, 12 + payload_len);
    ch_mt7668_put_le16(event + 18, 0xe000);
    event[20] = event_id;
    event[21] = seq;
    event[22] = 1;
    if (payload_len) {
        memcpy(event + 28, payload, payload_len);
    }

    slot = (s->wifi_head + s->wifi_count) % CH_MT7668_WIFI_QUEUE_LEN;
    memcpy(s->wifi_queue[slot], event, usb_len);
    s->wifi_len[slot] = usb_len;
    s->wifi_count++;
}

static void ch_mt7668_queue_nic_capability(ChMt7668State *s, uint8_t seq)
{
    uint8_t payload[116] = { 0 };
    static const uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x76, 0x68 };
    static const uint8_t date[16] = "2026121400000000";

    ch_mt7668_put_le16(payload + 0, 0x7668); /* product id */
    ch_mt7668_put_le16(payload + 2, 0x0001); /* firmware version */
    ch_mt7668_put_le16(payload + 4, 0x0001); /* driver version */
    payload[6] = 0;     /* 5 GHz enabled */
    payload[7] = 1;     /* EEPROM/EFuse present */
    memcpy(payload + 8, mac, sizeof(mac));
    payload[15] = 0;    /* AC capable */
    payload[16] = 1;    /* RF version */
    payload[17] = 1;    /* PHY version */
    memcpy(payload + 20, date, sizeof(date));
    /* Feature flags are deliberately zero. In particular this prevents the
     * driver from entering the optional NIC_CAPABILITY_V2 query path until
     * the compact capability subset is validated. */
    memcpy(payload + 68, "N9\0\0", 4);
    ch_mt7668_queue_wifi_rx_event(s, 0x01, seq, payload, sizeof(payload));
}

static void ch_mt7668_handle_wifi_runtime_cmd(ChMt7668State *s,
                                              const uint8_t *buf,
                                              unsigned len)
{
    uint8_t cid, pkt_type, set_query, seq;

    if (len < 40) {
        return;
    }

    cid = buf[36];
    pkt_type = buf[37];
    set_query = buf[38];
    seq = buf[39];

    if (ch_mt7668_trace_enabled()) {
        unsigned payload_len = len > 44 ? len - 44 : 0;
        unsigned dump_len = payload_len < 24 ? payload_len : 24;

        qemu_log_mask(LOG_UNIMP,
                      "usb-mt7668: wifi cmd cid=%02x type=%02x sq=%u seq=%02x len=%u data=",
                      cid, pkt_type, set_query, seq, len);
        for (unsigned i = 0; i < dump_len; i++) {
            qemu_log_mask(LOG_UNIMP, "%02x", buf[44 + i]);
        }
        qemu_log_mask(LOG_UNIMP, "\n");
    }

    if (cid == 0x80 && !set_query) { /* CMD_ID_GET_NIC_CAPABILITY */
        ch_mt7668_queue_nic_capability(s, seq);
        return;
    }

    if (cid == 0x03 && set_query) { /* CMD_ID_SCAN_REQ_V2 */
        uint8_t done[340] = { 0 };

        /* EVENT_SCAN_DONE: sequence, one completed channel, final firmware
         * scan state (7), version 3, no sparse-channel information. */
        done[0] = len > 64 ? buf[64] : seq;
        done[4] = 1;
        done[5] = 7;
        done[6] = 3;
        ch_mt7668_queue_wifi_rx_event(s, 0x0d, seq, done, sizeof(done));
        return;
    }

    /* Most set commands only need a sequence-matching event whose ID is not
     * claimed by the driver's unsolicited-event table. Query payloads that
     * need real contents are added above as the initialization sequence is
     * characterized. */
    ch_mt7668_queue_wifi_rx_event(s, 0, seq, NULL, 0);
}

/* Respond to the small INIT command set used by wlan_mt7668_usb during ROM
 * firmware download. This is a deterministic firmware-download facade: it
 * accepts image blocks, acknowledges command completion, and answers the
 * few register/semaphore queries needed for the stock driver probe. */
static void ch_mt7668_handle_wifi_init_cmd(ChMt7668State *s,
                                           const uint8_t *buf,
                                           unsigned len)
{
    uint8_t cid, seq;

    if (len < 64 || ch_mt7668_le16(buf + 2) != 0x8000) {
        return;
    }

    cid = buf[36];
    seq = buf[39];

    if (ch_mt7668_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP,
                      "usb-mt7668: wifi init cmd cid=%02x seq=%02x len=%u\n",
                      cid, seq, len);
    }

    switch (cid) {
    case MT7668_INIT_CMD_ACCESS_REG:
        if (len >= 76) {
            uint8_t set_query = buf[64];
            uint32_t addr = ch_mt7668_le32(buf + 68);
            uint32_t value = ch_mt7668_le32(buf + 72);

            if (set_query == 0) {
                uint8_t payload[8];

                value = ch_mt7668_reg_read(s, addr);
                ch_mt7668_put_le32(payload, addr);
                ch_mt7668_put_le32(payload + 4, value);
                ch_mt7668_queue_wifi_event(s, MT7668_INIT_EVENT_ACCESS_REG,
                                           seq, payload, sizeof(payload));
            } else {
                ch_mt7668_reg_write(s, addr, value);
                ch_mt7668_queue_init_result(s, seq);
            }
            return;
        }
        break;
    case MT7668_INIT_CMD_WIFI_START:
    case MT7668_INIT_CMD_DECOMPRESSED_WIFI_START:
        if (len >= 72) {
            uint32_t override = ch_mt7668_le32(buf + 64);

            if (ch_mt7668_trace_enabled()) {
                qemu_log_mask(LOG_UNIMP,
                              "usb-mt7668: wifi start override=%x\n", override);
            }
            if (override & MT7668_START_WORKING_PDA_OPTION) {
                s->wifi_ready_bits |= WIFI_FUNC_CR4_READY;
            } else {
                s->wifi_ready_bits |= WIFI_FUNC_N9_DONE;
            }
        }
        ch_mt7668_queue_init_result(s, seq);
        return;
    case MT7668_INIT_CMD_DOWNLOAD_CONFIG:
    case MT7668_INIT_CMD_PATCH_START:
    case MT7668_INIT_CMD_PATCH_WRITE:
    case MT7668_INIT_CMD_PATCH_FINISH:
        ch_mt7668_queue_init_result(s, seq);
        return;
    case MT7668_INIT_CMD_QUERY_PENDING_ERROR:
        ch_mt7668_queue_wifi_event(s, MT7668_INIT_EVENT_PENDING_ERROR,
                                   seq, (uint8_t[4]) { 0 }, 4);
        return;
    case MT7668_INIT_CMD_PATCH_SEMAPHORE_CONTROL: {
        uint8_t payload[4] = { MT7668_PATCH_STATUS_NO_NEED_TO_PATCH, 0, 0, 0 };

        ch_mt7668_queue_wifi_event(s, MT7668_INIT_EVENT_PATCH_SEMA_CTRL,
                                   seq, payload, sizeof(payload));
        return;
    }
    default:
        if (ch_mt7668_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "usb-mt7668: unknown wifi init cmd %02x\n", cid);
        }
        return;
    }
}

static void ch_mt7668_handle_control(USBDevice *dev, USBPacket *p,
                                     int request, int value, int index,
                                     int length, uint8_t *data)
{
    ChMt7668State *s = USB_MT7668(dev);
    uint32_t addr = ((uint32_t)value << 16) | index;
    uint32_t v;

    if (ch_mt7668_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP,
                      "usb-mt7668: ctrl enter req=%04x value=%04x index=%04x len=%d\n",
                      request, value, index, length);
    }

    if (usb_desc_handle_control(dev, p, request, value, index,
                                length, data) >= 0) {
        return;
    }

    if (request == (VendorDeviceRequest | 0x63) && length >= 4) {
        v = ch_mt7668_reg_read(s, addr);
        data[0] = v & 0xff;
        data[1] = (v >> 8) & 0xff;
        data[2] = (v >> 16) & 0xff;
        data[3] = (v >> 24) & 0xff;
        p->actual_length = 4;
        return;
    }

    if (request == (VendorDeviceOutRequest | 0x66) && length >= 4) {
        v = data[0] | (data[1] << 8) | ((uint32_t)data[2] << 16) |
            ((uint32_t)data[3] << 24);
        ch_mt7668_reg_write(s, addr, v);
        return;
    }

    /* MT7662 probing is expected to yield chip-id zero before the driver
     * tries the MT7668 register protocol. */
    if ((request == (VendorDeviceRequest | 0x07) ||
            request == (VendorDeviceRequest | 0x47)) && length >= 4) {
        memset(data, 0, 4);
        p->actual_length = 4;
        return;
    }
    if (request == (VendorDeviceOutRequest | 0x04)) {
        /* VND_REQ_POWER_ON_WIFI: wValue=0 powers WiFi on, wValue=1 performs
         * a chip reset. In this facade the reset is instantly complete. */
        s->wifi_powered = true;
        return;
    }

    if (request == (VendorDeviceOutRequest | 0x02) ||
            request == (VendorDeviceOutRequest | 0x42) ||
            request == (VendorDeviceOutRequest | 0x91)) {
        return;
    }

    if (request == (((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_DEVICE) << 8) | 0x01) &&
            value == 0x30 && length > 0) {
        ch_mt7668_handle_wmt(s, data, length);
        return;
    }

    if (request == (VendorDeviceRequest | 0x01) && value == 0x30) {
        unsigned len = s->ctrl_event_len;

        if (!len) {
            p->status = USB_RET_STALL;
            return;
        }
        if (len > length) {
            len = length;
        }
        memcpy(data, s->ctrl_event, len);
        p->actual_length = len;
        s->ctrl_event_len = 0;
        return;
    }

    if (request == ((USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_DEVICE) << 8) &&
            length > 0) {
        ch_mt7668_handle_hci(s, data, length);
        return;
    }

    if (ch_mt7668_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP,
                      "usb-mt7668: unhandled control req=0x%x value=0x%x index=0x%x len=%d\n",
                      request, value, index, length);
    }

    /* The real combo controller treats most vendor/class traffic as an
     * acknowledged command/result transport even when the high-level WiFi
     * firmware feature is absent. Returning success with zeroed data keeps
     * endpoint 0 usable for the concurrent Bluetooth probe; a STALL wedges
     * later vendor register accesses in the stock driver. */
    if ((request & (USB_DIR_IN << 8)) && length > 0) {
        memset(data, 0, length);
        p->actual_length = length;
    }
}

static void ch_mt7668_peek_packet(USBPacket *p, uint8_t *buf, size_t len)
{
    QEMUIOVector *iov = p->combined ? &p->combined->iov : &p->iov;

    if (len > iov->size) {
        len = iov->size;
    }
    iov_to_buf(iov->iov, iov->niov, 0, buf, len);
}

static bool ch_mt7668_is_fw_download_packet(const uint8_t *head, size_t len)
{
    uint16_t pq;

    if (len < 4) {
        return false;
    }
    pq = ch_mt7668_le16(head + 2);
    return pq == 0x8000 || pq == 0xf800;
}


static bool ch_mt7668_wifi_runtime_active(ChMt7668State *s)
{
    return (s->wifi_ready_bits & WIFI_FUNC_N9_DONE) &&
           (s->wifi_ready_bits & WIFI_FUNC_CR4_READY);
}

static void ch_mt7668_handle_data(USBDevice *dev, USBPacket *p)
{
    ChMt7668State *s = USB_MT7668(dev);
    uint8_t ep = p->ep->nr;

    if (p->pid == USB_TOKEN_OUT) {
        size_t plen = usb_packet_size(p);

        if (ep == 8) {
            uint8_t head[96];
            size_t head_len = plen < sizeof(head) ? plen : sizeof(head);

            /* Firmware-download commands are deterministic and consumed.
             * Runtime TX packets are not implemented; NAK them instead of
             * accepting an infinite stream instantly. Besides being closer
             * to FIFO backpressure on the real controller, this prevents
             * the emulated asynchronous schedule from starving endpoint 0. */
            ch_mt7668_peek_packet(p, head, head_len);
            if (!ch_mt7668_is_fw_download_packet(head, head_len) &&
                    !(ch_mt7668_wifi_runtime_active(s) &&
                      (ch_mt7668_le16(head + 2) & 0xf000) == 0xf000)) {
                if (ch_mt7668_trace_enabled()) {
                    qemu_log_mask(LOG_UNIMP,
                                  "usb-mt7668: reject ep8 len=%zu pq=%04x ready=%x head=",
                                  plen, ch_mt7668_le16(head + 2),
                                  s->wifi_ready_bits);
                    for (unsigned i = 0; i < head_len && i < 20; i++) {
                        qemu_log_mask(LOG_UNIMP, "%02x", head[i]);
                    }
                    qemu_log_mask(LOG_UNIMP, "\n");
                }
                p->status = USB_RET_NAK;
                return;
            }
            usb_packet_copy(p, head, head_len);
            if (plen > head_len) {
                usb_packet_skip(p, plen - head_len);
            }
            if (ch_mt7668_wifi_runtime_active(s) &&
                    ch_mt7668_le16(head + 2) != 0x8000 &&
                    ch_mt7668_le16(head + 2) != 0xf800) {
                ch_mt7668_handle_wifi_runtime_cmd(s, head, head_len);
            } else {
                ch_mt7668_handle_wifi_init_cmd(s, head, head_len);
            }
        } else {
            /* Bluetooth ACL/SCO traffic is accepted and discarded for now.
             * Keep a compact trace of ACL TX: the next implementation step is
             * the L2CAP/HID responder behind endpoint 2. */
            if (ep == 2) {
                uint8_t acl[CH_MT7668_ACL_PACKET_MAX];
                if (plen <= sizeof(acl)) {
                    ch_mt7668_peek_packet(p, acl, plen);
                    if (ch_mt7668_trace_enabled()) {
                        qemu_log_mask(LOG_UNIMP,
                                      "usb-mt7668: acl tx len=%zu data=", plen);
                        for (size_t i = 0; i < plen && i < 32; i++) {
                            qemu_log_mask(LOG_UNIMP, "%02x", acl[i]);
                        }
                        qemu_log_mask(LOG_UNIMP, "\n");
                    }
                    ch_mt7668_handle_acl(s, acl, plen);
                }
            }
            usb_packet_skip(p, plen);
        }
        return;
    }

    if (p->pid != USB_TOKEN_IN) {
        p->status = USB_RET_STALL;
        return;
    }

    if (ep == 5 && s->wifi_count) {
        unsigned len = s->wifi_len[s->wifi_head];

        if (len > p->iov.size) {
            len = p->iov.size;
        }
        usb_packet_copy(p, s->wifi_queue[s->wifi_head], len);
        if (len == s->wifi_len[s->wifi_head]) {
            s->wifi_head = (s->wifi_head + 1) % CH_MT7668_WIFI_QUEUE_LEN;
            s->wifi_count--;
        }
        return;
    }

    if (ep == 2 && s->acl_rx_count) {
        unsigned len = s->acl_rx_len[s->acl_rx_head];

        if (len > p->iov.size) {
            len = p->iov.size;
        }
        usb_packet_copy(p, s->acl_rx_queue[s->acl_rx_head], len);
        if (len == s->acl_rx_len[s->acl_rx_head]) {
            s->acl_rx_head = (s->acl_rx_head + 1) % CH_MT7668_ACL_QUEUE_LEN;
            s->acl_rx_count--;
        }
        return;
    }

    if (ep == 1 && s->intr_count) {
        unsigned len = s->intr_len[s->intr_head];

        if (len > p->iov.size) {
            len = p->iov.size;
        }
        usb_packet_copy(p, s->intr_queue[s->intr_head], len);
        if (ch_mt7668_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "usb-mt7668: hci evt ep1 len=%u left=%u data=",
                          len, s->intr_count - 1);
            for (unsigned i = 0; i < len && i < 24; i++) {
                qemu_log_mask(LOG_UNIMP, "%02x", s->intr_queue[s->intr_head][i]);
            }
            qemu_log_mask(LOG_UNIMP, "\n");
        }
        s->intr_head = (s->intr_head + 1) % CH_MT7668_INTR_QUEUE_LEN;
        s->intr_count--;
        return;
    }

    /* NAK is the normal no-data answer for interrupt/bulk IN endpoints. */
    p->status = USB_RET_NAK;
}

static void ch_mt7668_realize(USBDevice *dev, Error **errp)
{
    ChMt7668State *s = USB_MT7668(dev);

    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->hid_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                ch_mt7668_hid_timer_cb, s);
}

static void ch_mt7668_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->product_desc   = "MediaTek MT7668 USB combo dongle";
    uc->usb_desc       = &ch_mt7668_desc;
    uc->handle_control = ch_mt7668_handle_control;
    uc->handle_data    = ch_mt7668_handle_data;
    uc->handle_attach  = usb_desc_attach;
    uc->realize        = ch_mt7668_realize;
    dc->desc           = "MediaTek MT7668 USB Bluetooth/WiFi facade";
}

static const TypeInfo ch_mt7668_info = {
    .name          = TYPE_USB_MT7668,
    .parent        = TYPE_USB_DEVICE,
    .instance_size = sizeof(ChMt7668State),
    .class_init    = ch_mt7668_class_init,
};

static void ch_mt7668_register_types(void)
{
    type_register_static(&ch_mt7668_info);
}

type_init(ch_mt7668_register_types)

/* BL31 secondary-release bridge. The primary CPU releases secondary cores
 * by writing {target_pc, 0xfac0|cpuid} into the MCT mailbox (MCT pointer in
 * [0x20080000], flag at MCT+4) and waiting for MCT+4 to be cleared as an
 * acknowledgement. The released core then re-enters BL31 which spins on a
 * fixed wait slot at 0x5e81f240/0x5e81f244 expecting the same target/id pair.
 * On real hardware those two locations are the same physical mailbox; in this
 * layout the MCT mailbox (DRAM) and the BL31 wait slot differ. Bridge both
 * directions: deliver target/id to BL31, then mirror the consumer's clear
 * back to MCT so the primary releases the next core. */
#define CH_BL31_WAIT_TARGET 0x5e81f240ULL
#define CH_BL31_WAIT_FLAG   0x5e81f244ULL
#define CH_MCTPTR_ADDR      0x20080000ULL
/* GIC-400 configuration inferred from the exact M7322 vendor kernel:
 * MSTAR_CHIP_INT_END is 256 and the highest documented MStar SPI is 255.
 * QEMU num-irq includes the 32 internal SGI/PPI lines. */
#define CH_GIC_NUM_IRQ      256
/* Exact M7322 vendor kernel configuration: CONFIG_MP_PLATFORM_INT_1_to_1_SPI
 * makes MSTAR_IRQ_BASE 32, and E_IRQ_NFIE is E_IRQL_START + 5. */
#define CH_GIC_IRQ_NFIE     37
/* QEMU's first external GIC input pin is architectural SPI 32. */
#define CH_FCIE_GIC_INPUT   (CH_GIC_IRQ_NFIE - GIC_INTERNAL)
/* The stock M7322 SDIO driver requests Linux IRQ 91. With the vendor
 * one-to-one SPI mapping this is architectural SPI 91, hence QEMU input
 * pin 91 - 32. */
#define CH_SDIO_GIC_INPUT   (91 - GIC_INTERNAL)

static qemu_irq ch_fcie_irq;
static qemu_irq ch_sdio_irq;
static qemu_irq ch_gop_irq;
static qemu_irq ch_scaler_irq;
static qemu_irq ch_ir_irq;

/* IR receiver model (PM register block at RIU byte offsets 0x7b00-0x7bff,
 * u32-spread). Host injection writes the low command byte of a CHiQ NEC
 * scancode (0x40bfXX) to /tmp/ch-ir-inject. The model encodes the complete
 * NEC frame and exposes it through the decoder interface selected by the
 * guest: pulse/space FIFO entries in swdecode mode, the four decoded bytes
 * 0x40,0xbf,cmd,~cmd in rawdecode mode, or the decoded command byte in
 * fulldecode mode. FIFO-nonempty raises FIQEXPL_IR_IN (hwirq 34, linux
 * irq 66 in the 1:1 SPI mapping); REG_IR_FIFO_RD_PULSE writes pop entries. */
#define CH_IR_FIFO_LEN       80
#define CH_IR_GLHRM_LO       0x7b4c   /* REG_IR_GLHRM_NUM */
#define CH_IR_KEY_DATA_BYTE  0x7b51   /* decoded byte: bits [15:8] of reg 0x14 */
#define CH_IR_SHOT_CNT_LO    0x7b54   /* REG_IR_SHOT_CNT_L */
#define CH_IR_STATUS_LO      0x7b58   /* REG_IR_SHOT_CNT_H_FIFO_STATUS */
#define CH_IR_RD_PULSE_LO    0x7b60   /* REG_IR_FIFO_RD_PULSE */
#define CH_IR_RD_PULSE_HI    0x7b63
#define CH_IR_INJECT_PATH    "/tmp/ch-ir-inject"

/* FIFO entries contain either a hardware pulse/space duration in counter
 * units in bits [19:0] (bit 20 marks an IR-active pulse) or, with bit 21
 * set, one decoded byte in bits [7:0]. The kernel chooses the software,
 * raw-decoder or full-decoder interface through the GLHRM mode bits. */
#define CH_IR_ENTRY_BYTE     0x200000
#define CH_IR_ENTRY_PULSE    0x100000
#define CH_IR_MODE_SW        1
#define CH_IR_MODE_RAW       2
#define CH_IR_MODE_FULL      3
static uint32_t ch_ir_fifo[CH_IR_FIFO_LEN];
static unsigned ch_ir_fifo_head;
static unsigned ch_ir_fifo_count;
static unsigned ch_ir_mode = CH_IR_MODE_FULL;

static unsigned ch_ir_count_from_us(unsigned us)
{
    return (us * 12) / 13;
}

static void ch_ir_fifo_push(unsigned duration, bool pulse)
{
    if (ch_ir_fifo_count == CH_IR_FIFO_LEN) {
        return;
    }
    ch_ir_fifo[(ch_ir_fifo_head + ch_ir_fifo_count) % CH_IR_FIFO_LEN] =
        (duration & 0xfffff) | (pulse ? CH_IR_ENTRY_PULSE : 0);
    ch_ir_fifo_count++;
}

static void ch_ir_fifo_push_byte(uint8_t byte)
{
    if (ch_ir_fifo_count == CH_IR_FIFO_LEN) {
        return;
    }
    ch_ir_fifo[(ch_ir_fifo_head + ch_ir_fifo_count) % CH_IR_FIFO_LEN] =
        byte | CH_IR_ENTRY_BYTE;
    ch_ir_fifo_count++;
}

static void ch_ir_fifo_refresh(uint8_t *regs)
{
    uint32_t status = 0x200;

    if (ch_ir_fifo_count) {
        uint32_t entry = ch_ir_fifo[ch_ir_fifo_head];

        if (entry & CH_IR_ENTRY_BYTE) {
            regs[CH_IR_KEY_DATA_BYTE] = entry & 0xff;
            status = 0;
        } else {
            uint32_t duration = entry & 0xfffff;
            bool pulse = entry & CH_IR_ENTRY_PULSE;

            ch_mt7668_put_le32(regs + CH_IR_SHOT_CNT_LO, duration & 0xffff);
            status = ((duration >> 16) & 0xf) | (pulse ? 0 : 0x10);
        }
    }
    ch_mt7668_put_le32(regs + CH_IR_STATUS_LO, status);
}

/* GOP vsync interrupt model. The MStar GFLIP driver consumes queued flip
 * commands inside the GOP vsync irq handler; with no display timing
 * hardware emulated the irq never fires and every GFLIP-dependent ioctl
 * (CSC tuning, ext adjust, layer init) fails, killing DirectFB. Model a
 * periodic vsync: the kick timer sets the VS0 status bit in REG_GOP_INT
 * (byte 0x240420/0x240a20/0x241420 for GOP ctrl banks 0/3/6, per the
 * m7322 HAL: RIU u16 index (0x8<<1) + 0x20200 + (bk<<8), times two for
 * byte units in the aperture) and raises the GOP irq. The irq line is
 * high when the status bit is set and the VS0 mask bit (bit0) is clear;
 * masking the interrupt (the driver's ClearIRQ sequence) clears the
 * status so each vsync is processed exactly once. Linux irq 52
 * (E_IRQ_GOP = 32+16+4 in the 1:1 SPI mapping) is SPI 20. */
static const uint32_t ch_gop_int_offs[3] = { 0x240420, 0x240a20, 0x241420 };

static void ch_gop_update_irq(uint8_t *regs)
{
    int level = 0;
    int i;

    if (!ch_gop_irq) {
        return;
    }
    for (i = 0; i < 3; i++) {
        uint32_t off = ch_gop_int_offs[i];
        uint16_t v = regs[off] | ((uint16_t)regs[off + 1] << 8);
        if ((v & BIT(8)) && !(v & BIT(0))) {
            level = 1;
        }
    }
    qemu_set_irq(ch_gop_irq, level);
}

static void ch_gop_vsync_tick(uint8_t *regs)
{
    int i;

    if (!regs) {
        return;
    }
    static bool reset_masks;
    if (!reset_masks) {
        reset_masks = true;
        for (i = 0; i < 3; i++) {
            uint32_t off = ch_gop_int_offs[i];
            regs[off] |= 3;
        }
    }
    for (i = 0; i < 3; i++) {
        uint32_t off = ch_gop_int_offs[i];
        uint16_t v = regs[off] | ((uint16_t)regs[off + 1] << 8);
        v |= BIT(8);
        regs[off] = v & 0xff;
        regs[off + 1] = v >> 8;
    }
    ch_gop_update_irq(regs);
}

/* M7322 XC 2DMenuLoad client register layout, in the kernel driver's
 * 32-bit spread-register numbering. The physical RIU byte offset is twice
 * this number. Client 16 uses the classic bank-0x1f layout; clients 17 and
 * up use the packed 0x3exx array, where the control register also carries
 * the high base-address bits in [9:0] and bit15 is busy/start. */
typedef struct ChXcMloadClient {
    uint32_t status;
    uint32_t depth;
    uint32_t base_lo;
    uint32_t base_hi; /* zero: high bits share the status register */
} ChXcMloadClient;

static const ChXcMloadClient ch_xc_mload_clients[] = {
    { 0x131f04, 0x131f02, 0x131f06, 0x131f08 },
    { 0x133e66, 0x133e10, 0x133e64, 0 },
    { 0x133e6a, 0x133e12, 0x133e68, 0 },
    { 0x133e6e, 0x133e14, 0x133e6c, 0 },
    { 0x133e72, 0x133e16, 0x133e70, 0 },
    { 0x133e76, 0x133e18, 0x133e74, 0 },
    { 0x133e82, 0x133e20, 0x133e80, 0 },
    { 0x133e86, 0x133e22, 0x133e84, 0 },
    { 0x133e8a, 0x133e24, 0x133e88, 0 },
    { 0x133e8e, 0x133e26, 0x133e8c, 0 },
    { 0x133e92, 0x133e28, 0x133e90, 0 },
    { 0x133e96, 0x133e2a, 0x133e94, 0 },
    { 0x133ea2, 0x133e30, 0x133ea0, 0 },
    { 0x133ea6, 0x133e32, 0x133ea4, 0 },
    { 0x133eaa, 0x133e34, 0x133ea8, 0 },
    { 0x133eae, 0x133e36, 0x133eac, 0 },
    { 0x133eb2, 0x133e38, 0x133eb0, 0 },
    { 0x133eb6, 0x133e3a, 0x133eb4, 0 },
    { 0x133ec2, 0x133e40, 0x133ec0, 0 },
    { 0x133ec6, 0x133e42, 0x133ec4, 0 },
    { 0x133eca, 0x133e44, 0x133ec8, 0 },
    { 0x133ece, 0x133e46, 0x133ecc, 0 },
    { 0x133ed2, 0x133e48, 0x133ed0, 0 },
    { 0x133ed6, 0x133e4a, 0x133ed4, 0 },
    { 0x133ee2, 0x133e50, 0x133ee0, 0 },
    { 0x133ee6, 0x133e52, 0x133ee4, 0 },
    { 0x133eea, 0x133e54, 0x133ee8, 0 },
    { 0x133eee, 0x133e56, 0x133eec, 0 },
    { 0x133ef2, 0x133e58, 0x133ef0, 0 },
    { 0x133ef6, 0x133e5a, 0x133ef4, 0 },
};

static const ChXcMloadClient *ch_xc_mload_client(hwaddr offset)
{
    hwaddr reg = offset / 2;
    if (offset & 1) {
        return NULL;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(ch_xc_mload_clients); i++) {
        if (reg == ch_xc_mload_clients[i].status) {
            return &ch_xc_mload_clients[i];
        }
    }
    return NULL;
}

static uint32_t ch_ldw(uint64_t addr)
{
    uint32_t v = 0;
    address_space_rw(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                     (uint8_t *)&v, sizeof(v), false);
    return v;
}

static void ch_stw(uint64_t addr, uint32_t v)
{
    address_space_rw(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                     (uint8_t *)&v, sizeof(v), true);
}

static bool ch_bl31_release_pending;
static uint32_t ch_bl31_release_id;

static void ch_m7322_bridge_release(void)
{
    uint32_t mct = ch_ldw(CH_MCTPTR_ADDR);
    uint32_t mct_id;
    uint32_t wait_id;

    if (mct == 0) {
        ch_bl31_release_pending = false;
        return;
    }

    mct_id = ch_ldw((uint64_t)mct + 4);
    wait_id = ch_ldw(CH_BL31_WAIT_FLAG);

    if (!ch_bl31_release_pending) {
        uint32_t mct_target;

        /* Release values are 0xfac0|cpuid for the small cpu index range.
         * Write the jump target before the id, matching the primary's own
         * mailbox ordering. */
        if ((mct_id & 0xfff0) != 0xfac0) {
            return;
        }
        mct_target = ch_ldw((uint64_t)mct);
        if (mct_target == 0) {
            return;
        }
        ch_stw(CH_BL31_WAIT_TARGET, mct_target);
        ch_stw(CH_BL31_WAIT_FLAG, mct_id);
        ch_bl31_release_id = mct_id;
        ch_bl31_release_pending = true;
        return;
    }

    if (mct_id != ch_bl31_release_id) {
        /* The primary timed out or rewrote the slot independently. Drop the
         * generation and resynchronize on the next poll rather than acting on
         * a stale acknowledgement. */
        ch_bl31_release_pending = false;
        return;
    }

    if (wait_id != 0) {
        if (wait_id != ch_bl31_release_id) {
            ch_bl31_release_pending = false;
        }
        return;
    }

    /* The BL31 consumer clears its target word first and the id flag after
     * cache maintenance. Once the id is clear the core has copied the target
     * into a register, so it is safe to retire both halves of the MCT slot.
     * Clearing MCT+4 is the acknowledgement the primary actually polls;
     * clearing MCT+0 preserves the documented target-word ack shape. */
    ch_stw((uint64_t)mct, 0);
    ch_stw((uint64_t)mct + 4, 0);
    ch_bl31_release_pending = false;
}

/* Runtime equivalent of the hardware PATCH AUTH procedure. On the TV the
 * operator patches U-Boot's Secure_doAuthentication prologue in DRAM to
 * `mov r0, #0; bx lr` because this board has no valid REE customer keybank.
 * The emulator reproduces that operator action after U-Boot is relocated:
 * scan the small window below the relocated 0x24c00000 image for the known
 * prologue and patch it once. This is deliberately opt-out in sboot.sh and
 * does not modify the eMMC image. */
#define CH_UBOOT_SCAN_HOST_OFF 0x04c00000ULL
#define CH_UBOOT_SCAN_LEN      0x00100000ULL

static uint8_t *ch_miu0_host;
static uint64_t ch_miu0_host_size;
static bool ch_auth_patch_done;

static uint64_t ch_le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

/* Execute one spread-mode 64-bit MLoad command list. The M7322 driver
 * programs base addresses in 32-byte MIU units and depth in 32-byte memory
 * words, so each depth unit contains four 8-byte commands. Commands write
 * little-endian halfwords through the same non-PM RIU window:
 * bits [15:0] data, [22:16] byte-address/2, [38:23] bank, [63:48] mask. */
static void ch_xc_mload_execute(uint8_t *regs, const ChXcMloadClient *client)
{
    hwaddr status_off = (hwaddr)client->status * 2;
    hwaddr depth_off = (hwaddr)client->depth * 2;
    hwaddr base_lo_off = (hwaddr)client->base_lo * 2;
    hwaddr base_hi_off = client->base_hi ? (hwaddr)client->base_hi * 2 :
                                           status_off;
    uint16_t depth = ch_fcie_reg(regs, depth_off);
    uint32_t base_units = ch_fcie_reg(regs, base_lo_off) |
        ((uint32_t)(ch_fcie_reg(regs, base_hi_off) & 0x03ff) << 16);
    uint64_t miu = (uint64_t)base_units << 5;
    uint64_t bytes = (uint64_t)depth << 5;
    unsigned commands = depth * 4;
    unsigned applied = 0;

    if (!depth || !ch_miu0_host || miu >= ch_miu0_host_size ||
        bytes > ch_miu0_host_size - miu || commands > 4096) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-xc-mload: invalid list base=0x%llx depth=%u\n",
                      (unsigned long long)miu, depth);
        return;
    }

    for (unsigned i = 0; i < commands; i++) {
        uint64_t cmd = ch_le64(ch_miu0_host + miu + i * 8);
        uint16_t data = cmd & 0xffff;
        uint16_t mask = (cmd >> 48) & 0xffff;
        uint32_t reg = ((uint32_t)((cmd >> 23) & 0xffff) << 8) |
                       (((uint32_t)(cmd >> 16) & 0x7f) << 1);
        uint64_t roff = (uint64_t)reg * 2;
        if (!mask) {
            continue;
        }
        if (roff + 1 >= CH_RIU_TEST_SIZE) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-xc-mload: out-of-window reg=0x%x cmd%u\n",
                          reg, i);
            continue;
        }
        uint16_t old = ch_fcie_reg(regs, roff);
        uint16_t val = (old & ~mask) | (data & mask);
        regs[roff] = val;
        regs[roff + 1] = val >> 8;
        applied++;
    }
    if (ch_trace_regs()) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-xc-mload: status=0x%x base=0x%llx depth=%u applied=%u\n",
                      client->status, (unsigned long long)miu, depth, applied);
    }
}

static void ch_audio_shm_poll(void)
{
    /* The audio DSP (R2 core) firmware never executes in the emulator.
     * On the real TV the running DSP publishes a version structure in
     * the utopia shared memory; HAL_AUDIO_CheckVersionInfo in utpa2k
     * panics the kernel deliberately unless the halfword at shm+0x25D54
     * reads 0xdf95. Live-TV memory scans found the published structure
     * at physical 0x31a4bc80 and 0x4344bc80 (two copies, possibly bus
     * aliases; identical content) followed by ff-fill and DSP counters.
     * Replicate the net post-DSP-boot state of the first bytes so the
     * kernel check passes. Measured on the CHiQ U43H7L:
     *   95 df 00 00 01 00 00 ab ff ff ff ff ff ff ff ff
     * Disable with CH_NO_AUDIO_SHM=1. */
    static const uint8_t ver[16] = {
        0x95, 0xdf, 0x00, 0x00, 0x01, 0x00, 0x00, 0xab,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    };
    static const uint64_t addrs[2] = { 0x31a4bc80ULL, 0x4344bc80ULL };
    const char *env = getenv("CH_NO_AUDIO_SHM");
    int i;

    if (env && strcmp(env, "0")) {
        return;
    }
    for (i = 0; i < 2; i++) {
        address_space_rw(&address_space_memory, addrs[i],
                         MEMTXATTRS_UNSPECIFIED,
                         (uint8_t *)ver, sizeof(ver), true);
    }

    /* The physical location of the utopia shm is allocation-dependent and
     * does not line up between the emulator and the live TV, so seeding
     * the version halfword is not sufficient on its own. Complement it
     * with a runtime patch of HAL_AUDIO_CheckVersionInfo inside utpa2k
     * once the module is loaded: locate the `movw r2, #0xdf95` immediate
     * (95 2f 0d e3) and rewrite the following `cmp r3, r2` (02 00 53 e1)
     * into `cmp r2, r2` (02 00 52 e1), which makes the deliberate kernel
     * panic unreachable. Same technique as CH_PATCH_AUTH; the audio DSP
     * itself remains unemulated. Disable with CH_NO_AUDIO_PATCH=1. */
    const char *penv = getenv("CH_NO_AUDIO_PATCH");

    if (ch_miu0_host && !(penv && strcmp(penv, "0"))) {
        static const uint8_t sig[4] = { 0x95, 0x2f, 0x0d, 0xe3 };
        static const uint8_t cmp[4] = { 0x02, 0x00, 0x53, 0xe1 };
        static uint64_t scan_pos;
        uint64_t end = ch_miu0_host_size - 0x20;
        uint64_t chunk_end = scan_pos + 0x4000000;
        uint64_t pos = scan_pos;

        if (chunk_end > end) {
            chunk_end = end;
        }
        /* Patch every match in every pass. The rootfs copy of utpa2k.ko
         * often sits in page cache before the relocated module text, and
         * the executing copy can be created only after that first copy has
         * been seen. Stopping after the first successful pass therefore
         * still leaves the executing function unpatched. Use memchr for the
         * first immediate byte: a byte-per-word scalar scan of all RAM in
         * every 50 ms poll measurably slows the emulated boot. */
        while (pos < chunk_end) {
            uint8_t *hit = memchr(ch_miu0_host + pos, sig[0], chunk_end - pos);
            uint64_t off;
            if (!hit) {
                break;
            }
            off = hit - ch_miu0_host;
            if (!(off & 3) && off + 0x18 <= end &&
                !memcmp(hit + 1, sig + 1, 3) &&
                !memcmp(hit + 0x14, cmp, 4)) {
                hit[0x14 + 2] = 0x52;
                qemu_log_mask(LOG_UNIMP,
                              "ch-audio: CheckVersionInfo patched at 0x%llx"
                              " (DSP version panic bypassed)\n",
                              (unsigned long long)(0x20000000ULL + off));
            }
            pos = off + 1;
        }
        scan_pos = chunk_end;
        if (scan_pos >= end) {
            scan_pos = 0;
        }
    }
}

static void ch_auth_patch_poll(void)
{
    static const uint8_t prologue[8] = {
        0xf0, 0xc3, 0x9f, 0xe5, /* ldr ip, [pc, #1008] */
        0xf0, 0x4e, 0x2d, 0xe9, /* push {r4-r7,r9-r11,lr} */
    };
    static const uint8_t patch[8] = {
        0x00, 0x00, 0xa0, 0xe3, /* mov r0, #0 */
        0x1e, 0xff, 0x2f, 0xe1, /* bx lr */
    };
    uint64_t off;

    if (ch_auth_patch_done) {
        return;
    }
    if (!getenv("CH_PATCH_AUTH") || !strcmp(getenv("CH_PATCH_AUTH"), "0")) {
        return;
    }
    if (!ch_miu0_host ||
        ch_miu0_host_size < CH_UBOOT_SCAN_HOST_OFF + CH_UBOOT_SCAN_LEN) {
        return;
    }
    for (off = 0; off + sizeof(prologue) <= CH_UBOOT_SCAN_LEN; off += 4) {
        uint8_t *p = ch_miu0_host + CH_UBOOT_SCAN_HOST_OFF + off;
        if (!memcmp(p, prologue, sizeof(prologue))) {
            memcpy(p, patch, sizeof(patch));
            ch_auth_patch_done = true;
            qemu_log_mask(LOG_UNIMP,
                          "ch-auth: PATCH AUTH applied at 0x%llx"
                          " (hardware-compatible runtime bypass)\n",
                          (unsigned long long)(0x20000000ULL +
                                               CH_UBOOT_SCAN_HOST_OFF + off));
            return;
        }
    }
}

#define CH_RIU_HEAT_ENTRIES (CH_RIU_TEST_SIZE / 2)
static uint32_t ch_riu_read_heat[CH_RIU_HEAT_ENTRIES];
static uint32_t ch_riu_write_heat[CH_RIU_HEAT_ENTRIES];
static int64_t ch_riu_heat_next_dump;
static int ch_riu_heat_enabled = -1;

static bool ch_riu_heat_active(void)
{
    if (ch_riu_heat_enabled < 0) {
        ch_riu_heat_enabled = getenv("CH_MMIO_HEATMAP") != NULL;
    }
    return ch_riu_heat_enabled;
}

static void ch_riu_heat_count(uint32_t *heat, hwaddr offset)
{
    hwaddr idx = offset / 2;
    if (idx < CH_RIU_HEAT_ENTRIES && heat[idx] != UINT32_MAX) {
        heat[idx]++;
    }
}

static void ch_riu_heat_dump(void)
{
    struct {
        uint32_t count;
        uint32_t offset;
    } top_read[8], top_write[8];
    bool any = false;

    if (!ch_riu_heat_active()) {
        return;
    }
    memset(top_read, 0, sizeof(top_read));
    memset(top_write, 0, sizeof(top_write));
    for (uint32_t i = 0; i < CH_RIU_HEAT_ENTRIES; i++) {
        uint32_t count = ch_riu_read_heat[i];
        for (unsigned j = 0; j < ARRAY_SIZE(top_read); j++) {
            if (count > top_read[j].count) {
                memmove(&top_read[j + 1], &top_read[j],
                        (ARRAY_SIZE(top_read) - j - 1) * sizeof(top_read[0]));
                top_read[j].count = count;
                top_read[j].offset = i * 2;
                break;
            }
        }
        count = ch_riu_write_heat[i];
        for (unsigned j = 0; j < ARRAY_SIZE(top_write); j++) {
            if (count > top_write[j].count) {
                memmove(&top_write[j + 1], &top_write[j],
                        (ARRAY_SIZE(top_write) - j - 1) * sizeof(top_write[0]));
                top_write[j].count = count;
                top_write[j].offset = i * 2;
                break;
            }
        }
    }
    for (unsigned j = 0; j < ARRAY_SIZE(top_read); j++) {
        if (top_read[j].count > 10000) {
            uint32_t off = top_read[j].offset;
            uint32_t val = 0;
            if (ch_riu_regs && off + 1 < CH_RIU_TEST_SIZE) {
                val = ch_riu_regs[off] | ((uint32_t)ch_riu_regs[off + 1] << 8);
            }
            qemu_log_mask(LOG_UNIMP,
                          "ch-mmio-heat: read  0x%05x count=%u value=0x%04x\n",
                          off, top_read[j].count, val);
            any = true;
        }
        if (top_write[j].count > 10000) {
            uint32_t off = top_write[j].offset;
            uint32_t val = 0;
            if (ch_riu_regs && off + 1 < CH_RIU_TEST_SIZE) {
                val = ch_riu_regs[off] | ((uint32_t)ch_riu_regs[off + 1] << 8);
            }
            qemu_log_mask(LOG_UNIMP,
                          "ch-mmio-heat: write 0x%05x count=%u value=0x%04x\n",
                          off, top_write[j].count, val);
            any = true;
        }
    }
    if (any) {
        qemu_log_mask(LOG_UNIMP, "ch-mmio-heat: ---\n");
    }
    memset(ch_riu_read_heat, 0, sizeof(ch_riu_read_heat));
    memset(ch_riu_write_heat, 0, sizeof(ch_riu_write_heat));
}

static void ch_ir_poll_inject(uint8_t *regs)
{
    FILE *f = fopen(CH_IR_INJECT_PATH, "r");
    unsigned key;

    if (!f) {
        return;
    }
    if (fscanf(f, "%x", &key) == 1) {
        if (ch_ir_fifo_count) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-ir: dropping key 0x%x, fifo busy\n", key);
        } else {
            const uint8_t frame[4] = { 0x40, 0xbf, key & 0xff,
                                       (uint8_t)~(key & 0xff) };

            if (ch_ir_mode == CH_IR_MODE_SW) {
                unsigned pulse = ch_ir_count_from_us(560);
                unsigned bit0 = ch_ir_count_from_us(560);
                unsigned bit1 = ch_ir_count_from_us(1680);

                ch_ir_fifo_push(ch_ir_count_from_us(9000), true);
                ch_ir_fifo_push(ch_ir_count_from_us(4500), false);
                for (unsigned byte = 0; byte < 4; byte++) {
                    for (unsigned bit = 0; bit < 8; bit++) {
                        ch_ir_fifo_push(pulse, true);
                        ch_ir_fifo_push(frame[byte] & (1u << bit) ? bit1 : bit0,
                                        false);
                    }
                }
            } else if (ch_ir_mode == CH_IR_MODE_RAW) {
                for (unsigned byte = 0; byte < 4; byte++) {
                    ch_ir_fifo_push_byte(frame[byte]);
                }
            } else {
                ch_ir_fifo_push_byte(key & 0xff);
            }
            ch_ir_fifo_refresh(regs);
            qemu_log_mask(LOG_UNIMP, "ch-ir: injected NEC key 0x%02x\n",
                          key & 0xff);
            if (ch_ir_irq) {
                qemu_set_irq(ch_ir_irq, 1);
            }
        }
    }
    fclose(f);
    unlink(CH_IR_INJECT_PATH);
}

/* HDMI/CVBS input injection model (M2 groundwork). /tmp/ch-vi-inject takes
 * lines of the form "hdmi1 plug" / "hdmi1 unplug" (also hdmi2/hdmi3) or
 * "av plug" / "av unplug". Plugging asserts the per-port TMDS clock-valid
 * bit in the detection status register at aperture byte 0x1c10, decoded
 * from utpa2k _Hal_tmds_GetClockValidFlag: bit1=DVI0=hdmi jack1,
 * bit2=DVI1=jack2, bit3=DVI2 (unpopulated), bit4=DVI3=jack3. The state is
 * latched once per transition and cleared by the firmware via 0x1c08.
 * AV uses the separate PAL AFEC status and FSS timing model below. */
#define CH_VI_INJECT_PATH   "/tmp/ch-vi-inject"
#define CH_VI_CLKVALID_OFF  0x1c10

static uint8_t ch_hdmi_clkvalid_mask;   /* transition latch bits (0x1c10) */
static uint8_t ch_hdmi_arm_mask;        /* 0x1c0c bits: set = unstable-detect */
static uint8_t ch_hdmi_plugged_mask;    /* per-port plug state */
static bool ch_av_plugged;
static struct {
    const char *env;
    unsigned bank;
    uint8_t bit;
    const char *frame;
    int pcm_fd;
    bool initial;
} ch_inputs[] = {
    { "CH_AV_FRAME",    0xc0, 0 },
    { "CH_HDMI1_FRAME", 0xc1, 1u << 1 },
    { "CH_HDMI2_FRAME", 0xc4, 1u << 2 },
    { "CH_HDMI3_FRAME", 0xc8, 1u << 4 },
};
static unsigned ch_scan_input;
static int64_t ch_scan_until;

static bool ch_connected(unsigned i)
{
    return i ? (ch_hdmi_plugged_mask & ch_inputs[i].bit) != 0 : ch_av_plugged;
}

const char *ch_video_frame(void)
{
    if (ch_connected(ch_scan_input) &&
        qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) < ch_scan_until) {
        return ch_inputs[ch_scan_input].frame;
    }
    return NULL;
}

/* Audio accompanying host video, not the guest's MAD/DSP playback DMA.
 * Drain inactive inputs too: a blocked audio pipe stalls FFmpeg video. */
static QEMUSoundCard ch_input_card;
static SWVoiceOut *ch_input_voice;

static void ch_input_audio(void *opaque, int available)
{
    uint8_t samples[8192];
    const char *active = ch_video_frame();

    for (unsigned i = 0; i < ARRAY_SIZE(ch_inputs); i++) {
        int fd = ch_inputs[i].pcm_fd;
        if (fd < 0) {
            continue;
        }
        int left = available & ~3;
        while (left > 0) {
            ssize_t n = read(fd, samples, MIN((size_t)left, sizeof(samples)));
            if (n <= 0) {
                break;
            }
            if (active && i == ch_scan_input) {
                AUD_write(ch_input_voice, samples, n);
            }
            left -= n;
        }
    }
}

static void ch_input_init(void)
{
    bool audio = false;
    for (unsigned i = 0; i < ARRAY_SIZE(ch_inputs); i++) {
        const char *frame = g_getenv(ch_inputs[i].env);
        ch_inputs[i].frame = frame;
        ch_inputs[i].initial = frame != NULL;
        if (g_getenv("CH_INPUT_DIR")) {
            static const char *sources[] = { "CH_AV_SOURCE", "CH_HDMI1_SOURCE",
                                             "CH_HDMI2_SOURCE", "CH_HDMI3_SOURCE" };
            const char *source = g_getenv(sources[i]);
            ch_inputs[i].initial = source && *source;
        }
        ch_inputs[i].pcm_fd = -1;
        if (frame && g_getenv("CH_INPUT_AUDIO")) {
            g_autofree char *fifo = g_strconcat(frame, ".pcm", NULL);
            struct stat st;
            if (!lstat(fifo, &st) && S_ISFIFO(st.st_mode)) {
                ch_inputs[i].pcm_fd = open(fifo, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                if (ch_inputs[i].pcm_fd < 0) {
                    error_report("Cannot open input audio FIFO: %s", strerror(errno));
                    exit(EXIT_FAILURE);
                }
                audio = true;
            }
        }
    }
    if (audio) {
        audsettings settings = { 48000, 2, AUDIO_FORMAT_S16, 0 };
        ch_input_card.state = audio_state_by_name("chvideo", &error_fatal);
        AUD_register_card("CHiQ video input", &ch_input_card, &error_fatal);
        ch_input_voice = AUD_open_out(&ch_input_card, NULL, "Video input",
                                      NULL, ch_input_audio, &settings);
        if (!ch_input_voice) {
            error_report("Cannot initialize video input audio");
            exit(EXIT_FAILURE);
        }
        AUD_set_active_out(ch_input_voice, 1);
    }
}

#define CH_VI_RAW_MAX 128
static struct {
    uint32_t off;
    uint16_t val;
} ch_vi_raw[CH_VI_RAW_MAX];
static unsigned ch_vi_raw_count;

/* Measurement-result overrides: registers the firmware both writes
 * (measurement window rearm) and reads (measurement result). Writes go to
 * the backing store but reads return the override, emulating the hardware
 * replacing the window value with the measured count. Populated by the
 * "msr <hexoffset> <value>" inject directive. */
#define CH_VI_MSR_MAX 512
static struct {
    uint32_t off;
    uint16_t val;
} ch_vi_msr[CH_VI_MSR_MAX];
static unsigned ch_vi_msr_count;

static uint16_t ch_sc_irq_status = 0x3;

static int ch_vi_msr_override(hwaddr offset, uint16_t *val)
{
    unsigned i;
    if (offset >= 0x260278 && offset < 0x26027a) {
        *val = (ch_sc_irq_status >> (8 * (offset - 0x260278))) & 0xff;
        return 1;
    }
    for (i = 0; i < ch_vi_msr_count; i++) {
        if (offset >= ch_vi_msr[i].off && offset < ch_vi_msr[i].off + 2) {
            unsigned b = offset - ch_vi_msr[i].off;
            static unsigned msr_log_cnt[CH_VI_MSR_MAX];
            *val = (ch_vi_msr[i].val >> (8 * b)) & 0xff;
            if (b == 0 && (msr_log_cnt[i]++ & 0x3f) == 0) {
                qemu_log_mask(LOG_UNIMP,
                              "ch-vi-msr: read 0x%x -> 0x%x\n",
                              ch_vi_msr[i].off, ch_vi_msr[i].val);
            }
            return 1;
        }
    }
    /* HAL_AVD_AFEC_GetStatus, GetHWHsync and split line counters. */
    if (ch_av_plugged && offset >= 0x206a00 && offset < 0x206c00) {
        switch (offset) {
        case 0x206a01:
            if (ch_riu_regs[0x206a08] != 0x21) {
                return 0;
            }
            *val = ch_riu_regs[offset] | 8;
            break;
        case 0x206b89: *val = 625 & 0xff; break;
        case 0x206b8c: *val = 625 >> 8; break;
        case 0x206b8d: *val = 1135 & 0xff; break;
        case 0x206b90: *val = 1135 >> 8; break;
        case 0x206b98: *val = 0x03; break;
        case 0x206b99: *val = 0xf6; break; /* PAL, interlaced, locked */
        default: return 0;
        }
        return 1;
    }
    /* MHal_XC_GetFSSMuxPort -> MHal_XC_FSS_BankTransfer. HDMI uses
     * two pixels per unit; line periods are in 12 MHz ticks. */
    if (offset >= 0x278000 && offset < 0x279200) {
        unsigned bank = (offset - 0x260000) >> 9;
        for (i = 0; i < ARRAY_SIZE(ch_inputs); i++) {
            if (ch_inputs[i].bank == bank) {
                break;
            }
        }
        if (i == ARRAY_SIZE(ch_inputs) || (!i && !ch_av_plugged)) {
            return 0;
        }
        uint16_t word;
        switch (offset & 0x1fe) {
        case 0x48: word = i ? 41 : 23; break;
        case 0x4c: word = i ? 96 : 132; break;
        case 0x50: word = i ? 41 + 1080 - 1 : 23 + 288 - 1; break;
        case 0x54: word = i ? 96 + 960 - 1 : 132 + 720 - 1; break;
        case 0x78: word = i ? 0x0300 : 0x0800; break;
        case 0x7c: word = i ? 1125 : 625; break;
        case 0x80:
            ch_scan_input = i;
            ch_scan_until = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000;
            word = i ? 178 : 768;
            break;
        default: return 0;
        }
        *val = ch_connected(i) ? (word >> (8 * (offset & 1))) & 0xff : 0;
        return 1;
    }
    return 0;
}

static void ch_vi_poll_inject(uint8_t *regs)
{
    FILE *f = fopen(CH_VI_INJECT_PATH, "r");
    char line[64];

    if (f) {
        while (fgets(line, sizeof(line), f)) {
            char dev[16], act[16];
            unsigned portbit = 0;

            if (sscanf(line, "%15s %15s", dev, act) != 2) {
                continue;
            }
            if (!strcmp(dev, "raw")) {
                /* "raw <hexoffset> <value>": poke a 16-bit value into the
                 * RIU backing store, reasserted every tick. Iteration
                 * interface for measurement registers whose semantics are
                 * not yet decoded. */
                unsigned off, val, i;
                if (sscanf(act, "%x", &off) == 1) {
                    char extra[32];
                    if (sscanf(line, "%*s %*s %x %31s", &val, extra) >= 1 &&
                        off + 1 < CH_RIU_TEST_SIZE) {
                        for (i = 0; i < ch_vi_raw_count; i++) {
                            if (ch_vi_raw[i].off == off) {
                                ch_vi_raw[i].val = val;
                                break;
                            }
                        }
                        if (i == ch_vi_raw_count &&
                            ch_vi_raw_count < CH_VI_RAW_MAX) {
                            ch_vi_raw[ch_vi_raw_count].off = off;
                            ch_vi_raw[ch_vi_raw_count].val = val;
                            ch_vi_raw_count++;
                        }
                        qemu_log_mask(LOG_UNIMP,
                                      "ch-vi-inject: raw 0x%x = 0x%x\n",
                                      off, val);
                    }
                }
                continue;
            }
            if (!strcmp(dev, "msr")) {
                unsigned off, val, i;
                if (sscanf(act, "%x", &off) == 1) {
                    char extra[32];
                    if (sscanf(line, "%*s %*s %x %31s", &val, extra) >= 1 &&
                        off + 1 < CH_RIU_TEST_SIZE) {
                        for (i = 0; i < ch_vi_msr_count; i++) {
                            if (ch_vi_msr[i].off == off) {
                                ch_vi_msr[i].val = val;
                                break;
                            }
                        }
                        if (i == ch_vi_msr_count &&
                            ch_vi_msr_count < CH_VI_MSR_MAX) {
                            ch_vi_msr[ch_vi_msr_count].off = off;
                            ch_vi_msr[ch_vi_msr_count].val = val;
                            ch_vi_msr_count++;
                        }
                        qemu_log_mask(LOG_UNIMP,
                                      "ch-vi-inject: msr 0x%x = 0x%x\n",
                                      off, val);
                    }
                }
                continue;
            }
            if (!strcmp(dev, "hdmi1")) {
                portbit = 1u << 1;      /* DVI0 */
            } else if (!strcmp(dev, "hdmi2")) {
                portbit = 1u << 2;      /* DVI1 */
            } else if (!strcmp(dev, "hdmi3")) {
                portbit = 1u << 4;      /* DVI3 */
            } else if (!strcmp(dev, "av") || !strcmp(dev, "cvbs")) {
                if (!strcmp(act, "plug") || !strcmp(act, "unplug")) {
                    ch_av_plugged = !strcmp(act, "plug");
                    qemu_log_mask(LOG_UNIMP, "ch-vi-inject: av %s\n", act);
                }
                continue;
            } else {
                qemu_log_mask(LOG_UNIMP,
                              "ch-vi-inject: unknown device '%s'\n", dev);
                continue;
            }
            if (!strcmp(act, "plug")) {
                if (!(ch_hdmi_plugged_mask & portbit)) {
                    ch_hdmi_clkvalid_mask |= portbit;   /* clock appeared: edge */
                }
                ch_hdmi_plugged_mask |= portbit;
            } else if (!strcmp(act, "unplug")) {
                if (ch_hdmi_plugged_mask & portbit) {
                    ch_hdmi_clkvalid_mask |= portbit;   /* clock vanished: edge */
                }
                ch_hdmi_plugged_mask &= ~portbit;
            } else {
                continue;
            }
            qemu_log_mask(LOG_UNIMP,
                          "ch-vi-inject: %s %s, clkvalid mask=0x%02x\n",
                          dev, act, ch_hdmi_clkvalid_mask);
        }
        fclose(f);
        unlink(CH_VI_INJECT_PATH);
    }
    /* Clock-transition latch (0x1c10): real hardware sets the per-port bit
     * once when the TMDS clock changes state, and the firmware clears it by
     * writing the bit to the clear register 0x1c08 (handled in the write
     * hook). It must NOT be re-asserted — a permanently-set latch makes the
     * hdmi power-control state machine toggle power down/up forever. */
    /* ResetClockDetect runs on power-up; it is not another cable edge. */
    regs[CH_VI_CLKVALID_OFF] = ch_hdmi_clkvalid_mask;
    regs[CH_VI_CLKVALID_OFF + 1] = 0;

    /* Per-port receiver status, decoded from utpa2k (aperture byte offsets):
     * - _Hal_tmds_GetDEStableFlag: 16-bit at 0x2e20c4 + port*0x600, bit6 set
     *   means DE stable; ports in DVI0..DVI3 order.
     * - _Hal_tmds_GetClockRatePort: 16-bit count at 0x2e04f0 + port*0x400,
     *   firmware computes (count*3)>>5 ~ pixel clock MHz; count
     *   1584 yields 148.5 MHz = 1080p60. */
    static const struct {
        uint8_t clkvalid_bit;
        uint32_t de_stable_off;
        uint32_t clk_rate_off;
    } ports[4] = {
        { 1u << 1, 0x2e20c4, 0x2e04f0 },   /* DVI0 = hdmi1 */
        { 1u << 2, 0x2e26c4, 0x2e08f0 },   /* DVI1 = hdmi2 */
        { 1u << 3, 0x2e2cc4, 0x2e0cf0 },   /* DVI2 (unpopulated) */
        { 1u << 4, 0x2e32c4, 0x2e10f0 },   /* DVI3 = hdmi3 */
    };
    unsigned p;

    for (p = 0; p < 4; p++) {
        if (!(ch_hdmi_plugged_mask & ports[p].clkvalid_bit)) {
            regs[ports[p].de_stable_off] = 0;
            regs[ports[p].de_stable_off + 1] = 0;
            regs[ports[p].clk_rate_off] = 0;
            regs[ports[p].clk_rate_off + 1] = 0;
            continue;
        }
        regs[ports[p].de_stable_off] = 0x40;
        regs[ports[p].de_stable_off + 1] = 0;
        regs[ports[p].clk_rate_off] = 1584 & 0xff;
        regs[ports[p].clk_rate_off + 1] = 1584 >> 8;
    }
    for (p = 0; p < ch_vi_raw_count; p++) {
        regs[ch_vi_raw[p].off] = ch_vi_raw[p].val & 0xff;
        regs[ch_vi_raw[p].off + 1] = ch_vi_raw[p].val >> 8;
    }
}

static void ch_m7322_kick_cb(void *opaque)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    ch_vi_poll_inject(ch_riu_regs);
    /* Continuous scaler irq heartbeat: on real hardware irq 42 fires at
     * ~250 Hz steady (vsync/display pipeline + measurement events). The
     * hdmi detection state machine uses it as a progress heartbeat — a
     * trigger-burst-only pattern stalls the stability counters. */
    ch_sc_irq_status = 0x3;
    if (ch_scaler_irq) {
        qemu_set_irq(ch_scaler_irq, 0);
        qemu_set_irq(ch_scaler_irq, 1);
        qemu_set_irq(ch_scaler_irq, 0);
    }
    ch_m7322_kick_parked();
    ch_m7322_bridge_release();
    ch_auth_patch_poll();
    ch_audio_shm_poll();
    ch_gop_vsync_tick(ch_riu_regs);
    ch_ir_poll_inject(ch_riu_regs);
    if (now >= ch_riu_heat_next_dump) {
        ch_riu_heat_dump();
        ch_riu_heat_next_dump = now + 5LL * 1000 * 1000 * 1000;
    }
    timer_mod(ch_m7322_kick_timer,
              qemu_clock_get_ns(QEMU_CLOCK_HOST) + 50 * 1000 * 1000);
}

static uint16_t ch_fcie_events(const uint8_t *regs)
{
    return regs[CH_FCIE_EVENT] | ((uint16_t)regs[CH_FCIE_EVENT + 1] << 8);
}

static uint16_t ch_fcie_int_enable(const uint8_t *regs)
{
    return regs[CH_FCIE_INT_EN] | ((uint16_t)regs[CH_FCIE_INT_EN + 1] << 8);
}

static void ch_fcie_update_irq(uint8_t *regs)
{
    if (ch_fcie_irq) {
        qemu_set_irq(ch_fcie_irq,
                     !!(ch_fcie_events(regs) & ch_fcie_int_enable(regs)));
    }
}

static void ch_sdio_update_irq(uint8_t *regs)
{
    uint16_t events = ch_fcie_reg(regs, 0x241e00);
    uint16_t enable = ch_fcie_reg(regs, 0x241e04);

    if (ch_sdio_irq) {
        qemu_set_irq(ch_sdio_irq, !!(events & enable));
    }
}

/* Sparse instrumentation for the vendor eMMC lock/pad/clock path. The
 * register writes themselves are backed by the generic RIU store, so without
 * these transition logs a hang inside mstar_mci_set_ios() is indistinguishable
 * from a semaphore deadlock. Enable with CH_MMC_HW_TRACE. */
static void ch_mmc_hw_trace_write(uint8_t *regs, hwaddr offset, unsigned size)
{
    static const struct {
        hwaddr off;
        const char *name;
    } simple[] = {
        { 0x1430, "ckg_fcie_syn" },
        { 0x1790, "ckg_fcie" },
        { 0x3d3c, "chiptop_4f" },
        { 0x3d40, "chiptop_50" },
        { 0x3db8, "chiptop_6e" },
        { 0x3dbc, "chiptop_6f" },
        { 0x22261c, "fcie_func_ctl" },
        { 0x22263c, "fcie_ddr_mode" },
        { 0x222654, "fcie_test_mode" },
        { 0x2226e0, "fcie_debug_bus0" },
    };
    static int enabled = -1;
    unsigned i;

    if (enabled < 0) {
        enabled = getenv("CH_MMC_HW_TRACE") != NULL;
    }
    if (!enabled) {
        return;
    }
    for (i = 0; i < ARRAY_SIZE(simple); i++) {
        if (offset < simple[i].off + 2 && offset + size > simple[i].off) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-mmc-hw: %s=0x%04x (write off=0x%lx size=%u)\n",
                          simple[i].name, ch_fcie_reg(regs, simple[i].off),
                          (unsigned long)offset, size);
        }
    }
    if (offset < 0x48000 && offset + size > 0x47e00) {
        hwaddr first = offset > 0x47e00 ? offset : 0x47e00;
        qemu_log_mask(LOG_UNIMP,
                      "ch-mmc-hw: emmcpll write off=0x%lx size=%u first=0x%lx\n",
                      (unsigned long)offset, size, (unsigned long)first);
    }
}

/* Transition-filtered timestamped trace for mmc-scan diagnosis: logs
 * accesses to the fcie completion/irq registers only when the value
 * changes or 5 host-seconds elapsed, so polling loops produce a sparse
 * timeline instead of millions of lines. */
static void ch_scan_trace(const char *tag, hwaddr offset, uint64_t value,
                          bool is_write)
{
    static uint64_t last_val[16];
    static int64_t last_ts[16];
    static unsigned n;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_HOST);
    unsigned slot = (unsigned)((offset & 0xff) / 4) & 15;

    if (!getenv("CH_SCAN_TRACE")) {
        return;
    }
    if (last_val[slot] != value || now - last_ts[slot] > 5000) {
        qemu_log_mask(LOG_UNIMP,
                      "scan-trace: t=%ldms %s off=0x%lx val=0x%lx n=%u\n",
                      (long)now, is_write ? "wr" : "rd", (unsigned long)offset,
                      (unsigned long)value, n);
        last_val[slot] = value;
        last_ts[slot] = now;
        n++;
    }
}


/* MStar EMAC v3 / Albany embedded PHY. The register block is split across
 * two RIU banks: the classic Cadence-style u32 registers use the XIU32
 * bank (each logical offset doubled), while the Julian extension registers
 * use the XIU16 bank with 16-bit halves four bytes apart. DMA addresses
 * programmed into TAR/RBQP are MIU0-relative bus addresses. */
#define CH_EMAC_XIU16_BASE 0x204000
#define CH_EMAC_XIU32_BASE 0x3a4200
#define CH_EMAC_ALBANY_BASE 0x006400
#define CH_EMAC32(x) (CH_EMAC_XIU32_BASE + (hwaddr)(x) * 2)
#define CH_EMAC16(x) (CH_EMAC_XIU16_BASE + (hwaddr)(x) * 2)

#define CH_EMAC_CTL 0x00
#define CH_EMAC_CFG 0x04
#define CH_EMAC_SR  0x08
#define CH_EMAC_TAR 0x0c
#define CH_EMAC_TCR 0x10
#define CH_EMAC_TSR 0x14
#define CH_EMAC_RBQP 0x18
#define CH_EMAC_BUFF 0x1c
#define CH_EMAC_RSR 0x20
#define CH_EMAC_ISR 0x24
#define CH_EMAC_IER 0x28
#define CH_EMAC_IDR 0x2c
#define CH_EMAC_IMR 0x30
#define CH_EMAC_MAN 0x34
#define CH_EMAC_FRA 0x40
#define CH_EMAC_OK  0x4c
#define CH_EMAC_CFG2 0x100
#define CH_EMAC_CFG3 0x104
#define CH_EMAC_RX_DELAY_STATUS 0x108

#define CH_EMAC_CTL_RE 0x4
#define CH_EMAC_CTL_TE 0x8
#define CH_EMAC_SR_MDIO 0x2
#define CH_EMAC_SR_IDLE 0x4
#define CH_EMAC_TSR_IDLE_BITS 0x1ff8
#define CH_EMAC_TSR_COMP 0x20
#define CH_EMAC_INT_DONE 0x001
#define CH_EMAC_INT_RCOM 0x002
#define CH_EMAC_INT_RBNA 0x004
#define CH_EMAC_INT_TCOM 0x080
#define CH_EMAC_INT_MASK 0xdff
#define CH_EMAC_DESC_DONE 0x1
#define CH_EMAC_DESC_WRAP 0x2
#define CH_EMAC_RX_DESCS 256
#define CH_EMAC_RX_BUFF_SIZE 0x800

typedef struct ChEmacState {
    NetClientState *nc;
    qemu_irq irq;
    MemReentrancyGuard net_guard;
    uint32_t ctl, cfg, tar, tcr, tsr, rbqp, buff, rsr;
    uint32_t isr, imr, man, fra, rx_ok;
    uint32_t cfg2, cfg3, delay_status;
    bool rx_pending;
    unsigned rx_next;
} ChEmacState;

static ChEmacState ch_emac;

static uint32_t ch_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void ch_st32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static bool ch_overlap(hwaddr offset, unsigned size, hwaddr base, unsigned len)
{
    return offset < base + len && offset + size > base;
}

/* Minimal EHCI host-controller facade for the four MStar UHC blocks.
 * The vendor glue expects the standard capability registers at the UHC
 * base, with operational registers after a 0x10-byte capability area.
 * No USB device model is attached; this model is only the idle root-hub
 * register semantics needed for driver probe, reset, halt and run.
 * Offsets are RIU-aperture byte offsets for ports 0, 1, 2 and 3. */
static const uint32_t ch_ehci_uhc_bases[] = {
    0x204800, 0x201a00, 0x227200, 0x244c00,
};
#define CH_EHCI_CAPLEN 0x10
#define CH_EHCI_USBCMD 0x00
#define CH_EHCI_USBSTS 0x04
#define CH_EHCI_CMD_RUN   BIT(0)
#define CH_EHCI_CMD_RESET BIT(1)
#define CH_EHCI_STS_HALT  BIT(12)

/* QEMU models the four independent EHCI cores, but their MMIO regions are
 * deliberately not mapped into the system bus: MStar exposes them through
 * the byte-spread RIU layout instead. The RIU accessors below translate
 * that layout and dispatch the equivalent logical EHCI register access. */
static EHCIState *ch_ehci_states[ARRAY_SIZE(ch_ehci_uhc_bases)];

static int ch_ehci_port_index(hwaddr offset)
{
    for (unsigned i = 0; i < ARRAY_SIZE(ch_ehci_uhc_bases); i++) {
        if (offset >= ch_ehci_uhc_bases[i] &&
            offset < ch_ehci_uhc_bases[i] + 0x200) {
            return (int)i;
        }
    }
    return -1;
}

/* MStar spreads each logical 32-bit EHCI register as two 16-bit halves
 * four bytes apart, and doubles logical byte offsets inside each 0x100
 * window (see ehci_readl/writel in the vendor driver). */
static hwaddr ch_ehci_phys(uint32_t uhc, uint32_t logical)
{
    return uhc + (logical & ~0xffU) + ((logical & 0xffU) << 1);
}

static uint32_t ch_ehci_read32(const uint8_t *regs, hwaddr p)
{
    return (ch_le32(regs + p) & 0xffff) |
           ((ch_le32(regs + p + 4) & 0xffff) << 16);
}

static bool ch_ehci_op_trace_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        enabled = getenv("CH_EHCI_OP_TRACE") != NULL;
    }
    return enabled != 0;
}

/* Translate one physical half-register access in the MStar spread layout.
 * The vendor accessor performs one 32-bit access at doubled logical offset
 * for the low 16 bits and another four bytes later for the high 16 bits.
 * Return the logical EHCI byte offset and which half this access carries. */
static bool ch_ehci_translate(hwaddr offset, unsigned size, int *index,
                              uint32_t *logical, bool *high)
{
    int idx = ch_ehci_port_index(offset);
    hwaddr rel;

    if (idx < 0 || size != 4 || !ch_ehci_states[idx]) {
        return false;
    }
    rel = offset - ch_ehci_uhc_bases[idx];
    if (rel >= 0x100 || (rel & 3)) {
        return false;
    }

    *index = idx;
    *high = rel & 4;
    *logical = (uint32_t)((rel & ~4ULL) >> 1);
    return true;
}

/* Map the MStar logical operational layout onto QEMU's standard EHCI
 * register regions. The first six operational registers are architecturally
 * compatible, but MStar moves CONFIGFLAG to logical 0x1c and PORTSC to
 * logical 0x30 (instead of 0x40/0x44 in the EHCI specification). */
static bool ch_ehci_qemu_region(EHCIState *ehci, uint32_t logical,
                                MemoryRegion **mr, hwaddr *addr)
{
    if (logical < 0x10) {
        *mr = &ehci->mem_caps;
        *addr = logical;
        return true;
    }
    if (logical >= 0x10 && logical < 0x2c) {
        *mr = &ehci->mem_opreg;
        *addr = logical - 0x10;
        return true;
    }
    if (logical == 0x2c) {
        *mr = &ehci->mem_opreg;
        *addr = 0x40 - 0x10;
        return true;
    }
    if (logical == 0x30) {
        *mr = &ehci->mem_ports;
        *addr = 0;
        return true;
    }
    return false;
}

/* Decode the byte-lane form used by the vendor hcd_readb/hcd_writeb
 * helpers. A logical 32-bit register occupies an eight-byte physical group:
 * bytes 0/1 of the low half at offsets 0/1, and bytes 2/3 of the logical
 * word as bytes 0/1 of the high half at offsets 4/5. The upper two bytes of
 * each physical half-slot are padding. */
static bool ch_ehci_byte_translate(hwaddr offset, int *index,
                                   uint32_t *logical, unsigned *shift,
                                   bool *padding)
{
    int idx = ch_ehci_port_index(offset);
    hwaddr rel;
    unsigned lane;

    if (idx < 0 || !ch_ehci_states[idx]) {
        return false;
    }
    rel = offset - ch_ehci_uhc_bases[idx];
    if (rel >= 0x100) {
        return false;
    }

    lane = rel & 3;
    *index = idx;
    *logical = (uint32_t)((rel & ~7ULL) >> 1);
    *shift = ((rel & 4) ? 16 : 0) + lane * 8;
    *padding = lane >= 2;
    return true;
}

static uint32_t ch_ehci_logical_read(int idx, uint32_t logical,
                                     const uint8_t *regs)
{
    MemoryRegion *mr;
    hwaddr addr;
    uint64_t qv = 0;
    uint32_t v;
    bool op_trace = ch_ehci_op_trace_enabled();

    if (ch_ehci_qemu_region(ch_ehci_states[idx], logical, &mr, &addr)) {
        if (memory_region_dispatch_read(mr, addr, &qv,
                                        size_memop(4) | MO_LE,
                                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            qv = 0;
        }
        if (op_trace && logical >= 0x10 && logical <= 0x30) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-ehci-op: read uhc%d logical=0x%x value=%08x\n",
                          idx, logical, (unsigned)qv);
        }
        return (uint32_t)qv;
    }

    v = ch_ehci_read32(regs, ch_ehci_phys(ch_ehci_uhc_bases[idx], logical));
    /* BMCS is a MStar bus-monitor/status register at logical 0x40
     * (0x10 bytes of operational-register base plus its 0x30-byte
     * struct offset). Bits 10:9 encode the attached port speed; report
     * high speed when QEMU's PORTSC shows an enabled high-speed device. */
    if (logical == 0x40) {
        uint64_t portsc = 0;
        memory_region_dispatch_read(&ch_ehci_states[idx]->mem_ports, 0,
                                    &portsc, size_memop(4) | MO_LE,
                                    MEMTXATTRS_UNSPECIFIED);
        v &= ~(3U << 9);
        if ((portsc & 0x5) == 0x5) { /* CONNECT | PE */
            v |= 2U << 9;
        }
    }
    return v;
}

static void ch_ehci_logical_write(int idx, uint32_t logical,
                                  uint8_t *regs, uint32_t nv)
{
    MemoryRegion *mr;
    hwaddr addr;

    if (ch_ehci_qemu_region(ch_ehci_states[idx], logical, &mr, &addr)) {
        if (ch_ehci_op_trace_enabled() && logical >= 0x10 && logical <= 0x30) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-ehci-op: write uhc%d logical=0x%x value=%08x\n",
                          idx, logical, nv);
        }
        memory_region_dispatch_write(mr, addr, nv, size_memop(4) | MO_LE,
                                     MEMTXATTRS_UNSPECIFIED);
        return;
    }

    {
        hwaddr phys = ch_ehci_phys(ch_ehci_uhc_bases[idx], logical);
        ch_st32(regs + phys, nv & 0xffff);
        ch_st32(regs + phys + 4, nv >> 16);
    }
}

static bool ch_ehci_mmio_read(hwaddr offset, unsigned size,
                              const uint8_t *regs, uint64_t *out)
{
    int idx;
    uint32_t logical, v = 0;
    bool high;

    if (size == 1) {
        unsigned shift;
        bool padding;

        if (!ch_ehci_byte_translate(offset, &idx, &logical, &shift, &padding)) {
            return false;
        }
        if (padding) {
            *out = 0;
        } else {
            v = ch_ehci_logical_read(idx, logical, regs);
            *out = (v >> shift) & 0xff;
        }
        if (getenv("CH_USB_TRACE")) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-ehci: read8 uhc%d logical=0x%x shift=%u phys=0x%x value=0x%x raw=0x%x\n",
                          idx, logical, shift, (unsigned)offset,
                          (unsigned)*out, v);
        }
        return true;
    }

    if (!ch_ehci_translate(offset, size, &idx, &logical, &high)) {
        return false;
    }
    v = ch_ehci_logical_read(idx, logical, regs);

    *out = high ? (v >> 16) : (v & 0xffff);
    if (getenv("CH_USB_TRACE")) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-ehci: read uhc%d logical=0x%x half=%u phys=0x%x value=0x%x raw=0x%x\n",
                      idx, logical, high, (unsigned)offset,
                      (unsigned)*out, v);
    }
    return true;
}

static bool ch_ehci_mmio_write(hwaddr offset, unsigned size,
                               uint8_t *regs, uint64_t value)
{
    int idx;
    uint32_t logical, cur = 0, nv;
    bool high;
    uint64_t qv = 0;
    MemoryRegion *mr;
    hwaddr addr;

    if (size == 1) {
        unsigned shift;
        bool padding;
        uint32_t mask;

        if (!ch_ehci_byte_translate(offset, &idx, &logical, &shift, &padding)) {
            return false;
        }
        if (!padding) {
            cur = ch_ehci_logical_read(idx, logical, regs);
            mask = 0xffU << shift;
            nv = (cur & ~mask) | (((uint32_t)value & 0xff) << shift);
            ch_ehci_logical_write(idx, logical, regs, nv);
        }
        if (getenv("CH_USB_TRACE")) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-ehci: write8 uhc%d logical=0x%x shift=%u phys=0x%x byte=0x%x\n",
                          idx, logical, shift, (unsigned)offset,
                          (unsigned)value & 0xff);
        }
        return true;
    }

    if (!ch_ehci_translate(offset, size, &idx, &logical, &high)) {
        return false;
    }

    if (ch_ehci_qemu_region(ch_ehci_states[idx], logical, &mr, &addr) &&
            memory_region_dispatch_read(mr, addr, &qv, size_memop(4) | MO_LE,
                                        MEMTXATTRS_UNSPECIFIED) == MEMTX_OK) {
        cur = (uint32_t)qv;
    } else if (!ch_ehci_qemu_region(ch_ehci_states[idx], logical, &mr, &addr)) {
        cur = ch_ehci_logical_read(idx, logical, regs);
    }
    if (high) {
        nv = (cur & 0xffff) | (((uint32_t)value & 0xffff) << 16);
    } else {
        nv = (cur & 0xffff0000) | ((uint32_t)value & 0xffff);
    }
    ch_ehci_logical_write(idx, logical, regs, nv);
    if (getenv("CH_USB_TRACE")) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-ehci: write uhc%d logical=0x%x half=%u phys=0x%x halfval=0x%x merged=0x%x\n",
                      idx, logical, high, (unsigned)offset,
                      (unsigned)value & 0xffff, nv);
    }
    return true;
}

static uint32_t ch_emac_xiu16_read(uint8_t *regs, uint32_t logical)
{
    hwaddr p = CH_EMAC16(logical);
    return (ch_le32(regs + p) & 0xffff) |
           ((ch_le32(regs + p + 4) & 0xffff) << 16);
}

static bool ch_emac_trace_enabled(void)
{
    return getenv("CH_EMAC_TRACE") != NULL;
}

static void ch_emac_update_irq(void)
{
    bool active;

    if (!ch_emac.irq) {
        return;
    }
    active = !!(ch_emac.isr & ~ch_emac.imr & CH_EMAC_INT_MASK);
    if ((ch_emac.cfg3 & 0x80) && (ch_emac.delay_status & 0x8000)) {
        active = true;
    }
    qemu_set_irq(ch_emac.irq, active);
}

static bool ch_emac_rx_done_pending(void)
{
    if (!ch_miu0_host || ch_emac.rbqp > ch_miu0_host_size ||
        CH_EMAC_RX_DESCS * 8 > ch_miu0_host_size - ch_emac.rbqp) {
        return false;
    }
    for (unsigned i = 0; i < CH_EMAC_RX_DESCS; i++) {
        uint8_t *d = ch_miu0_host + ch_emac.rbqp + i * 8;
        if (ch_le32(d) & CH_EMAC_DESC_DONE) {
            return true;
        }
    }
    return false;
}

static void ch_emac_tx_complete(void)
{
    unsigned len = ch_emac.tcr & 0x7ff;

    if (!len) {
        return;
    }
    if (ch_miu0_host && ch_emac.tar < ch_miu0_host_size &&
        len <= ch_miu0_host_size - ch_emac.tar) {
        if (ch_emac.nc) {
            qemu_send_packet(ch_emac.nc, ch_miu0_host + ch_emac.tar, len);
        }
        ch_emac.fra++;
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ch-emac: invalid TX dma tar=0x%x len=%u\n",
                      ch_emac.tar, len);
    }
    ch_emac.tsr |= CH_EMAC_TSR_COMP | CH_EMAC_TSR_IDLE_BITS;
    ch_emac.isr |= CH_EMAC_INT_TCOM;
    if (ch_emac_trace_enabled()) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-emac: tx tar=0x%x len=%u dst=%02x:%02x:%02x:%02x:%02x:%02x\n",
                      ch_emac.tar, len,
                      len > 0 ? ch_miu0_host[ch_emac.tar] : 0,
                      len > 1 ? ch_miu0_host[ch_emac.tar + 1] : 0,
                      len > 2 ? ch_miu0_host[ch_emac.tar + 2] : 0,
                      len > 3 ? ch_miu0_host[ch_emac.tar + 3] : 0,
                      len > 4 ? ch_miu0_host[ch_emac.tar + 4] : 0,
                      len > 5 ? ch_miu0_host[ch_emac.tar + 5] : 0);
    }
    ch_emac_update_irq();
}

static ssize_t ch_emac_receive(NetClientState *nc, const uint8_t *buf,
                               size_t size)
{
    uint8_t *frame = (uint8_t *)buf;
    uint8_t padded[1600];
    size_t wire_len = size;

    (void)nc;
    if (wire_len < 60) {
        memset(padded, 0, 60);
        memcpy(padded, buf, wire_len);
        frame = padded;
        wire_len = 60;
    }
    if (!(ch_emac.ctl & CH_EMAC_CTL_RE) || !ch_emac.rbqp ||
        !ch_miu0_host || wire_len + 4 > CH_EMAC_RX_BUFF_SIZE) {
        return size;
    }
    if (ch_emac.rbqp > ch_miu0_host_size ||
        CH_EMAC_RX_DESCS * 8 > ch_miu0_host_size - ch_emac.rbqp) {
        return size;
    }

    for (unsigned n = 0; n < CH_EMAC_RX_DESCS; n++) {
        unsigned idx = (ch_emac.rx_next + n) % CH_EMAC_RX_DESCS;
        uint8_t *d = ch_miu0_host + ch_emac.rbqp + idx * 8;
        uint32_t a = ch_le32(d);
        uint32_t buf_miu;
        if (a & CH_EMAC_DESC_DONE) {
            continue;
        }
        buf_miu = a & ~(CH_EMAC_DESC_DONE | CH_EMAC_DESC_WRAP);
        if (buf_miu > ch_miu0_host_size ||
            wire_len + 4 > ch_miu0_host_size - buf_miu) {
            break;
        }
        memcpy(ch_miu0_host + buf_miu, frame, wire_len);
        memset(ch_miu0_host + buf_miu + wire_len, 0, 4);
        /* The hardware-visible length includes the four FCS bytes. */
        ch_st32(d + 4, (uint32_t)(wire_len + 4));
        ch_st32(d, a | CH_EMAC_DESC_DONE);
        ch_emac.rx_next = (idx + 1) % CH_EMAC_RX_DESCS;
        ch_emac.rx_pending = true;
        ch_emac.rx_ok++;
        ch_emac.rsr |= 0x2;
        ch_emac.isr |= CH_EMAC_INT_RCOM;
        if (ch_emac.cfg3 & 0x80) {
            ch_emac.delay_status |= 0x8000;
        }
        if (ch_emac_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-emac: rx idx=%u buf=0x%x len=%u dst=%02x:%02x:%02x:%02x:%02x:%02x\n",
                          idx, buf_miu, (unsigned)wire_len,
                          frame[0], frame[1], frame[2],
                          frame[3], frame[4], frame[5]);
        }
        ch_emac_update_irq();
        return size;
    }

    ch_emac.rsr |= 0x8;
    ch_emac.isr |= CH_EMAC_INT_RBNA;
    ch_emac_update_irq();
    return size;
}

static NetClientInfo ch_emac_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = ch_emac_receive,
};

static void ch_emac_reset(void)
{
    NetClientState *nc = ch_emac.nc;
    qemu_irq irq = ch_emac.irq;

    memset(&ch_emac, 0, sizeof(ch_emac));
    ch_emac.nc = nc;
    ch_emac.irq = irq;
    ch_emac.imr = 0xffffffff;
    ch_emac.tsr = CH_EMAC_TSR_IDLE_BITS;
    if (irq) {
        qemu_set_irq(irq, 0);
    }
}

static void ch_emac_init(void)
{
    const char *id = getenv("CH_NETDEV");
    NetClientState *peer;

    if (!id || !*id) {
        id = "ch-net0";
    }
    peer = qemu_find_netdev(id);
    if (!peer) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-emac: netdev %s absent, ethernet link down\n", id);
        ch_emac_reset();
        return;
    }
    {
        NICConf conf = {0};
        NICState *nic;

        conf.peers.ncs[0] = peer;
        conf.peers.queues = 1;
        nic = qemu_new_nic(&ch_emac_net_info, &conf, "ch-emac", "ch-emac0",
                           &ch_emac.net_guard, NULL);
        ch_emac.nc = qemu_get_queue(nic);
    }
    qemu_log_mask(LOG_UNIMP, "ch-emac: attached to netdev %s\n", id);
    ch_emac_reset();
}

/* Merge one architectural u32 value into a byte-lane read result. Only the
 * overlapping lanes are replaced so unaligned/narrow guest accesses retain
 * the backing-store bytes outside the register. */
static void ch_emac_overlay_u32(hwaddr offset, unsigned size, hwaddr reg,
                                uint32_t rv, uint64_t *value)
{
    for (unsigned i = 0; i < size; i++) {
        hwaddr a = offset + i;
        if (a >= reg && a < reg + 4) {
            unsigned lane = a - reg;
            *value = (*value & ~(0xffULL << (8 * i))) |
                     ((uint64_t)((rv >> (8 * lane)) & 0xff) << (8 * i));
        }
    }
}

static uint64_t ch_emac_read_adjust(uint8_t *regs, hwaddr offset,
                                    unsigned size, uint64_t value)
{
    struct {
        uint32_t logical;
        uint32_t value;
    } low[] = {
        { CH_EMAC_CTL, ch_emac.ctl },
        { CH_EMAC_CFG, ch_emac.cfg },
        { CH_EMAC_SR, CH_EMAC_SR_MDIO | CH_EMAC_SR_IDLE },
        { CH_EMAC_TAR, ch_emac.tar },
        { CH_EMAC_TCR, ch_emac.tcr },
        { CH_EMAC_TSR, ch_emac.tsr | CH_EMAC_TSR_IDLE_BITS },
        { CH_EMAC_RBQP, ch_emac.rbqp },
        { CH_EMAC_BUFF, ch_emac.buff },
        { CH_EMAC_RSR, ch_emac.rsr },
        { CH_EMAC_IER, ~ch_emac.imr },
        { CH_EMAC_IDR, ch_emac.imr },
        { CH_EMAC_IMR, ch_emac.imr },
        { CH_EMAC_MAN, ch_emac.man },
        { CH_EMAC_FRA, ch_emac.fra },
        { CH_EMAC_OK, ch_emac.rx_ok },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(low); i++) {
        ch_emac_overlay_u32(offset, size, CH_EMAC32(low[i].logical),
                            low[i].value, &value);
    }

    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_ISR), 4)) {
        uint32_t isr = ch_emac.isr;
        ch_emac_overlay_u32(offset, size, CH_EMAC32(CH_EMAC_ISR), isr, &value);
        if (ch_emac_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-emac: isr read 0x%x imr=0x%x delay=0x%x\n",
                          isr, ch_emac.imr, ch_emac.delay_status);
        }
        /* The Cadence-style interrupt status register is read-clear. */
        ch_emac.isr = 0;
        ch_emac_update_irq();
    }

    /* XIU16 Julian configuration registers are naturally backed by the RIU
     * byte store; keep the cached copies synchronized for irq logic. */
    if (ch_overlap(offset, size, CH_EMAC16(CH_EMAC_CFG3), 8)) {
        uint32_t cfg3 = ch_emac_xiu16_read(regs, CH_EMAC_CFG3);
        ch_emac_overlay_u32(offset, size, CH_EMAC16(CH_EMAC_CFG3),
                            cfg3 & 0xffff, &value);
    }
    if (ch_overlap(offset, size, CH_EMAC16(CH_EMAC_RX_DELAY_STATUS), 8)) {
        uint32_t ds = ch_emac.delay_status;
        ch_emac_overlay_u32(offset, size,
                            CH_EMAC16(CH_EMAC_RX_DELAY_STATUS), ds, &value);
        if (ch_emac_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-emac: delay-status read 0x%x isr=0x%x imr=0x%x off=0x%x size=%u\n",
                          ds, ch_emac.isr, ch_emac.imr,
                          (unsigned)offset, size);
        }
        ch_emac.delay_status &= ~0x8000;
        ch_emac_update_irq();
    }

    /* Albany embedded PHY MMIO: one u32 per MII register at +4*n. Report a
     * permanently linked 100/full PHY with completed autonegotiation. */
    if (offset < CH_EMAC_ALBANY_BASE + 0x80 &&
        offset + size > CH_EMAC_ALBANY_BASE) {
        for (unsigned i = 0; i < size; i++) {
            hwaddr a = offset + i;
            unsigned rel = a - CH_EMAC_ALBANY_BASE;
            unsigned regn = rel / 4;
            unsigned lane = rel & 3;
            uint32_t pv;
            if (a < CH_EMAC_ALBANY_BASE || lane > 3 || regn >= 32) {
                continue;
            }
            switch (regn) {
            case 0: /* BMCR: speed 100, full duplex; reset is self-clearing */
                pv = ch_le32(regs + CH_EMAC_ALBANY_BASE) & ~0x8000;
                if (!pv) {
                    pv = 0x3000;
                }
                break;
            case 1: /* BMSR */
                pv = 0x782d;
                break;
            case 2:
                pv = 0x0022;
                break;
            case 3:
                pv = 0x1540;
                break;
            case 4: /* ADVERTISE */
                pv = ch_le32(regs + CH_EMAC_ALBANY_BASE + 16);
                if (!pv) {
                    pv = 0x1e1;
                }
                break;
            case 5: /* LPA: peer offers all 10/100 modes */
                pv = 0x1e1;
                break;
            default:
                continue;
            }
            value = (value & ~(0xffULL << (8 * i))) |
                    ((uint64_t)((pv >> (8 * lane)) & 0xff) << (8 * i));
        }
    }
    return value;
}

static void ch_emac_write_adjust(uint8_t *regs, hwaddr offset,
                                 uint64_t value, unsigned size)
{
    uint32_t old_cfg3 = ch_emac.cfg3;

    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_CTL), 4)) {
        ch_emac.ctl = ch_le32(regs + CH_EMAC32(CH_EMAC_CTL));
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_CFG), 4)) {
        ch_emac.cfg = ch_le32(regs + CH_EMAC32(CH_EMAC_CFG));
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_TAR), 4)) {
        ch_emac.tar = ch_le32(regs + CH_EMAC32(CH_EMAC_TAR));
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_RBQP), 4)) {
        ch_emac.rbqp = ch_le32(regs + CH_EMAC32(CH_EMAC_RBQP)) & ~3;
        ch_emac.rx_next = 0;
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_BUFF), 4)) {
        ch_emac.buff = ch_le32(regs + CH_EMAC32(CH_EMAC_BUFF));
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_MAN), 4)) {
        ch_emac.man = ch_le32(regs + CH_EMAC32(CH_EMAC_MAN));
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_TSR), 4)) {
        ch_emac.tsr &= ~(uint32_t)value;
        ch_emac.tsr |= CH_EMAC_TSR_IDLE_BITS;
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_RSR), 4)) {
        ch_emac.rsr &= ~(uint32_t)value;
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_IER), 4)) {
        ch_emac.imr &= ~(uint32_t)value;
        ch_emac_update_irq();
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_IDR), 4)) {
        ch_emac.imr |= (uint32_t)value;
        ch_emac_update_irq();
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_ISR), 4)) {
        ch_emac.isr &= ~(uint32_t)value;
        ch_emac_update_irq();
    }
    if (ch_overlap(offset, size, CH_EMAC32(CH_EMAC_TCR), 4)) {
        ch_emac.tcr = ch_le32(regs + CH_EMAC32(CH_EMAC_TCR));
        if (ch_emac_trace_enabled()) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-emac: tcr write val=0x%x ctl=0x%x tar=0x%x\n",
                          (unsigned)value, ch_emac.ctl, ch_emac.tar);
        }
        if ((ch_emac.ctl & CH_EMAC_CTL_TE) && (ch_emac.tcr & 0x7ff)) {
            ch_emac_tx_complete();
        }
    }

    if (ch_overlap(offset, size, CH_EMAC16(CH_EMAC_CFG2), 8)) {
        ch_emac.cfg2 = ch_emac_xiu16_read(regs, CH_EMAC_CFG2);
    }
    if (ch_overlap(offset, size, CH_EMAC16(CH_EMAC_CFG3), 8)) {
        ch_emac.cfg3 = ch_emac_xiu16_read(regs, CH_EMAC_CFG3);
        if (getenv("CH_EMAC_TRACE") && ch_emac.cfg3 != old_cfg3) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-emac: cfg3 0x%x -> 0x%x (write off=0x%x val=0x%x)\n",
                          old_cfg3, ch_emac.cfg3, (unsigned)offset,
                          (unsigned)value);
        }
        if ((ch_emac.cfg3 & 0x80) && !(old_cfg3 & 0x80)) {
            if (ch_emac.rx_pending && ch_emac_rx_done_pending()) {
                ch_emac.delay_status |= 0x8000;
            } else {
                ch_emac.rx_pending = false;
            }
        }
        ch_emac_update_irq();
    }

    /* BMCR reset is self-clearing on the internal PHY model. */
    if (ch_overlap(offset, size, CH_EMAC_ALBANY_BASE, 4) &&
        (ch_le32(regs + CH_EMAC_ALBANY_BASE) & 0x8000)) {
        uint32_t bmcr = ch_le32(regs + CH_EMAC_ALBANY_BASE) & ~0x8000;
        ch_st32(regs + CH_EMAC_ALBANY_BASE, bmcr);
    }
}

static void ch_m7322_riu_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    /* Scaler irq ack: the irq handler writes 0 to 0x2601fc after reading
     * the status at 0x260278 — model write-to-clear of the irq bits. */
    if (offset >= 0x2601fc && offset < 0x260200) {
        ch_sc_irq_status = 0;
    }
    /* HDMI RX measurement irq handshake: the firmware pulses trigger bits
     * 2/3 of the per-port measurement control register to start a sync
     * measurement; the real hardware sets the measurement-done irq bit
     * (bit0 of the per-port irq status at control+0xe4) shortly after,
     * and the firmware acks it by writing bit15 which clears bit0 again.
     * Model the done bit as set immediately when a trigger pulse arrives
     * so the measurement loop always completes with the injected result
     * values. */
    {
        static const struct {
            uint32_t trig;
            uint32_t irq;
        } vi_meas[4] = {
            { 0x2e0cf8, 0x2e0ddc },   /* DVI0 */
            { 0x2e12f8, 0x2e13dc },   /* DVI1 */
            { 0x2e18f8, 0x2e19dc },   /* DVI2 */
            { 0x2e32f8, 0x2e33dc },   /* DVI3 */
        };
        uint8_t *regs = opaque;
        unsigned p;
        for (p = 0; p < 4; p++) {
            if (offset == vi_meas[p].trig && (value & 0xc)) {
                regs[vi_meas[p].irq] |= 1;
                /* Real hardware raises the scaler interrupt (GIC 42) when a
                 * measurement completes; the driver irq handler then extracts
                 * and validates the measurement. Without it the hdmi detect
                 * loop never progresses past the trigger phase. */
                if (ch_scaler_irq) {
                    /* drop-then-raise: produces a fresh edge on every trigger
                     * while holding the line long enough for the GIC edge
                     * detector (a same-cycle pulse is invisible). */
                    qemu_set_irq(ch_scaler_irq, 0);
                    qemu_set_irq(ch_scaler_irq, 1);
                }
                /* Live-stream wobble: real hardware measurement counters
                 * (packet counts etc) jitter slightly between measurement
                 * cycles, and the hdmi detect logic treats an unchanging
                 * count as a dead stream. Toggle bit0 of the small-count
                 * measurement registers on every trigger. */
                {
                    static const uint32_t wob[] = {
                        0x2e6340, 0x2e6740, 0x2e6d40,
                        0x2e6590, 0x2e6598,
                    };
                    unsigned wi, mi;
                    for (wi = 0; wi < sizeof(wob) / sizeof(wob[0]); wi++) {
                        for (mi = 0; mi < ch_vi_msr_count; mi++) {
                            if (ch_vi_msr[mi].off == wob[wi]) {
                                ch_vi_msr[mi].val ^= 1;
                            }
                        }
                    }
                }
            }
            if (offset == vi_meas[p].irq && (value & 0x8000)) {
                regs[vi_meas[p].irq] &= ~1;
                if (ch_scaler_irq) {
                    qemu_set_irq(ch_scaler_irq, 0);
                }
            }
        }
    }

    uint8_t *regs = opaque;

    if (offset >= 0x1c00 && offset <= 0x1c20) {
        qemu_log_mask(LOG_UNIMP, "ch-vi: pm wr 0x%x = 0x%lx\n",
                      (unsigned)offset, (unsigned long)value);
    }
    /* PM clock-status clear register (0x1c08): writing a 1 bit clears the
     * matching transition-latch bit at 0x1c10 — decoded from utpa2k
     * _Hal_tmds_GetClockValidFlag. Without this the latch can never be
     * cleared and the hdmi power-control state machine flaps. */
    if (offset == 0x1c08 || offset == 0x1c09) {
        unsigned clr = (unsigned)(value << ((offset - 0x1c08) * 8)) & 0xff;
        ch_hdmi_clkvalid_mask &= ~(uint8_t)clr;
        if (clr) {
            regs[0x1c10] = ch_hdmi_clkvalid_mask;
        }
    }
    if (offset >= 0x2e08c0 && offset <= 0x2e18d0 && (offset & 0xff) >= 0xc0) {
        qemu_log_mask(LOG_UNIMP, "ch-vi: clkdet wr 0x%x = 0x%lx\n",
                      (unsigned)offset, (unsigned long)value);
    }
    /* Clock-detect arming (0x1c0c): per-port bit set arms unstable-edge
     * detection, clear arms stable-edge detection — written by monaco
     * _Hal_tmds_GetClockValidFlag when consuming a latch bit. */
    if (offset == 0x1c0c || offset == 0x1c0d) {
        unsigned shift = (offset - 0x1c0c) * 8;
        unsigned arm = (unsigned)(value >> shift) & 0xff;
        if (arm != (ch_hdmi_arm_mask & 0xff)) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-vi: clock-detect arm 0x%02x -> 0x%02x\n",
                          ch_hdmi_arm_mask, arm & 0x1e);
        }
        ch_hdmi_arm_mask = (uint8_t)(arm & 0x1e);
    }
    /* writes to the latch register itself never stick: it is a hardware
     * status output, owned by the transition model. */

    if (offset >= CH_FCIE_EVENT - 0x10 && offset <= CH_FCIE_RST + 4) {
        ch_scan_trace("fcie", offset, value, true);
    }
    uint16_t old_event = regs[CH_FCIE_EVENT] |
                         ((uint16_t)regs[CH_FCIE_EVENT + 1] << 8);
    uint8_t old_status = regs[CH_FCIE_SD_STATUS];
    uint8_t old_status_hi = regs[CH_FCIE_SD_STATUS + 1];
    unsigned i;

    uint16_t old_aes_ctrl = ch_fcie_reg(regs, 0x247940);
    uint16_t old_aes_status = ch_fcie_reg(regs, 0x2479fc);
    uint16_t old_aes2_ctrl = ch_fcie_reg(regs, 0x227b40);
    uint16_t old_aes2_status = ch_fcie_reg(regs, 0x227bfc);
    uint16_t old_sha_ctrl = ch_fcie_reg(regs, CH_SHA_CTRL);
    uint16_t old_rsa_ctrl = ch_fcie_reg(regs, CH_RSA_CTRL);
    uint16_t old_int_exp = ch_fcie_reg(regs, CH_RSA_INT_EXP);
    uint16_t old_clk_ctrl = ch_fcie_reg(regs, CH_CLK_MEAS_CTRL);
    uint16_t old_sdio_event = ch_fcie_reg(regs, 0x241e00);
    uint16_t old_sdio_ctrl = ch_fcie_reg(regs, 0x241e30);

    if (ch_riu_heat_active()) {
        ch_riu_heat_count(ch_riu_write_heat, offset);
    }
    /* STR presence ping at 0x1F001D54: firmware writes 0xbabe and polls for
     * the 0xdead acknowledgement normally produced by the secure agent.
     * Answer instantly; no resident STR agent is emulated yet. */
    if (offset == 0x1d54 && size == 4 && value == 0xbabe) {
        value = 0xdead;
    }
    /* SECISR_ACKCODE2 (0x1F202B04): the secure command engine consumes the
     * guest's acknowledge write; reads of the ack register must report 0.
     * The completion code is echoed on the status register 0x1F202C04 so
     * the driver's "wait for status == issued code" poll can finish. */
    if (offset == 0x202b04 && size == 2) {
        ch_sec_cmd_code = (uint16_t)value;
    }
    ch_m7322_kick_parked();
    ch_m7322_bridge_release();
    if (ch_trace_regs() && offset >= 0x206780 && offset < 0x2067a0) {
        qemu_log_mask(LOG_UNIMP, "ch-magic: write offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n",
                      offset, size, value);
    }
    if (ch_trace_regs() && offset >= 0x72b8 && offset < 0x72d8) {
        qemu_log_mask(LOG_UNIMP, "ch-str: write offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%llx\n", offset, size,
                      (unsigned long long)value);
    }
    if (offset >= 0x7a00 && offset < 0x7c00) {
        static uint64_t ir_writes;
        ir_writes++;
        if (ir_writes <= 40 || !(ir_writes & (ir_writes - 1))) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-ir: write offset=0x%" HWADDR_PRIx
                          " size=%u value=0x%" PRIx64 " n=%" PRIu64 "\n",
                          offset, size, (uint64_t)value, ir_writes);
        }
    }
    /* IR decoder mode bits live in GLHRM[13:12]. The stock kernel starts in
     * fulldecode mode and switches to rawdecode after loading ir_config.ini. */
    if (offset <= CH_IR_GLHRM_LO && offset + size > CH_IR_GLHRM_LO) {
        unsigned mode = (value >> 12) & 3;
        if (mode && mode != ch_ir_mode) {
            qemu_log_mask(LOG_UNIMP, "ch-ir: decoder mode %u\n", mode);
            ch_ir_mode = mode;
        }
    }
    /* IR fifo read pulse: popping the fifo empties one entry. */
    if (offset < CH_IR_RD_PULSE_HI + 1 && offset + size > CH_IR_RD_PULSE_LO) {
        if (ch_ir_fifo_count) {
            ch_ir_fifo_head = (ch_ir_fifo_head + 1) % CH_IR_FIFO_LEN;
            ch_ir_fifo_count--;
            ch_ir_fifo_refresh(ch_riu_regs);
        }
        if (!ch_ir_fifo_count && ch_ir_irq) {
            qemu_set_irq(ch_ir_irq, 0);
        }
    }
    if (ch_ehci_mmio_write(offset, size, opaque, value)) {
        return;
    }
    ch_riu_state_write(opaque, offset, value, size);
    /* Audio SE IDMA control byte (bank 0x11 register 0x2a80, physical
     * RIU byte 0x1F225500). Bits 3/4 are write-to-start transfer controls;
     * the DSP/IDMA engine clears them when the requested SRAM transfer is
     * complete. The audio DSP itself is not emulated, but these control
     * bits are pulse-like and must not remain busy forever. */
    if (offset <= 0x225500 && offset + size > 0x225500) {
        regs[0x225500] &= ~0x18;
    }
    ch_mmc_hw_trace_write(regs, offset, size);
    ch_emac_write_adjust(regs, offset, value, size);
    /* GOP_INT writes: masking VS0 (bit0 set) acknowledges the emulated
     * vsync status bit so the driver's ClearIRQ sequence completes. */
    {
        int gi;
        for (gi = 0; gi < 3; gi++) {
            uint32_t goff = ch_gop_int_offs[gi];
            if (offset + size > goff && offset < goff + 2) {
                uint16_t nv = regs[goff] | ((uint16_t)regs[goff + 1] << 8);
                if (nv & BIT(0)) {
                    nv &= ~BIT(8);
                    regs[goff] = nv & 0xff;
                    regs[goff + 1] = nv >> 8;
                }
                ch_gop_update_irq(regs);
            }
        }
    }
    /* CA55 clock-frequency measurement unit in the MCU/ARM clockgen bank.
     * Linux clears bit0 then starts a measurement by setting it; hardware
     * sets bit1 when the frequency counter is valid. The exact CPU clock is
     * board/PLL dependent; use a 1 GHz reference count until the real PLL
     * straps are characterized. */
    if (offset <= CH_CLK_MEAS_CTRL && offset + size > CH_CLK_MEAS_CTRL) {
        uint16_t now = ch_fcie_reg(regs, CH_CLK_MEAS_CTRL);
        if (!(now & 1)) {
            now &= ~2;
            regs[CH_CLK_MEAS_COUNT] = 0;
            regs[CH_CLK_MEAS_COUNT + 1] = 0;
        } else if (!(old_clk_ctrl & 1)) {
            now |= 2;
            regs[CH_CLK_MEAS_COUNT] = 0x58; /* 5208 * 16000 / 83333 ~= 1000 */
            regs[CH_CLK_MEAS_COUNT + 1] = 0x14;
        }
        regs[CH_CLK_MEAS_CTRL] = now;
        regs[CH_CLK_MEAS_CTRL + 1] = now >> 8;
    }
    /* SDIO/FCIE1 reset handshake at RIU 0x241efc. The Linux SDIO probe
     * clears bit0 and waits for bits1-3 to become set, then sets bit0 and
     * waits for those busy bits to clear. The card slot itself is absent,
     * but the reset sequencer is part of the host controller and still has
     * to complete; otherwise the vendor driver deliberately spins forever. */
    if (offset <= 0x241efc && offset + size > 0x241efc) {
        uint16_t rst = ch_fcie_reg(regs, 0x241efc);
        if (rst & 1) {
            rst &= ~0x0e;
        } else {
            rst |= 0x0e;
        }
        regs[0x241efc] = rst;
        regs[0x241efc + 1] = rst >> 8;
    }
    /* USB UTMI calibration completion. The MStar EHCI glue starts the
     * analog calibration by writing CA_START (bit0) at UTMI register
     * 0x3c, waits about 1 ms, releases it, then spins until CA_END (bit1)
     * becomes set. The calibration sequencer is analog hardware outside
     * the generic RIU store; model it as completing during CA_START.
     * Offsets are RIU-aperture byte offsets for ports 0, 1, 2 and 3. */
    {
        static const uint32_t usb_ca_regs[] = {
            0x207578, 0x207478, 0x207278, 0x244178,
        };
        for (unsigned u = 0; u < ARRAY_SIZE(usb_ca_regs); u++) {
            uint32_t ca = usb_ca_regs[u];
            if (offset <= ca + 1 && offset + size > ca) {
                uint16_t v = ch_fcie_reg(regs, ca);
                if (v & BIT(0)) {
                    v |= BIT(1);
                    regs[ca] = v;
                    regs[ca + 1] = v >> 8;
                }
            }
        }
    }
    /* EHCI USBCMD.RESET is self-clearing once the host-controller reset
     * completes. The generic Linux core waits up to 250 ms for this bit;
     * leaving it set produced the former probe failure with -ETIMEDOUT. */
    {
        int ehci_port = ch_ehci_port_index(offset);
        if (ehci_port >= 0) {
            uint32_t uhc = ch_ehci_uhc_bases[ehci_port];
            hwaddr cmd = ch_ehci_phys(uhc, CH_EHCI_CAPLEN + CH_EHCI_USBCMD);
            if (ch_overlap(offset, size, cmd, 4)) {
                uint32_t v = ch_ehci_read32(regs, cmd);
                if (v & CH_EHCI_CMD_RESET) {
                    regs[cmd] &= ~CH_EHCI_CMD_RESET;
                }
            }
        }
    }
    /* SDIO MIE_EVENT is write-one-to-clear. HalSdio_Platform_ClearEvent()
     * writes the pending mask back and polls until those bits disappear; a
     * plain RW register would instead set them forever. */
    if (offset <= 0x241e00 && offset + size > 0x241e00) {
        uint16_t clr = (uint16_t)value;
        uint16_t now = old_sdio_event & ~clr;
        regs[0x241e00] = now;
        regs[0x241e00 + 1] = now >> 8;
    }
    /* GOP register-write acknowledgement. HAL_GOP_SetGOPACK() triggers a
     * register latch by setting bits 12-15 of GOP_BAK_SEL (or bit4 of
     * GOP_BAK_SEL_EX for GOP4); hardware clears the bit once the new
     * register bank has been latched. HAL_GOP_GetGOPACK() interprets a
     * still-set bit as "not acknowledged" and spins. The direct hardware
     * addresses are the doubled forms of GOP_REG_DIRECT_BASE+0xfe/f8. */
    if (offset <= 0x2405fc && offset + size > 0x2405fc) {
        uint16_t ack = ch_fcie_reg(regs, 0x2405fc) & ~0xf000;
        regs[0x2405fc] = ack;
        regs[0x2405fc + 1] = ack >> 8;
    }
    if (offset <= 0x2405f0 && offset + size > 0x2405f0) {
        uint16_t ack = ch_fcie_reg(regs, 0x2405f0) & ~0x0010;
        regs[0x2405f0] = ack;
        regs[0x2405f0 + 1] = ack >> 8;
    }
    /* XC 2DMenuLoad command-list engine. KHal_XC_MLoad_set_on_off() starts
     * a client by setting bit15 of its status/control register; hardware
     * fetches the DRAM command list, applies the register writes and then
     * clears bit15. Execute the list synchronously at the same boundary. */
    if (size == 2 && (ch_fcie_reg(regs, offset) & 0x8000)) {
        const ChXcMloadClient *client = ch_xc_mload_client(offset);
        if (client) {
            ch_xc_mload_execute(regs, client);
            uint16_t done = ch_fcie_reg(regs, offset) & ~0x8000;
            regs[offset] = done;
            regs[offset + 1] = done >> 8;
        }
    }
    /* Empty SDIO slot command completion. The M7322's Wi-Fi is a USB
     * RTL8761BU dongle and the internal SDIO host has no card. Hardware
     * still completes host-controller commands: with no card responding,
     * the command-end event bit appears and the response-timeout bit is
     * set in SD_STATUS. Without that status the driver mistakes zeroed
     * response bytes for a real card and repeats initialization for
     * hundreds of guest seconds. The job-start bit is self-clearing. */
    if (offset <= 0x241e30 && offset + size > 0x241e30) {
        uint16_t ctrl = ch_fcie_reg(regs, 0x241e30);
        if (!(old_sdio_ctrl & 0x40) && (ctrl & 0x40)) {
            uint16_t status = ch_fcie_reg(regs, 0x241e34) | 0x08;
            uint16_t event = ch_fcie_reg(regs, 0x241e00) | 0x02;
            regs[0x241e34] = status;
            regs[0x241e34 + 1] = status >> 8;
            regs[0x241e00] = event;
            regs[0x241e00 + 1] = event >> 8;
            ctrl &= ~0x40;
            regs[0x241e30] = ctrl;
            regs[0x241e30 + 1] = ctrl >> 8;
            ch_sdio_update_irq(regs);
        }
    }
    /* M7322 DVFS analog-misc LPF handshake. MHalDvfsCpuClockAdjustment()
     * writes reg_lpf_enable at (0x110c00 + 0xa8) << 1 = 0x221950 and then
     * spins until reg_lpf_low2high_done bit0 appears at 0x221974. The PLL
     * sequencer is not simulated cycle-by-cycle; once enabled, report the
     * frequency transition as completed. */
    if (offset <= 0x221950 && offset + size > 0x221950) {
        uint16_t lpf = ch_fcie_reg(regs, 0x221950);
        uint16_t done = ch_fcie_reg(regs, 0x221974);
        if (lpf & 1) {
            done |= 1;
        } else {
            done &= ~1;
        }
        regs[0x221974] = done;
        regs[0x221974 + 1] = done >> 8;
    }
    /* Hardware I2C (MIIC) finite state machine. The kernel bit-waits for
     * the FSM to reach the WAIT state (12) after every byte and for the
     * interrupt-pending bit; without a bus model neither ever happens and
     * each transfer burns 1000 msleep rounds, stalling boot for minutes
     * (DVFS voltage-regulator writes to slave 0x80 are the hot path).
     * Model the success path synchronously: any START/WDATA/RDATA trigger
     * completes instantly with the byte acknowledged, STOP returns the
     * FSM to idle. Register byte offsets within a port window follow the
     * MStar doubled layout: CFG 0x00, CMD_START 0x04, CMD_STOP 0x05,
     * WDATA 0x08, WDATA_GET(ack) 0x09, RDATA 0x0c, RDATA_CFG 0x0d,
     * INT_CTL 0x10, CUR_STATE 0x14, INT_STATUS 0x15. */
    {
        static const hwaddr miic_base[] = {
            0x223000, 0x223200, 0x223400, 0x223600, 0x243800, 0x243a00,
        };
        for (i = 0; i < 6; i++) {
            hwaddr base = miic_base[i];
            hwaddr rel;
            if (offset < base || offset >= base + 0x60) {
                continue;
            }
            rel = offset - base;
            if (rel <= 0x04 && rel + size > 0x04) {
                /* CMD_START: slave address shift-out completes, byte acked */
                regs[base + 0x14] = 12;
                regs[base + 0x10] |= 1;
                regs[base + 0x15] |= 0x08; /* TXDONE */
            }
            if (rel <= 0x08 && rel + size > 0x08) {
                /* WDATA: byte transmitted and acknowledged */
                regs[base + 0x14] = 12;
                regs[base + 0x10] |= 1;
                regs[base + 0x15] |= 0x08;
                regs[base + 0x09] = 0; /* ack bit: 0 = slave acked */
            }
            if (rel <= 0x0d && rel + size > 0x0d) {
                /* RDATA_CFG trigger: read completes with idle-bus data */
                regs[base + 0x0c] = 0xff;
                regs[base + 0x14] = 12;
                regs[base + 0x10] |= 1;
                regs[base + 0x15] |= 0x04; /* RXDONE */
            }
            if (rel <= 0x05 && rel + size > 0x05) {
                /* CMD_STOP: back to idle */
                regs[base + 0x14] = 0;
                regs[base + 0x10] |= 1;
                regs[base + 0x15] |= 0x02; /* STOPDET */
            }
            if (rel <= 0x10 && rel + size > 0x10 && (value & 1)) {
                /* INT_CTL: write-one-to-clear the pending flag */
                regs[base + 0x10] &= ~1;
            }
            if (rel <= 0x00 && rel + size > 0x00 && (value & 1)) {
                /* CFG reset bit: FSM back to idle, no interrupt */
                regs[base + 0x14] = 0;
                regs[base + 0x10] &= ~1;
            }
        }
    }
    ch_jpeg_write(opaque, offset, value, size);
    ch_ge_write(opaque, offset, value, size);
    if (offset < CH_RSA_STAT + 2 && offset + size > CH_RSA_STAT) {
        regs[CH_RSA_STAT] = regs[CH_RSA_STAT + 1] = 0;
    }
    if (offset <= CH_RSA_CTRL && offset + size > CH_RSA_CTRL &&
        (old_rsa_ctrl & 1) && !(ch_fcie_reg(regs, CH_RSA_CTRL) & 1)) {
        ch_rsa_reset(regs);
    }
    if (offset <= CH_RSA_IND_START && offset + size > CH_RSA_IND_START &&
        (ch_fcie_reg(regs, CH_RSA_IND_START) & 1)) {
        if (ch_fcie_reg(regs, CH_RSA_IND_CTRL) & 0x0002) {
            ch_rsa_ind_ptr = ch_fcie_reg(regs, CH_RSA_IND_ADDR);
            ch_rsa_ind_armed = true;
            ch_rsa_ind_d0_v = false;
            qemu_log_mask(LOG_UNIMP, "ch-rsa: ind32 arm addr=0x%x\n",
                          ch_rsa_ind_ptr);
        } else {
            uint32_t idx = ch_fcie_reg(regs, CH_RSA_IND_ADDR);
            uint32_t w = idx < 256 ? ch_rsa_ram[idx] : 0;
            regs[CH_RSA_FOUT_LO] = w;
            regs[CH_RSA_FOUT_LO + 1] = w >> 8;
            regs[CH_RSA_FOUT_HI] = w >> 16;
            regs[CH_RSA_FOUT_HI + 1] = w >> 24;
        }
    }
    if (offset <= CH_RSA_IND_D0 && offset + size > CH_RSA_IND_D0) {
        ch_rsa_ind_d0 = (uint16_t)value;
        ch_rsa_ind_d0_v = true;
    }
    if (offset <= CH_RSA_IND_D1 && offset + size > CH_RSA_IND_D1 &&
        ch_rsa_ind_armed && ch_rsa_ind_d0_v) {
        uint16_t d1 = (uint16_t)value;
        uint32_t v = ((uint32_t)(ch_rsa_ind_d0 & 0xff) << 24) |
                     ((uint32_t)(ch_rsa_ind_d0 >> 8) << 16) |
                     ((uint32_t)(d1 & 0xff) << 8) | (uint32_t)(d1 >> 8);
        if (ch_rsa_ind_ptr < 256) {
            ch_rsa_ram[ch_rsa_ind_ptr] = v;
        }
        if (getenv("CH_RSA_DEBUG")) {
            CPUState *cs = first_cpu;
            ARMCPU *ac = ARM_CPU(cs);
            CPUARMState *env = &ac->env;
            qemu_log_mask(LOG_UNIMP,
                "ch-rsa: ind w%03x=%08x pc=%x lr=%x sp=%x r0=%x r1=%x r2=%x "
                "r3=%x r4=%x r5=%x r6=%x r7=%x r8=%x r9=%x r10=%x r11=%x r12=%x\n",
                ch_rsa_ind_ptr, v, env->regs[15], env->regs[14], env->regs[13],
                env->regs[0], env->regs[1], env->regs[2], env->regs[3],
                env->regs[4], env->regs[5], env->regs[6], env->regs[7],
                env->regs[8], env->regs[9], env->regs[10], env->regs[11],
                env->regs[12]);
        }
        ch_rsa_ind_ptr++;
        ch_rsa_ind_d0_v = false;
    }
    if (offset <= CH_RSA_INT_EXP && offset + size > CH_RSA_INT_EXP &&
        !(old_int_exp & 1) && (ch_fcie_reg(regs, CH_RSA_INT_EXP) & 1)) {
        ch_rsa_modexp(regs);
    }
    if (offset <= 0x247948 && offset + size > 0x247948) {
        ch_aes_filein = true;
    }
    if (offset < CH_SHA_STAT + 2 && offset + size > CH_SHA_STAT) {
        ch_sha_status(regs);
    }
    if (offset <= CH_SHA_CTRL && offset + size > CH_SHA_CTRL) {
        uint16_t now = ch_fcie_reg(regs, CH_SHA_CTRL);
        if ((old_sha_ctrl ^ now) & 0x0080 && !(now & 0x0080)) {
            ch_sha_reset_state(regs);
        }
        if (!(old_sha_ctrl & 0x0040) && (now & 0x0040)) {
            ch_sha_ready = false;
            ch_sha_status(regs);
        }
        if (!(old_sha_ctrl & 1) && (now & 1)) {
            ch_sha_direct(regs);
        }
    }
    if (offset < 0x2479fe && offset + size > 0x2479fc) {
        regs[0x2479fc] = old_aes_status;
        regs[0x2479fd] = old_aes_status >> 8;
    }
    if (offset <= 0x247940 && offset + size > 0x247940 &&
        (regs[0x247940] & 0x80)) {
        regs[0x2479fc] = 0;
        regs[0x2479fd] = 0;
    } else if (offset <= 0x247940 && offset + size > 0x247940 &&
               !(old_aes_ctrl & 1) && (regs[0x247940] & 1)) {
        ch_aes_observe(regs);
    }
    if (offset < 0x227bfe && offset + size > 0x227bfc) {
        regs[0x227bfc] = old_aes2_status;
        regs[0x227bfd] = old_aes2_status >> 8;
    }
    if (offset <= 0x227b40 && offset + size > 0x227b40 &&
        (regs[0x227b40] & 0x80)) {
        regs[0x227bfc] = 0;
        regs[0x227bfd] = 0;
    } else if (offset <= 0x227b40 && offset + size > 0x227b40 &&
               !(old_aes2_ctrl & 1) && (regs[0x227b40] & 1)) {
        ch_aes2_observe(regs);
    }
    /* Event bits are hardware-owned; guest writes only acknowledge them. */
    for (i = 0; i < size; i++) {
        hwaddr a = offset + i;
        if (a == CH_FCIE_SD_STATUS) {
            regs[a] = old_status & ~((value >> (8 * i)) & 0x3f);
        } else if (a == CH_FCIE_SD_STATUS + 1) {
            regs[a] = old_status_hi;
        }
        if (a == CH_FCIE_EVENT || a == CH_FCIE_EVENT + 1) {
            regs[a] = (old_event >> (8 * (a - CH_FCIE_EVENT))) &
                      ~(value >> (8 * i));
        }
    }
    if (offset < CH_FCIE_EVENT + 2 && offset + size > CH_FCIE_EVENT &&
        old_event != (regs[CH_FCIE_EVENT] |
                      ((uint16_t)regs[CH_FCIE_EVENT + 1] << 8))) {
        qemu_log_mask(LOG_UNIMP, "ch-fcie: events=0x%04x\n",
                      regs[CH_FCIE_EVENT] | (regs[CH_FCIE_EVENT + 1] << 8));
    }
    if (offset <= CH_FCIE_RST && offset + size > CH_FCIE_RST) {
        ch_fcie_reset_value(regs);
        if (!(regs[CH_FCIE_RST] & 1)) {
            regs[CH_FCIE_EVENT] = regs[CH_FCIE_EVENT + 1] = 0;
            regs[CH_FCIE_INT_EN] = regs[CH_FCIE_INT_EN + 1] = 0;
            regs[CH_FCIE_CTRL] = regs[CH_FCIE_CTRL + 1] = 0;
            regs[CH_FCIE_SD_STATUS] = 0;
        }
        qemu_log_mask(LOG_UNIMP, "ch-fcie: reset=0x%02x\n",
                      regs[CH_FCIE_RST]);
    }
    /* BIT_BUSY_DET_ON (FCIE_SD_CTRL bit8) arms the DAT0 busy detector.
     * The synthetic card never asserts busy, so hardware would report the
     * busy-end event as soon as detection completes even when no job is
     * started. This event is required by the Linux driver's WaitD0High. */
    if (offset <= CH_FCIE_CTRL + 1 && offset + size > CH_FCIE_CTRL &&
        (ch_fcie_reg(regs, CH_FCIE_CTRL) & 0x0100) &&
        (regs[CH_FCIE_RST] & 1)) {
        regs[CH_FCIE_EVENT] |= 0x10;
    }
    if (offset <= CH_FCIE_CTRL && offset + size > CH_FCIE_CTRL &&
        (regs[CH_FCIE_CTRL] & 0x40) && (regs[CH_FCIE_RST] & 1)) {
        ch_fcie_command(regs);
    }
    ch_fcie_update_irq(regs);
    ch_sdio_update_irq(regs);
    if (offset <= CH_MIU_FIRE && offset + size > CH_MIU_FIRE) {
        if (regs[CH_MIU_FIRE] & 1) {
            regs[CH_MIU_DONE + 1] |= 0x10;
        } else {
            regs[CH_MIU_DONE + 1] &= ~0x10;
        }
    }
    /* Local BDMA (SBoot _memcpy on M7332/M7621-class builds): the firmware
     * programs src/dst/len as u16 pairs then fires offset 0x201200 and
     * polls status 0x201204 for bit3. Without this the keybank memcpy
     * silently drops and _gTEEKeybank stays zero -> AUTH_ARMFW_FAIL.
     * Addresses are __BA2PA physical addresses: MIU0 PA p maps to the
     * CPU-visible bus address p + 0x20000000 (MIU1 PA 0x8xxxxxxx maps to
     * 0xAxxxxxxx the same way). */
    if (offset == CH_BDMA_FIRE && size == 1 && (value & 1)) {
        uint32_t src = ch_fcie_reg(regs, CH_BDMA_SRC_LO) |
                       ((uint32_t)ch_fcie_reg(regs, CH_BDMA_SRC_HI) << 16);
        uint32_t dst = ch_fcie_reg(regs, CH_BDMA_DST_LO) |
                       ((uint32_t)ch_fcie_reg(regs, CH_BDMA_DST_HI) << 16);
        uint32_t len = ch_fcie_reg(regs, CH_BDMA_LEN_LO) |
                       ((uint32_t)ch_fcie_reg(regs, CH_BDMA_LEN_HI) << 16);
        uint8_t *buf = g_malloc(len ? len : 1);
        if (len &&
            address_space_rw(&address_space_memory, src + 0x20000000ULL,
                             MEMTXATTRS_UNSPECIFIED, buf, len, false) == MEMTX_OK &&
            address_space_rw(&address_space_memory, dst + 0x20000000ULL,
                             MEMTXATTRS_UNSPECIFIED, buf, len, true) == MEMTX_OK) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-bdma: copy %u bytes 0x%x -> 0x%x\n",
                          len, src, dst);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "ch-bdma: copy failed src=0x%x dst=0x%x len=%u\n",
                          src, dst, len);
        }
        g_free(buf);
        regs[CH_BDMA_STAT] |= 0x08; /* done */
        regs[CH_BDMA_STAT] &= ~0x01; /* not busy */
    }
}

static uint64_t ch_m7322_riu_read(void *opaque, hwaddr offset, unsigned size)
{
    if (offset >= CH_FCIE_EVENT - 0x10 && offset <= CH_FCIE_RST + 4) {
        uint8_t *r8 = opaque;
        uint64_t v = 0;
        for (unsigned b = 0; b < size; b++) {
            v |= (uint64_t)r8[offset + b] << (8 * b);
        }
        ch_scan_trace("fcie", offset, v, false);
    }

    uint8_t *regs = opaque;
    uint64_t value;

    if (ch_ehci_mmio_read(offset, size, regs, &value)) {
        return value;
    }
    value = ch_riu_state_read(opaque, offset, size);

    value = ch_emac_read_adjust(regs, offset, size, value);

    /* EHCI capability and status registers in the MStar spread layout.
     * Report EHCI 1.0, a logical 0x10-byte capability area, one powered
     * root port and no companion controller. USBSTS.HALT tracks the
     * inverse of USBCMD.RUN; the EHCI core requires this both while
     * stopping the controller before reset and after run. */
    {
        int ehci_port = ch_ehci_port_index(offset);
        if (ehci_port >= 0) {
            uint32_t uhc = ch_ehci_uhc_bases[ehci_port];
            hwaddr cap_lo = ch_ehci_phys(uhc, 0);
            hwaddr cap_hi = cap_lo + 4;
            hwaddr hcs_lo = ch_ehci_phys(uhc, 4);
            hwaddr hcs_hi = hcs_lo + 4;
            hwaddr sts = ch_ehci_phys(uhc, CH_EHCI_CAPLEN + CH_EHCI_USBSTS);
            hwaddr cmd = ch_ehci_phys(uhc, CH_EHCI_CAPLEN + CH_EHCI_USBCMD);
            if (offset == cap_lo && size == 4) {
                value = (value & ~0xffffULL) | CH_EHCI_CAPLEN;
            } else if (offset == cap_hi && size == 4) {
                value = (value & ~0xffffULL) | 0x0100;
            } else if (offset == hcs_lo && size == 4) {
                value = (value & ~0xffffULL) | BIT(4) | 1;
            } else if (offset == hcs_hi && size == 4) {
                value &= ~0xffffULL;
            } else if (offset == sts && size == 4) {
                uint32_t cv = ch_ehci_read32(regs, cmd);
                if (cv & CH_EHCI_CMD_RUN) {
                    value &= ~CH_EHCI_STS_HALT;
                } else {
                    value |= CH_EHCI_STS_HALT;
                }
                value &= ~0xffff0000ULL;
            } else if (offset == sts + 4 && size == 4) {
                value &= ~0xffffULL;
            }
        }
    }

    /* GE command-queue status: before the first emulated GE command the
     * status register reads zero, which fails MHal_GFLIP_IsTagIDBack's
     * ">= 16 free entries in both queues" test and wedges the whole
     * GFLIP ioctl path. The hardware reset state is idle/empty, so force
     * both queue fields to 16 whenever they read back zero. GE_STAT is
     * the u16 at byte CH_GE0_BASE(0x205000) + 0x1c in the RIU window. */
    if (offset <= 0x20501d && offset + size > 0x20501c) {
        uint16_t sv = 0;
        int i;
        for (i = 0; i < size && i < 8; i++) {
            sv |= ((value >> (8 * i)) & 0xff) << (8 * (i - (int)(0x20501c - offset) > 0 ? 0 : 0));
        }
        /* simpler: recompute the u16 field directly from regs */
        {
            uint16_t cur = regs[0x20501c] | ((uint16_t)regs[0x20501d] << 8);
            uint16_t fixed = cur;
            if ((cur & (0x1f << 3)) < (16U << 3)) {
                fixed = (fixed & ~(0x1f << 3)) | (16U << 3);
            }
            if ((cur & (0x1fU << 11)) < (16U << 11)) {
                fixed = (fixed & ~(0x1fU << 11)) | (16U << 11);
            }
            if (fixed != cur) {
                uint64_t mask = 0;
                int b;
                for (b = 0; b < size; b++) {
                    hwaddr a = offset + b;
                    if (a == 0x20501c) {
                        value = (value & ~(0xffULL << (8 * b))) |
                                ((uint64_t)(fixed & 0xff) << (8 * b));
                    } else if (a == 0x20501d) {
                        value = (value & ~(0xffULL << (8 * b))) |
                                ((uint64_t)(fixed >> 8) << (8 * b));
                    }
                }
                (void)mask;
            }
        }
        (void)sv;
    }
    if (offset >= 0x7a00 && offset < 0x7c00) {
        static uint64_t ir_reads;
        ir_reads++;
        if (ir_reads <= 40 || !(ir_reads & (ir_reads - 1))) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-ir: read offset=0x%" HWADDR_PRIx
                          " size=%u value=0x%" PRIx64 " n=%" PRIu64 "\n",
                          offset, size, value, ir_reads);
        }
    }
    /* IR fifo status: the driver probes individual byte lanes (status
     * lane 0x7b59 carries IR_RPT_FLAG in bit0 and IR_FIFO_EMPTY in bit1).
     * Generate the empty bit lane-wise so any access size observes it;
     * without this the fifo reads permanently non-empty and the driver
     * storms phantom keys through ClearFIFO. */
    if (offset <= 0x7b59 && offset + size > 0x7b59) {
        int lane = 0x7b59 - (int)offset;
        uint64_t mask = 0x02ULL << (8 * lane);
        if (ch_ir_fifo_count) {
            value &= ~mask;
        } else {
            value |= mask;
        }
    }

    if (ch_riu_heat_active()) {
        ch_riu_heat_count(ch_riu_read_heat, offset);
    }
    /* eFuse/secure command status at 0x1F0040A0: bit 0x2000 is a busy flag
     * the hardware clears when the command completes. Model instant
     * completion so firmware polling does not stall. */
    if (offset <= 0x40a1 && offset + size > 0x40a1) {
        int bit = 13 - 8 * (int)(offset - 0x40a0);
        if (bit >= 0 && bit < 64) {
            value &= ~(1ULL << bit);
        }
    }
    /* Command/status port at 0x1F202400 (STR mailbox candidate): firmware
     * writes small command words and polls bit 15 for completion. No agent
     * is attached yet, so report instant completion. */
    if (offset <= 0x202401 && offset + size > 0x202401) {
        int bit = 15 - 8 * (int)(offset - 0x202400);
        if (bit >= 0 && bit < 64) {
            value |= 1ULL << bit;
        }
    }
    if (ch_trace_regs() && offset >= 0x72b8 && offset < 0x72d8) {
        qemu_log_mask(LOG_UNIMP, "ch-str: read offset=0x%" HWADDR_PRIx
                      " size=%u raw=0x%llx\n", offset, size,
                      (unsigned long long)value);
    }
    /* GE command-queue status. The MStar driver uses the upper queue fields
     * as free-entry counters and waits before writing even the first command.
     * Model an idle queue: both CMDQ fields report 16 free entries, the
 * minimum MHal_GFLIP_IsTagIDBack accepts before treating the GE as idle
 * and the flip tag as returned. */
    if (offset == CH_GE0_BASE + 0x1c && size == 2) {
        value = (value & ~0xfff8ULL) | (16U << 11) | (16U << 3);
    }
    /* TGPIO0..3 are used by board bit-banged buses on this class of MStar
     * hardware. In the GPIO block each logical register packs OUT in bit0,
     * OEN in bit1 and IN in bit2. OEN=1 means input/high-impedance; with no
     * external device driving the line its pull-up makes IN read high. When
     * OEN=0 the pad is driven and IN loops back the programmed OUT level. */
    if (offset >= 0x20571a && offset <= 0x205720 &&
        !(offset & 1) && size == 2) {
        if (value & BIT(1)) {
            value |= BIT(2);
        } else {
            value = (value & ~BIT(2)) | ((value & BIT(0)) << 2);
        }
    }
    /* GPIO54/55 (PAD_I2S_IN_DIN1/PAD_I2S_IN_MCK) input mirror. The kernel
     * bit-bangs the DVFS regulator I2C bus on these two pins, driving low
     * with OEN=0 and releasing to the pull-up with OEN=1. Unlike the TGPIO
     * packed layout these pins split OUT (0x22068c), OEN (0x220690) and IN
     * (0x220694) into separate registers, bit0=GPIO55 bit1=GPIO54. Without
     * the pull-up/loopback model IN reads a stuck low level and the bitbang
     * driver waits for clock-stretching that never ends — this was the
     * multi-minute boot stall after mstar_ir_balance_file_clean. */
    {
        uint8_t gout = regs[0x22068c];
        uint8_t goen = regs[0x220690];
        uint8_t gin = 0;
        int b;
        for (b = 0; b < 2; b++) {
            if (goen & (1 << b)) {
                gin |= 1 << b;      /* released: pull-up reads high */
            } else if (gout & (1 << b)) {
                gin |= 1 << b;      /* driven: loop back OUT */
            }
        }
        if (offset <= 0x220694 && offset + size > 0x220694) {
            unsigned shift = (unsigned)(0x220694 - offset) * 8;
            if (getenv("CH_GPIO_FORCE_HIGH")) {
                gin |= 0x3;
            }
            value = (value & ~(0x3ULL << shift)) |
                    ((uint64_t)(gin & 0x3) << shift);
        }
        if (getenv("CH_GPIO_DEBUG") &&
            offset <= 0x220694 && offset + size > 0x220694) {
            static int64_t last_log;
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_HOST);
            if (now - last_log > 200 * 1000 * 1000) {
                CPUState *cs = first_cpu;
                ARMCPU *ac = ARM_CPU(cs);
                CPUARMState *env = &ac->env;
                qemu_log_mask(LOG_UNIMP,
                    "ch-gpio: in-read off=0x%x gin=%x out=%x oen=%x pc=%x lr=%x\n",
                    (unsigned)offset, gin, gout, goen,
                    env->regs[15], env->regs[14]);
                last_log = now;
            }
        }
    }
    /* Boot-mode strap at 0x1F001CE0: the TEE loader's is_str helper reads a
     * u16 here and reports STR-present when (val & 0xF000) != 0xF000. With
     * our zeroed regs that made _gIsStr=1, and since the armfw/optee headers
     * carry warmboot_mode=2 (strmode!=0, authmode!=AESCBC_MAC) the loader
     * took the STR early-return and never loaded the bodies. Report the
     * cold-boot pattern so the normal load path runs. */
    if (offset == 0x1ce0 && size == 2) {
        value |= 0xf000;
    }
    /* Chip identity at 0x1F003C00: utopia SYS_Init reads the DeviceId u16
     * here and the IP authentication compares it against the customer key.
     * The U43H7L key expects 0x00e8 for the M7322; with zeroed registers
     * the check failed and msrv aborted on every boot. */
    if (offset == 0x3c00 && size == 2) {
        value = (value & ~0xffffULL) | 0x00e8;
    }
    /* eFuse controller readback (PM bank regs 0x2052/0x205c): the driver
     * writes the bank-select command to 0x2052 with bit13 as busy flag,
     * polls it until clear, then reads the bank data at 0x205c/0x205e.
     * Report instant completion, and force the bank-2 dolby control bit
     * (bit13 of the readback) so the IP authentication takes the same
     * key-derivation branch as the real chip. */
    if (offset == 0x40a4 && size == 2) {
        value &= ~0x2000ULL;
    }
    if (offset == 0x40b8 && size == 2) {
        value = (value | 0x2000) & ~0x4000ULL;
    }
    /* TSP0 DMA done flag at 0x1F202BE8 (TSP_CTRL, NON_PM reg 0x15F4):
     * OP-TEE programs TSP_DMA_RADDR/RNUM then writes a start command and
     * polls TSP_CTRL waiting for bit3 (0x8) - the hardware "transfer
     * complete" flag. Model instant completion so the poll exits; the
     * fetched payload feeds the secure engine and is not consumed by the
     * normal world. */
    if (offset <= 0x202be9 && offset + size > 0x202be8) {
        int bit = 3 - 8 * (int)(offset - 0x202be8);
        if (bit >= 0 && bit < 64) {
            value |= 1ULL << bit;
        }
    }
    /* SECISR_ACKCODE2 read reports no pending acknowledge (the guest's
     * write is consumed by the engine), and the secure command status at
     * 0x1F202C04 echoes the issued code once the operation completes. */
    if (offset == 0x202b04 && size == 2) {
        return 0;
    }
    if (offset == 0x202c04 && size == 2) {
        return ch_sec_cmd_code;
    }
    /* STR flag at 0x1F0072C8 (ns_uboot_is_str reads a u16 there and checks
     * the high byte for 0x55/0x66). Our machine only ever cold-boots:
     * report no suspend-resume request or the loader takes the STR path
     * and skips loading the armfw/optee bodies entirely. */
    for (unsigned i = 0; i < size; i++) {
        if (offset + i == 0x72c9) {
            value &= ~(0xffULL << (8 * i));
        }
    }
    /* Measurement-result overrides: the HDMI sync measurement hardware
     * replaces the firmware-written window value with the measured count,
     * so reads of these registers return the injected measurement value
     * regardless of what the firmware wrote. */
    for (unsigned i = 0; i < size; i++) {
        uint16_t b;
        if (ch_vi_msr_override(offset + i, &b)) {
            value = (value & ~(0xffULL << (8 * i))) | ((uint64_t)b << (8 * i));
        }
        /* The clear strobe has no stored state for firmware RMWs. */
        if (offset + i == 0x1c08 || offset + i == 0x1c09) {
            value &= ~(0xffULL << (8 * i));
        }
        /* GetClockStableFlag returns 1 for a stable clock (bit 14 clear).
         * Live status takes precedence over writes and injected snapshots. */
        if (offset + i >= 0x1cfd && offset + i <= 0x1d21) {
            static const uint16_t status[] = { 0x1cfc, 0x1d08, 0x1d14, 0x1d20 };
            for (unsigned p = 0; p < ARRAY_SIZE(status); p++) {
                if (offset + i == status[p] + 1u) {
                    uint64_t mask = 0x40ULL << (8 * i);
                    value = (ch_hdmi_plugged_mask & (1u << (p + 1)))
                            ? value & ~mask : value | mask;
                }
            }
        }
    }
    return value;
}

const MemoryRegionOps ch_m7322_riu_ops = {
    .read = ch_m7322_riu_read,
    .write = ch_m7322_riu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};
void ch_m7322_reset(void *opaque)
{
    uint8_t *regs = opaque;
    ch_scan_until = 0;
    ch_av_plugged = ch_inputs[0].initial;
    ch_hdmi_plugged_mask = 0;
    for (unsigned i = 1; i < ARRAY_SIZE(ch_inputs); i++) {
        if (ch_inputs[i].initial) {
            ch_hdmi_plugged_mask |= ch_inputs[i].bit;
        }
    }
    ch_hdmi_clkvalid_mask = ch_hdmi_plugged_mask;
    if (ch_fcie_irq) {
        qemu_set_irq(ch_fcie_irq, 0);
    }
    ch_mstar_reset(opaque);
    ch_emac_reset();
    ch_display_reset();
    ch_jpeg_reset();
    ch_ge_reset();
    regs[CH_FCIE_RST] = 1;
    /* The synthetic eMMC never holds DAT0 busy. BIT_SD_CARD_D0_ST is bit8
     * of FCIE_SD_STATUS (the low bit of the high byte); without it the
     * Linux driver's post-CMD6 WaitD0High loop never completes. */
    regs[CH_FCIE_SD_STATUS + 1] |= 1;
    ch_fcie_reset_state();
    ch_sha_reset_state(regs);
    ch_rsa_reset(regs);
    /* Emulate BootROM key provisioning: the mask ROM deposits the RSA
     * boot public key in SRAM and publishes the E/N offsets through
     * POR_STATUS (RIU byte offsets 0x200A28/0x200A2C). The key bytes
     * themselves are served by a read-only overlay at 0x1FC0F000 (see
     * ch_boot_window_init) so image reloads cannot clobber them. */
    if (ch_sram_ptr && ch_sram_size > 0x10200 && ch_rsa_keybuf) {
        regs[0x200a28] = 0x00; regs[0x200a29] = 0xf1; /* E */
        regs[0x200a2c] = 0x00; regs[0x200a2d] = 0xf0; /* N */
    }
    /* Clockgen reset straps: the M7322 application cluster is a CA55, so
     * the vendor kernel takes the CA55 frequency-measurement path. */
    regs[CH_CLK_TYPE_CA55] = 1;
    regs[CH_CLK_MEAS_COUNT] = 0x58;
    regs[CH_CLK_MEAS_COUNT + 1] = 0x14;

    /* PM SAR ADC channels on this chip (RIU halfwords at 0x2900,
     * then one channel every four bytes through 0x291c). An unpressed
     * keypad input floats near full scale. U-Boot reads bits [9:2],
     * so model idle inputs as 0x3fc rather than zero; zero falsely
     * decodes as KEYPAD_FORCEUGRADE_KEY and wedges the USB upgrade
     * "Ticking:" wait forever. */
    for (unsigned i = 0; i < 8; i++) {
        regs[0x2900 + 4 * i] = 0xfc;
        regs[0x2901 + 4 * i] = 0x03;
    }
}
/* SDK confirms SRAM base; capacity is an experimental configuration. */

/* RSA boot public key overlay: N limbs at +0x000, exponent at +0x100.
 * Read-only so guest image reloads cannot overwrite the provisioned key. */
static uint64_t ch_rsa_key_read(void *opaque, hwaddr offset, unsigned size)
{
    uint64_t v = 0;
    unsigned i;
    for (i = 0; i < size && offset + i < 0x200; i++) {
        v |= (uint64_t)ch_rsa_keybuf[offset + i] << (8 * i);
    }
    return v;
}

static void ch_rsa_key_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    /* Key material is read-only for the guest. */
}

static const MemoryRegionOps ch_rsa_key_ops = {
    .read = ch_rsa_key_read,
    .write = ch_rsa_key_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ch_boot_window_init(MachineState *ms)
{
    const char *path = g_getenv("CH_BOOT_WINDOW_IMAGE");
    const char *size_arg = g_getenv("CH_SRAM_SIZE");
    uint64_t size = ch_sram_size;
    struct stat st;
    MemoryRegion *mr;
    if (size_arg && *size_arg) {
        char *end;
        size = g_ascii_strtoull(size_arg, &end, 0);
        if (*end || size < 0x3000 || size > 4 * 1024 * 1024 || size % 4096) {
            error_report("ch-emulator: invalid SRAM size");
            exit(EXIT_FAILURE);
        }
    }
    ch_sram_size = size;
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_ram_nomigrate(mr, OBJECT(ms), "ch-sram", size, &error_fatal);
    ch_sram_ptr = memory_region_get_ram_ptr(mr);
    if (path && *path) {
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
            st.st_size < 4 || (uint64_t)st.st_size > size || st.st_size % 4 ||
            pread(fd, memory_region_get_ram_ptr(mr), st.st_size, 0) != st.st_size) {
            error_report("ch-emulator: invalid SRAM snapshot");
            exit(EXIT_FAILURE);
        }
        close(fd);
    }
    memory_region_add_subregion(get_system_memory(), 0x1fc00000ULL, mr);
    qemu_log_mask(LOG_GUEST_ERROR, "ch-sram: mapped %" PRIu64
                  " bytes read/write at 0x1fc00000 (experimental size)\n", size);

    /* RSA boot public key overlay at 0x1FC0F000: modulus limbs at
     * +0x000, exponent at +0x100 (POR_STATUS publishes N->0xF000,
     * E->0xF100). The mask ROM really deposits the key near
     * 0x1FC0F1B4; CH_RSA_KEY_FILE points to a dump of that SRAM page
     * (firmware/sram-rsa-key.bin), from which we lift the modulus
     * limbs (file +0x1B4, 256B) and exponent (file +0x2B4, 4B).
     * Without the dump we derive the identical bytes from
     * boot0[0:256] = RSAboot_pub.bin: the guest reads the modulus as
     * raw u32 words and reverses their order (getHash0PublicKeyN/E),
     * so the served image is boot0 with the 64 modulus words reversed,
     * yielding publicKeyN == boot0[0..255] and e == 0x10001. */
    if (size > 0x10200) {
        int have_key = 0;
        const char *kpath = g_getenv("CH_RSA_KEY_FILE");
        if (kpath && *kpath) {
            int kfd = open(kpath, O_RDONLY | O_NONBLOCK);
            if (kfd >= 0) {
                uint8_t blob[0x400];
                ssize_t kn = pread(kfd, blob, sizeof(blob), 0);
                close(kfd);
                if (kn >= 0x2b8) {
                    ch_rsa_keybuf = g_malloc0(0x200);
                    memcpy(ch_rsa_keybuf, blob + 0x1b4, 256);
                    memcpy(ch_rsa_keybuf + 0x100, blob + 0x2b4, 4);
                    have_key = 1;
                }
            }
        }
        if (!have_key && ch_emmc_boot_fd_get(0) >= 0) {
            uint8_t pub[256];
            if (pread(ch_emmc_boot_fd_get(0), pub, sizeof(pub), 0) ==
                (ssize_t)sizeof(pub)) {
                unsigned i;
                ch_rsa_keybuf = g_malloc0(0x200);
                for (i = 0; i < 64; i++) {
                    memcpy(ch_rsa_keybuf + 4 * i, pub + 4 * (63 - i), 4);
                }
                ch_rsa_keybuf[0x100] = 0x00;
                ch_rsa_keybuf[0x101] = 0x01;
                ch_rsa_keybuf[0x102] = 0x00;
                ch_rsa_keybuf[0x103] = 0x01;
                have_key = 1;
            }
        }
        if (have_key) {
            MemoryRegion *kr = g_new0(MemoryRegion, 1);
            memory_region_init_io(kr, OBJECT(ms), &ch_rsa_key_ops, NULL,
                                  "ch-rsa-key", 0x200);
            memory_region_add_subregion_overlap(get_system_memory(),
                                                0x1fc0f000ULL, kr, 1);
            qemu_log_mask(LOG_UNIMP, "ch-rsa: boot pubkey overlay"
                          " at 0x1fc0f000\n");
        }
    }
}

/* Debug: pass-through watch on the SBoot .bss keybank area
 * (0x20103000..0x20106000 covers u8TmpBuf tail and both keybanks).
 * Enabled with CH_BSS_WATCH=1; logs every write with the guest PC. */
static uint8_t *ch_bss_host;

static uint64_t ch_bss_watch_read(void *opaque, hwaddr offset, unsigned size)
{
    uint64_t v = 0;
    memcpy(&v, ch_bss_host + offset, size);
    return v;
}

static void ch_bss_watch_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    CPUState *cs = first_cpu;
    ARMCPU *ac = ARM_CPU(cs);
    CPUARMState *env = &ac->env;
    qemu_log_mask(LOG_UNIMP,
        "ch-bss: write %03x=%0*llx sz=%u pc=%x lr=%x r0=%x r1=%x r2=%x r3=%x\n",
        (unsigned)offset, size * 2, (unsigned long long)value, size,
        env->regs[15], env->regs[14],
        env->regs[0], env->regs[1], env->regs[2], env->regs[3]);
    memcpy(ch_bss_host + offset, &value, size);
}

static const MemoryRegionOps ch_bss_watch_ops = {
    .read = ch_bss_watch_read,
    .write = ch_bss_watch_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* The mask ROM provides the initial stack before jumping to SBoot; model it
 * as the top of the SRAM window. SBoot later moves SP to DRAM itself. */
static ARMCPU *ch_m7322_boot_cpu;

static void ch_m7322_machine_reset(MachineState *ms, ResetType type)
{
    qemu_devices_reset(type);
    if (ch_m7322_boot_cpu) {
        ch_m7322_boot_cpu->env.regs[13] = 0x1fc00000ULL + ch_sram_size;
    }
}

/* SDK MIU0 bus base; size is a bring-up choice, not measured silicon. */
static void ch_m7322_start(MachineState *ms)
{
    /* Request the AArch32 reset state here (instance init), not in the
     * class init above: class init runs at type registration for every
     * machine and would leak this flag into unrelated machines such as
     * `virt`. Must be set before the CPUs are realized below. */
    /* CH_AARCH64_RESET=1 keeps the AArch64 reset state so synthetic
     * bare-metal probes (tests/arch_probe.S) can run on this machine;
     * the stock firmware path always needs the AArch32 reset. */
    arm_cpu_force_aarch32_reset = !getenv("CH_AARCH64_RESET");
    ch_emmc_open();
    ch_boot_window_init(ms);
    /* USB DMA uses MStar MIU bus addresses (CPU physical minus the MIU0
     * base). Prepare a private zero-based RAM view before ms->ram is
     * mapped into the CPU address space; creating the alias afterwards
     * would inherit the CPU mapping offset and lose the translation. */
    MemoryRegion *ehci_dma_root = g_new0(MemoryRegion, 1);
    MemoryRegion *ehci_dma_miu0 = g_new0(MemoryRegion, 1);
    AddressSpace *ehci_dma_as = g_new0(AddressSpace, 1);
    memory_region_init(ehci_dma_root, OBJECT(ms), "ch-ehci-dma-root",
                       ms->ram_size);
    /* Keep the alias one byte shorter than the backing RAM. When an alias
     * covers its entire target, QEMU's FlatView sharing optimization uses
     * the target itself as the root and re-exposes the CPU physical base
     * (0x20000000) in this supposedly zero-based DMA space. The byte is
     * outside every useful DMA buffer and prevents that incorrect sharing. */
    memory_region_init_alias(ehci_dma_miu0, OBJECT(ms), "ch-ehci-dma-miu0",
                             ms->ram, 0, ms->ram_size - 1);
    memory_region_add_subregion(ehci_dma_root, 0, ehci_dma_miu0);
    address_space_init(ehci_dma_as, ehci_dma_root, "ch-ehci-dma");
    /* The M7322 boots as a cluster: CPU0 runs the secure monitor
     * (armfw/BL31 command loop) while the remaining cores carry the
     * normal-world boot and issue mailbox requests. Honour -smp. */
    unsigned ncpu = ms->smp.cpus;
    ARMCPU *cpus[8];
    if (ncpu > ARRAY_SIZE(cpus)) {
        ncpu = ARRAY_SIZE(cpus);
    }
    for (unsigned i = 0; i < ncpu; i++) {
        /* SBoot routes cores via MPIDR bits [9:8]: cpuN gets affinity
         * level 1 = N so secondaries take Boot_SecondaryCore and park in
         * wfi instead of racing the primary init. */
        cpus[i] = ch_cpu_ram_at(ms, 0x20000000ULL, (int64_t)i << 8);
        ch_m7322_cpus[i] = cpus[i];
        if (i == 0) {
            ch_m7322_boot_cpu = cpus[i];
        }
    }
    ch_m7322_ncpus = ncpu;
    ch_m7322_kick_timer = timer_new_ns(QEMU_CLOCK_HOST,
                                       ch_m7322_kick_cb, NULL);
    timer_mod(ch_m7322_kick_timer,
              qemu_clock_get_ns(QEMU_CLOCK_HOST) + 50 * 1000 * 1000);
    /* MIU1 at 0xA0000000 (MSTAR_MIU1_BUS_BASE): second DRAM bank used
     * by SBoot for keybank/scratch buffers. The TV has 2 GiB total
     * (DRAM Channel 0 = 2048MB) split across both MIU blocks; the
     * KERNEL_PROTECT DRAM_SIZE1=0x40000000 boot arg indicates a 1 GiB
     * bank per MIU, so MIU1 is provisioned at 1 GiB to match the
     * measured total. See docs/hardware-verified.md. */
    MemoryRegion *miu1 = g_new0(MemoryRegion, 1);
    memory_region_init_ram_nomigrate(miu1, OBJECT(ms), "ch-miu1",
                                     1024 * 1024 * 1024, &error_fatal);
    memory_region_add_subregion(get_system_memory(), 0xA0000000ULL, miu1);
    /* Park stub for secondary cores: `b .` (0xEAFFFFFE). They are
     * pointed here by the loader and released by the BL31 magic write. */
    uint32_t park_insn = 0xEAFFFFFE;
    memcpy(memory_region_get_ram_ptr(miu1) +
           (CH_M7322_PARK_ADDR - 0xA0000000ULL), &park_insn, 4);
    DeviceState *gic = qdev_new(TYPE_ARM_GIC);
    SysBusDevice *bus = SYS_BUS_DEVICE(gic);

    /* Stock DTB uses GICv2. The exact M7322 vendor interrupt header
     * bounds the platform at MSTAR_CHIP_INT_END=256; expose 256 total
     * interrupt IDs rather than a maximal 512-line GIC-400. Besides being
     * the closer hardware model, this avoids the vendor kernel legacy
     * irqdomain probing hundreds of non-existent high IRQs. */
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", ncpu);
    qdev_prop_set_uint32(gic, "num-irq", CH_GIC_NUM_IRQ);
    sysbus_realize_and_unref(bus, &error_fatal);
    sysbus_mmio_map(bus, 0, 0x16001000ULL);
    sysbus_mmio_map(bus, 1, 0x16002000ULL);
    ch_fcie_irq = qdev_get_gpio_in(gic, CH_FCIE_GIC_INPUT);
    ch_gop_irq = qdev_get_gpio_in(gic, 52 - GIC_INTERNAL);
    ch_scaler_irq = qdev_get_gpio_in(gic, 42 - GIC_INTERNAL);
    ch_ir_irq = qdev_get_gpio_in(gic, 130 - GIC_INTERNAL);
    ch_sdio_irq = qdev_get_gpio_in(gic, CH_SDIO_GIC_INPUT);
    ch_emac.irq = qdev_get_gpio_in(gic, 41 - GIC_INTERNAL);
    ch_emac_init();

    /* Instantiate QEMU's real EHCI cores without mapping their MMIO into
     * the system bus. The RIU bridge above translates the MStar spread
     * register layout and forwards accesses to these cores. USB interrupt
     * numbers are the vendor DTS Linux IRQ numbers for UHC0..UHC3. */
    {
        static const int usb_irqs[] = { 39, 65, 68, 94 };
        /* Linux programs EHCI DMA pointers in the MStar MIU bus-address
         * space. For MIU0 those addresses are the CPU physical address
         * minus the DRAM base (0x20000000): the queue head observed at
         * bus 0x37c41000 is really CPU RAM at 0x57c41000. */
        {
            for (unsigned i = 0; i < ARRAY_SIZE(ch_ehci_states); i++) {
                DeviceState *usb = qdev_new(TYPE_NPCM7XX_EHCI);
                sysbus_realize_and_unref(SYS_BUS_DEVICE(usb), &error_fatal);
                SYS_BUS_EHCI(usb)->ehci.as = ehci_dma_as;
                sysbus_connect_irq(SYS_BUS_DEVICE(usb), 0,
                                   qdev_get_gpio_in(gic,
                                                    usb_irqs[i] - GIC_INTERNAL));
                ch_ehci_states[i] = &SYS_BUS_EHCI(usb)->ehci;
            }
        }
        /* On the stock TV the internal MT7668 combo dongle is wired behind
         * the controller exposed to Linux as Mstar-ehci-2 (UHC index 1). */
        usb_create_simple(&ch_ehci_states[1]->bus, TYPE_USB_MT7668);
    }

    /* The M7322 kernel still probes a legacy ARM SCU-compatible block at
     * physical 0x16004000 through its static PERI mapping (virtual
     * 0xfd404000). Although the Cortex-A55 cluster does not use an A9 SCU
     * for coherency, the board exposes the small identification/control
     * register interface expected by the vendor SMP setup code. */
    DeviceState *scu = qdev_new(TYPE_A9_SCU);
    qdev_prop_set_uint32(scu, "num-cpu", ncpu);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(scu), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(scu), 0, 0x16004000ULL);

    /* MStar keeps Cortex-A9-compatible timer blocks in the legacy MPIC
     * aperture even though the application cores are Cortex-A55. The
     * vendor kernel uses the global timer at 0x16000200 as its
     * free-running clocksource and probes the private timer/watchdog
     * aperture at 0x16000600 through smp_twd. QEMU already models both
     * register interfaces; instantiate them independently rather than
     * using the monolithic Cortex-A9 private peripheral, whose fixed
     * layout conflicts with this chip's unusual GIC/SCU placement. */
    DeviceState *gtimer = qdev_new(TYPE_A9_GTIMER);
    qdev_prop_set_uint32(gtimer, "num-cpu", ncpu);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gtimer), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(gtimer), 0, 0x16000200ULL);

    DeviceState *mptimer = qdev_new(TYPE_ARM_MPTIMER);
    qdev_prop_set_uint32(mptimer, "num-cpu", ncpu);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(mptimer), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mptimer), 0, 0x16000600ULL);

    for (unsigned i = 0; i < ncpu; i++) {
        DeviceState *cpudev = DEVICE(cpus[i]);
        /* num-irq includes the 32 internal SGI/PPI lines. QEMU numbers the
         * GIC input pins after the SPI inputs, then per-core PPI blocks. */
        int ppibase = (CH_GIC_NUM_IRQ - GIC_INTERNAL) +
                            i * GIC_INTERNAL + 16;
        /* PPI numbers within the per-core block: hypervisor 26, virtual 27,
         * secure physical 29 and non-secure physical 30 architected timers. */
        const int timer_irq[] = {
            [GTIMER_PHYS] = 14,
            [GTIMER_VIRT] = 11,
            [GTIMER_HYP] = 10,
            [GTIMER_SEC] = 13,
        };

        for (unsigned irq = 0; irq < ARRAY_SIZE(timer_irq); irq++) {
            qdev_connect_gpio_out(cpudev, irq,
                                  qdev_get_gpio_in(gic,
                                                   ppibase + timer_irq[irq]));
        }
        /* Legacy A9-compatible timers use the architectural Cortex-A9 PPI
         * assignments: global timer 27 and private timer 29. They are
         * compatibility blocks, distinct from the Cortex-A55 architected
         * timers connected above. */
        sysbus_connect_irq(SYS_BUS_DEVICE(gtimer), i,
                           qdev_get_gpio_in(gic, ppibase + 11));
        sysbus_connect_irq(SYS_BUS_DEVICE(mptimer), i,
                           qdev_get_gpio_in(gic, ppibase + 13));
        sysbus_connect_irq(bus, i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(bus, i + ncpu,
                           qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
    }
    /* SDK TX/LSR spacing agrees with the original MBoot trace. */
    ch_miu0_size = ms->ram_size;
    ch_miu0_host = memory_region_get_ram_ptr(ms->ram);
    ch_miu0_host_size = ms->ram_size;
    ch_mstar_devices(ms, 3, qdev_get_gpio_in(gic, 32 - GIC_INTERNAL));
    ch_xiu_init(ms);
    ch_timer_init(ms);
    ch_input_init();
    ch_gpuhost_init();
    ch_display_init(ms);
    ch_mali_init(ms, qdev_get_gpio_in(gic, 85 - GIC_INTERNAL));
    if (getenv("CH_BSS_WATCH")) {
        ch_bss_host = memory_region_get_ram_ptr(ms->ram) + 0x103000;
        MemoryRegion *w = g_new0(MemoryRegion, 1);
        memory_region_init_io(w, OBJECT(ms), &ch_bss_watch_ops, NULL,
                              "ch-bss-watch", 0x3000);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            0x20103000ULL, w, 1);
        qemu_log_mask(LOG_UNIMP, "ch-bss: watch 0x20103000..0x20106000\n");
    }
}

static void ch_m7322_init(MachineClass *mc)
{
    ch_mstar_init(mc);
    /* The M7322 is a Cortex-A55 cluster: use a real AArch64 core so all
     * EL1/EL2/EL3 sysregs (context save/restore for PSCI cpu_on) exist.
     * sboot.bin is ARMv7 code, so force the AArch32 reset state that the
     * real bootrom also uses before switching to AArch64 EL3. The flag
     * itself is set in ch_m7322_start() (instance init), not here. */
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a55");
    mc->desc = "CHiQ M7322 MBoot bring-up (partial hardware)";
    mc->init = ch_m7322_start;
    mc->reset = ch_m7322_machine_reset;
    mc->default_ram_size = 128ULL * 1024 * 1024;
    mc->default_ram_id = "ch-emulator-m7322.ram";
    /* Cluster bring-up: CPU0 hosts armfw/BL31 while the other cores run
     * the normal-world boot. Default stays single-core; opt in with -smp. */
    mc->max_cpus = 8;
}

DEFINE_MACHINE("ch-emulator-m7322", ch_m7322_init)
