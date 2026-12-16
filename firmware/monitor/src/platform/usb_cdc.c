/* USB CDC-ACM for GD32F303Vx (F103-compatible USB device). Freestanding; interrupt-driven (USBD_LP, like
 * stock) with the polled entry kept as well.
 * References the classic bxUSB device peripheral: control regs @0x40005C00,
 * 512-byte packet memory (PMA) @0x40006000 accessed 16-bit with a 2:1 stride.
 *
 * A separate translation unit (not part of the main.c amalgamation). Interface: usb_cdc.h. The service
 * routine runs from the USB interrupt, the SysTick poll and the idle thread; every shared ring / endpoint
 * read-modify-write is inside usb_lock() (a PRIMASK save/restore), so it is safe from any context. The
 * console must never block on a host that is not reading: output to an absent or stalled host is dropped
 * and counted. USB is the console and the DFU recovery net, so a change here is a change to recovery. */
#include "usb_cdc.h"
/* Warning: do not #include "mon.h" here. mon.h also defines REG, RCU_CFG0, RCU_APB1EN and RCU_APB2EN,
 * which this file defines for itself (below) and usb_cdc_bringup() uses. Including it compiles silently
 * (the addresses are identical) and the radio then no longer enumerates. When adding a header to a file
 * that defines its own register macros, check what the header brings in for everything, not just the
 * symbol wanted. Checked by check_macro_collisions.py. */

#define REG(a)   (*(volatile uint32_t*)(a))
#define REG16(a) (*(volatile uint16_t*)(a))

/* ---- clock / peripheral enable ---- */
#define RCU_CFG0   REG(0x40021004u)
#define RCU_APB1EN REG(0x4002101Cu)          /* USBDEN = bit23 */
#define RCU_APB2EN REG(0x40021018u)

/* ---- USB device registers ---- */
#define USB_BASE 0x40005C00u
#define USB_EPR(n) REG16(USB_BASE + (n)*4u)  /* EP0R..EP7R */
#define USB_CNTR   REG16(USB_BASE + 0x40u)
#define USB_ISTR   REG16(USB_BASE + 0x44u)
#define USB_FNR    REG16(USB_BASE + 0x48u)
#define USB_DADDR  REG16(USB_BASE + 0x4Cu)
#define USB_BTABLE REG16(USB_BASE + 0x50u)

/* the supervised watchdog kick, reachable from this TU. wdt_kick() is a static inline inside the
 * amalgamation (io.inc.c) and usb_cdc.c is a separate translation unit, so it is exported as a function;
 * never use a raw IWDG_KR poke here. */
void mon_wdt_kick_extern(void);
/* Local clock constant: this TU deliberately does not include mon.h (see above). Kept in sync by
 * check_usb_spin.py, which compares it against mon.h's CPU_HCLK_HZ. */
#define CPU_HCLK_HZ_LOCAL 120000000u
#define CYCLES_PER_MS_LOCAL (CPU_HCLK_HZ_LOCAL / 1000u)
#define DWT_CYCCNT_LOCAL (*(volatile uint32_t*)0xE0001004u)
/* CNTR bits */
#define CNTR_FRES  0x0001
#define CNTR_PDWN  0x0002
/* CNTR interrupt-enable masks. They sit at the same bit positions as the ISTR status bits below
 * (CTRM 0x8000, RESETM 0x0400: do not confuse the two). */
#define CNTR_CTRM   0x8000  /* correct transfer            */
#define CNTR_WKUPM  0x1000  /* bus activity resumed        */
#define CNTR_SUSPM  0x0800  /* bus idle > 3 ms             */
#define CNTR_RESETM 0x0400  /* host bus reset              */
/* ISTR bits */
#define ISTR_CTR   0x8000
#define ISTR_RESET 0x0400
#define ISTR_SUSP  0x0800     /* bus idle >3 ms = cable removed (or host suspend) */
#define ISTR_WKUP  0x1000     /* bus activity resumed = present again */
#define ISTR_EPID  0x000F
#define ISTR_DIR   0x0010

/* EPnR bit fields */
#define EP_CTR_RX  0x8000u
#define EP_DTOG_RX 0x4000u
#define EP_STAT_RX 0x3000u
#define EP_SETUP   0x0800u
#define EP_TYPE    0x0600u
#define EP_KIND    0x0100u
#define EP_CTR_TX  0x0080u
#define EP_DTOG_TX 0x0040u
#define EP_STAT_TX 0x0030u
#define EP_EA      0x000Fu
#define EP_TYPE_BULK    0x0000u
#define EP_TYPE_CONTROL 0x0200u
#define EP_TYPE_INTR    0x0600u
#define STAT_DIS 0u
#define STAT_STALL 1u
#define STAT_NAK 2u
#define STAT_VALID 3u

/* Non-toggle "keep" mask: EA|TYPE|KIND (plain rw). CTR bits are rc_w0 -> write 1 to keep. */
#define EP_KEEP (EP_TYPE|EP_KIND|EP_EA)

static void set_stat_tx(int n, uint32_t s){
    uint16_t v = USB_EPR(n);
    uint16_t tog = (uint16_t)((v & EP_STAT_TX) ^ (s<<4));          /* toggle to reach s */
    USB_EPR(n) = (uint16_t)((v & EP_KEEP) | EP_CTR_RX | EP_CTR_TX | tog);
}
static void set_stat_rx(int n, uint32_t s){
    uint16_t v = USB_EPR(n);
    uint16_t tog = (uint16_t)((v & EP_STAT_RX) ^ (s<<12));
    USB_EPR(n) = (uint16_t)((v & EP_KEEP) | EP_CTR_RX | EP_CTR_TX | tog);
}
static void clear_ctr_rx(int n){
    uint16_t v = USB_EPR(n);
    USB_EPR(n) = (uint16_t)((v & EP_KEEP) | EP_CTR_TX);            /* CTR_RX=0 clear, CTR_TX=1 keep */
}
static void clear_ctr_tx(int n){
    uint16_t v = USB_EPR(n);
    USB_EPR(n) = (uint16_t)((v & EP_KEEP) | EP_CTR_RX);
}
static void ep_setup(int n, uint32_t type, uint32_t ea){
    USB_EPR(n) = (uint16_t)(type | ea | EP_CTR_RX | EP_CTR_TX);    /* write, clears toggles/ctr */
}

/* ---- PMA: 16-bit words at CPU addr 0x40006000 + boff*2 (boff = PMA byte offset, even) ---- */
#define PMA(boff) REG16(0x40006000u + (uint32_t)(boff)*2u)
/* Buffer-descriptor table layout (BTABLE at PMA offset 0): per EP = ADDR_TX,COUNT_TX,ADDR_RX,COUNT_RX */
#define BD_ADDR_TX(n) PMA((n)*8u + 0u)
#define BD_CNT_TX(n)  PMA((n)*8u + 2u)
#define BD_ADDR_RX(n) PMA((n)*8u + 4u)
#define BD_CNT_RX(n)  PMA((n)*8u + 6u)

/* PMA buffer addresses (bytes). BTABLE 0..0x3F. */
#define EP0_TX 0x40u
#define EP0_RX 0x80u
#define EP1_TX 0xC0u                          /* interrupt notif (unused payload) */
#define EP2_TX 0xD0u                          /* bulk IN  (device->host)          */
#define EP2_RX 0x110u                         /* bulk OUT (host->device)          */
#define EP_MPS 64u

static void pma_write(uint32_t boff, const uint8_t *src, uint32_t n){
    for (uint32_t i=0;i<n;i+=2){
        uint16_t w = src[i];
        if (i+1<n) w |= (uint16_t)src[i+1]<<8;
        PMA(boff+i) = w;
    }
}
static void pma_read(uint32_t boff, uint8_t *dst, uint32_t n){
    for (uint32_t i=0;i<n;i+=2){
        uint16_t w = PMA(boff+i);
        dst[i]=(uint8_t)w; if (i+1<n) dst[i+1]=(uint8_t)(w>>8);
    }
}
/* COUNT_RX field encodes allocated size: bit15 BL_SIZE, bits14:10 NUM_BLOCK. 64 bytes = BL_SIZE=1,NUM=1 -> 0x8400 */
#define RXCOUNT_64 0x8400u

/* ---- descriptors ---- */
static const uint8_t desc_device[] = {
    18,1, 0x00,0x02, 0x02,0x00,0x00, 64,
    0x83,0x04, 0x40,0x57, 0x00,0x02, 1,2,3, 1
};
static const uint8_t desc_config[] = {
    9,2, 67,0, 2,1,0, 0x80, 50,
    /* CDC comm interface */
    9,4, 0,0,1, 2,2,1, 0,
    5,0x24,0x00, 0x10,0x01,             /* header */
    5,0x24,0x01, 0x00,0x01,             /* call mgmt */
    4,0x24,0x02, 0x02,                  /* ACM */
    5,0x24,0x06, 0x00,0x01,             /* union: master 0, slave 1 */
    7,5, 0x81,0x03, 8,0, 0xFF,          /* EP1 IN interrupt (notif) */
    /* CDC data interface */
    9,4, 1,0,2, 0x0A,0x00,0x00, 0,
    7,5, 0x02,0x02, 64,0, 0,            /* EP2 OUT bulk */
    7,5, 0x82,0x02, 64,0, 0             /* EP2 IN  bulk */
};
static const uint8_t str0[]  = {4,3, 0x09,0x04};
/* iManufacturer "CICADA", the first half of the host's /dev/serial/by-id name. Warning: the length byte
 * is part of the string: a USB string descriptor is bLength,bDescriptorType then UTF-16LE, so 6 chars =
 * 2 + 6*2 = 14. Getting it wrong does not produce a wrong name, it produces a malformed GET_DESCRIPTOR
 * reply, i.e. a radio that does not enumerate (a bootloader recovery). Checked by check_usb_strings.py. */
static const uint8_t str1[]  = {14,3,'C',0,'I',0,'C',0,'A',0,'D',0,'A',0};
static const uint8_t str2[]  = {26,3,'D',0,'8',0,'6',0,'8',0,' ',0,'M',0,'o',0,'n',0,'i',0,'t',0,'o',0,'r',0};
/* iSerialNumber (string index 3). Built at usb_cdc_init() from the MCU 96-bit UID so each radio's
 * host /dev/serial/by-id is unique: usb-CICADA_D868_Monitor_<uidtag>-if00. 8 hex chars -> 2 + 8*2 = 18
 * descriptor bytes. Initialised to a valid 8-char fallback so a GET_DESCRIPTOR before build_serial()
 * is still well-formed. Warning: the UID mix here must match rid_uid_tag() in radio_id.inc.c so `id` and
 * the host agree. (A bad iSerial never breaks the CDC console, only the cosmetic serial string.) */
static uint8_t str3[18] = {18,3,'0',0,'0',0,'0',0,'0',0,'0',0,'0',0,'0',0,'1',0};
static void build_serial(void){
    uint32_t tag = REG(0x1FFFF7E4u) ^ REG(0x1FFFF7E8u) ^ REG(0x1FFFF7ECu);
    str3[0]=18; str3[1]=3;
    for(int i=0;i<8;i++){ uint32_t nib=(tag>>((7-i)*4))&0xFu;
        str3[2+i*2]=(uint8_t)(nib<10?'0'+nib:'a'+(nib-10)); str3[3+i*2]=0; }
}

/* ---- state ---- */
static uint8_t g_addr=0, g_configured=0, g_dtr=0;
static volatile uint8_t g_suspended=0;                 /* SUSP seen (cable removed / bus idle) since last activity */
/* The stall latch. A cable in a machine where nothing has the port open is configured
 * (usb_cdc_configured() is true) and still submits no IN transfers, so the ring fills and never drains.
 * A per-byte wait would then cost its full timeout for every byte, and the console thread (which prints
 * in bursts) would never get back to its idle loop: a livelock that looks like a frozen radio, recovering
 * the instant a host opens the port.
 * One latch fixes it: the first byte that times out records that the host is not collecting, and every
 * later byte is dropped immediately until an IN transfer actually completes, which clears it.
 * Self-healing, and it does not depend on DTR (host tools differ on whether they assert it, so a DTR test
 * would silence a legitimate reader). */
static volatile uint8_t  g_tx_stalled = 0;   /* host is not collecting IN transfers: drop, do not spin */
static volatile uint32_t g_tx_drops = 0;     /* output bytes discarded by usb_cdc_putc (link not
                                              * configured, or the stall latch set). A dropped "ACK p"
                                              * is indistinguishable from a lost one without this. */
static volatile uint32_t g_rx_drops = 0;     /* bytes discarded because the RX ring was full: data
                                              * loss, and the one thing that explains a
                                              * completed-but-CRC-bad transfer. */
static volatile uint32_t g_tx_stall_n = 0;   /* how many times that state was entered (see `usb`) */
static volatile uint32_t g_rst_cnt=0, g_setup_cnt=0, g_susp_cnt=0;   /* diagnostics (shown on LCD) */
/* USB insert/remove transition callback (registered by the app). Called from usb_cdc_poll() with
 * present=1 when the cable is inserted+enumerated, present=0 when it is removed (SUSP). Lets the app
 * do stock-style audio routing: mute the speaker while USB owns the shared jack, restore it on removal. */
static void (*g_present_cb)(int present) = 0;
static int g_present_last = -1;
void usb_cdc_on_present(void (*cb)(int present)){ g_present_cb=cb; }
void usb_cdc_status(uint32_t *rst,uint32_t *setup,uint32_t *istr,uint32_t *daddr){
    *rst=g_rst_cnt; *setup=g_setup_cnt; *istr=USB_ISTR; *daddr=USB_DADDR;
}
uint32_t usb_cdc_cntr(void){ return USB_CNTR; }   /* readback: 0x0000 alive, 0x0003 = not clocked */
int usb_cdc_configured(void){ return g_configured; }  /* host has SET_CONFIGURATION -> USB is the console */
/* Live presence: enumerated and not suspended. Goes 0 on cable removal (SUSP), unlike the sticky
 * g_configured. Use this for the "USB connected" status + the audio-routing decision. */
int usb_cdc_present(void){ return g_configured && !g_suspended; }
uint32_t usb_cdc_susp_cnt(void){ return g_susp_cnt; }  /* # of SUSP (cable-removed/bus-idle) events since boot */
uint32_t usb_cdc_tx_stalls(void){ return g_tx_stall_n; }  /* times the host stopped collecting IN transfers */
int      usb_cdc_tx_stalled(void){ return g_tx_stalled; } /* 1 = dropping output right now */
uint32_t usb_cdc_rx_drops(void){ return g_rx_drops; }    /* bytes lost to a full RX ring, since boot */
uint32_t usb_cdc_tx_drops(void){ return g_tx_drops; }    /* output bytes discarded by putc, since boot */
int      usb_cdc_suspended(void){ return g_suspended; } /* live SUSP flag (1 = currently idle/removed)         */
static const uint8_t *g_tx_ptr=0; static uint32_t g_tx_rem=0;   /* EP0 IN pending */
static uint8_t g_line_coding[7] = {0x00,0xC2,0x01,0x00,0,0,8};  /* 115200 8N1 */

/* ring buffers for the bulk data endpoint (REPL I/O) */
/* RX ring 2048 B, and drops are counted (R-C2). When the ring is full an incoming byte is discarded,
 * so a DFU stream can complete with every ACK and then fail its CRC; the counter (g_rx_drops) makes that
 * loss visible. 512 B against a host that paces 256 B chunks leaves almost no slack; TB is 2048 for the
 * same class of reason. Note: the size is a mitigation, not a proof: read `usb` before believing a
 * transfer. */
#define RB 2048
#define TB 2048   /* TX ring: big output bursts (help/status/decode dumps) fit before a slow host drains,
                   * which shrinks the overflow window */
static volatile uint8_t rx_buf[RB]; static volatile uint16_t rx_h=0, rx_t=0;
static uint16_t rx_clean=0;   /* #166: how many unread bytes from rx_t on are known to hold no stop key (usb_cdc_rx_take_stop) */
static uint8_t tx_buf[TB]; static uint16_t tx_h=0, tx_t=0;
static uint8_t bulk_in_busy=0;

/* Re-entrant critical section (save/restore PRIMASK). The RTOS runs t_idle (USB pump) and t_console
 * (puts_/getc) concurrently; without this they would corrupt the shared CDC rings (tx_h/tx_t/rx_h/rx_t),
 * bulk_in_busy, and the toggle-based EP registers. usb_cdc.c is a separate TU (it cannot take the
 * kernel's g_bus), so it serializes with a brief IRQ mask instead. Nesting-safe (getc->poll->...).
 * Harmless in single-thread mode. Note: only short RMW sections are wrapped; putc's spin-for-room loop
 * runs with IRQs on so the tick/watchdog cannot be starved while it waits. */
static inline uint32_t usb_lock(void){ uint32_t p; __asm__ volatile("mrs %0, primask\n\t cpsid i" : "=r"(p) :: "memory"); return p; }
static inline void usb_unlock(uint32_t p){ __asm__ volatile("msr primask, %0" :: "r"(p) : "memory"); }

static void ep0_send(const uint8_t *p, uint32_t n, uint32_t reqlen){
    if (n>reqlen) n=reqlen;
    g_tx_ptr=p; g_tx_rem=n;
    uint32_t k = n>EP_MPS?EP_MPS:n;
    pma_write(EP0_TX, p, k); BD_CNT_TX(0)=(uint16_t)k;
    g_tx_ptr+=k; g_tx_rem-=k;
    set_stat_tx(0, STAT_VALID);
}
static void ep0_send_zlp(void){ BD_CNT_TX(0)=0; set_stat_tx(0, STAT_VALID); }
static uint8_t g_lc_pending;     /* a SET_LINE_CODING data stage is due on EP0 OUT (its status ZLP follows it) */

static void handle_setup(void){
    g_setup_cnt++;
    uint8_t s[8]; pma_read(EP0_RX, s, 8);
    uint8_t bmReq=s[0], bReq=s[1]; uint16_t wVal=s[2]|(s[3]<<8), wLen=s[6]|(s[7]<<8);
    if ((bmReq&0x60)==0x00){                       /* standard */
        switch(bReq){
        case 0x05: g_addr=(uint8_t)wVal; ep0_send_zlp(); break;         /* SET_ADDRESS (apply after status) */
        case 0x06: {                                                    /* GET_DESCRIPTOR */
            uint8_t t=s[3];
            if (t==1) ep0_send(desc_device,sizeof desc_device,wLen);
            else if (t==2) ep0_send(desc_config,sizeof desc_config,wLen);
            else if (t==3){ const uint8_t*d=str0; uint8_t idx=s[2];
                if(idx==1)d=str1; else if(idx==2)d=str2; else if(idx==3)d=str3;
                ep0_send(d,d[0],wLen); }
            else set_stat_tx(0,STAT_STALL);
            break; }
        case 0x09: g_configured=(uint8_t)wVal;                          /* SET_CONFIGURATION */
            /* arm bulk OUT + interrupt/bulk IN */
            set_stat_rx(2, STAT_VALID); set_stat_tx(2, STAT_NAK); set_stat_tx(1, STAT_NAK);
            ep0_send_zlp(); break;
        case 0x00: { uint8_t st[2]={0,0}; ep0_send(st,2,wLen); break; } /* GET_STATUS */
        case 0x0A: ep0_send_zlp(); break;                              /* GET_INTERFACE-ish */
        default: ep0_send_zlp(); break;
        }
    } else if ((bmReq&0x60)==0x20){                /* class (CDC) */
        switch(bReq){
        case 0x20: /* SET_LINE_CODING: 7-byte data stage follows on OUT */ g_lc_pending = 1u; set_stat_rx(0,STAT_VALID); break;
        case 0x21: ep0_send(g_line_coding,7,wLen); break;              /* GET_LINE_CODING */
        case 0x22: g_dtr=(uint8_t)(wVal&1); ep0_send_zlp(); break;      /* SET_CONTROL_LINE_STATE (DTR/RTS) */
        case 0x23: ep0_send_zlp(); break;                              /* SEND_BREAK */
        default: ep0_send_zlp(); break;
        }
    } else ep0_send_zlp();
    set_stat_rx(0, STAT_VALID);
}

static void ep0_in_done(void){
    if (g_tx_rem){
        uint32_t k=g_tx_rem>EP_MPS?EP_MPS:g_tx_rem;
        pma_write(EP0_TX, g_tx_ptr, k); BD_CNT_TX(0)=(uint16_t)k;
        g_tx_ptr+=k; g_tx_rem-=k; set_stat_tx(0,STAT_VALID);
    } else if (g_addr){ USB_DADDR = (uint16_t)(0x80 | g_addr); g_addr=0; }  /* apply SET_ADDRESS */
}
static void ep0_out_done(void){
    /* control-OUT data stage (e.g. SET_LINE_CODING payload) — accept + ack */
    /* A control write ends with an IN zero-length status stage (USB 2.0 §8.5.3); without it the host's SET_LINE_CODING
     * (every port open / baud change) waits out its own timeout. Only after a data stage that was asked for (g_lc_pending):
     * the status OUT of a control read is a ZLP too, and must not be answered on IN. */
    uint16_t n=BD_CNT_RX(0)&0x3FF; if(n>7)n=7;
    if(g_lc_pending){ g_lc_pending = 0u; if(n) pma_read(EP0_RX, g_line_coding, n); ep0_send_zlp(); }
    set_stat_rx(0, STAT_VALID);
}

static void bulk_out_done(void){
    uint16_t n = BD_CNT_RX(2)&0x3FF;
    uint8_t tmp[EP_MPS]; if(n>EP_MPS)n=EP_MPS; pma_read(EP2_RX,tmp,n);
    for (uint16_t i=0;i<n;i++){ uint16_t nh=(uint16_t)((rx_h+1)%RB);
        if(nh!=rx_t){ rx_buf[rx_h]=tmp[i]; rx_h=nh; }
        else { if(g_rx_drops != 0xFFFFFFFFu) g_rx_drops++; }   /* ring full: count it, never silently */ }
    set_stat_rx(2, STAT_VALID);
}
static void bulk_in_kick(void){
    if (bulk_in_busy || !g_configured) return;
    if (tx_t==tx_h) return;
    uint8_t tmp[EP_MPS]; uint16_t n=0;
    while (tx_t!=tx_h && n<EP_MPS){ tmp[n++]=tx_buf[tx_t]; tx_t=(uint16_t)((tx_t+1)%TB); }
    pma_write(EP2_TX,tmp,n); BD_CNT_TX(2)=n; bulk_in_busy=1; set_stat_tx(2,STAT_VALID);
}
/* An IN transfer completed => a host is collecting => the ring can drain again. This is the only
 * clear of g_tx_stalled, deliberately: it is evidence, not a timeout. */
static volatile uint32_t g_in_done_n = 0;   /* IN transfers collected by the host (see usb_cdc_in_done_n) */
static void bulk_in_done(void){ g_in_done_n++; bulk_in_busy=0; g_tx_stalled=0; bulk_in_kick(); }
uint32_t usb_cdc_in_done_n(void){ return g_in_done_n; }
int      usb_cdc_in_busy(void){ return bulk_in_busy ? 1 : 0; }

/* Fire the insert/remove callback only on an actual change (debounced by g_present_last). */
static void usb_present_update(void){
    int p = g_configured && !g_suspended;
    if (p != g_present_last){ g_present_last = p; if (g_present_cb) g_present_cb(p); }
}

static void usb_cdc_poll_locked(void){
    uint16_t istr = USB_ISTR;
    /* ---- cable removed: bus idle >3 ms with the device enumerated = SUSP (a live host sends SOF every
     * 1 ms, so SUSP does not fire while plugged). Clear presence + restore audio via the callback. ---- */
    if (istr & ISTR_SUSP){
        USB_ISTR = (uint16_t)~ISTR_SUSP;
        g_susp_cnt++; g_suspended = 1;
        usb_present_update();
    }
    /* ---- activity resumed (re-inserted / host woke) ---- */
    if (istr & ISTR_WKUP){
        USB_ISTR = (uint16_t)~ISTR_WKUP;
        g_suspended = 0;
        usb_present_update();
    }
    if (istr & ISTR_RESET){
        USB_ISTR = (uint16_t)~ISTR_RESET;
        g_rst_cnt++; g_suspended = 0;
        USB_BTABLE=0; g_addr=0; g_configured=0; g_dtr=0; bulk_in_busy=0;
        BD_ADDR_TX(0)=EP0_TX; BD_ADDR_RX(0)=EP0_RX; BD_CNT_RX(0)=RXCOUNT_64;
        BD_ADDR_TX(1)=EP1_TX; BD_CNT_TX(1)=0;
        BD_ADDR_TX(2)=EP2_TX; BD_ADDR_RX(2)=EP2_RX; BD_CNT_RX(2)=RXCOUNT_64;
        ep_setup(0, EP_TYPE_CONTROL, 0); set_stat_rx(0,STAT_VALID); set_stat_tx(0,STAT_NAK);
        ep_setup(1, EP_TYPE_INTR, 1);   set_stat_tx(1,STAT_NAK); set_stat_rx(1,STAT_DIS);
        ep_setup(2, EP_TYPE_BULK, 2);   set_stat_rx(2,STAT_VALID); set_stat_tx(2,STAT_NAK);
        USB_DADDR = 0x80;                 /* enable function, address 0 */
        return;
    }
    while ((istr = USB_ISTR) & ISTR_CTR){
        int ep = istr & ISTR_EPID;
        uint16_t epr = USB_EPR(ep);
        if (ep==0){
            if (epr & EP_CTR_RX){
                if (epr & EP_SETUP){ clear_ctr_rx(0); handle_setup(); }
                else { clear_ctr_rx(0); ep0_out_done(); }
            }
            if (USB_EPR(0) & EP_CTR_TX){ clear_ctr_tx(0); ep0_in_done(); }
        } else if (ep==2){
            if (epr & EP_CTR_RX){ clear_ctr_rx(2); bulk_out_done(); }
            if (USB_EPR(2) & EP_CTR_TX){ clear_ctr_tx(2); bulk_in_done(); }
        } else {
            if (epr & EP_CTR_RX) clear_ctr_rx(ep);
            if (USB_EPR(ep) & EP_CTR_TX) clear_ctr_tx(ep);
        }
    }
    usb_present_update();   /* catch the SET_CONFIGURATION (plug) transition -> fire the callback */
    bulk_in_kick();
}
/* Public entry: the whole EP/ring service runs atomically vs the other thread's putc/getc (RTOS). */
void usb_cdc_poll(void){ uint32_t _p=usb_lock(); usb_cdc_poll_locked(); usb_unlock(_p); }
/* The USB interrupt: the same service routine, reached the way stock reaches it. On this family
 * every device event (CTR / RESET / SUSP / WKUP) raises the low-priority
 * vector; HP is for isochronous and double-buffered bulk, which this CDC does not use, so one
 * handler covers everything the polled path covered. Safe from ISR context for the same reason
 * the SysTick call is: usb_cdc_poll() runs entirely under usb_lock(), a PRIMASK save/restore. */
void USBD_LP_CAN0_RX0_IRQHandler(void){ usb_cdc_poll(); }

void usb_cdc_init(void){
    build_serial();                       /* per-radio USB iSerial from the MCU UID (unique host by-id) */
    /* Leave PA11/PA12 at reset default (floating) so the USB core owns them the standard way.
     * (No GPIO disconnect pulse: on a cold normal boot there's no prior USB session, and driving
     *  D+ as GPIO risks leaving the line in a state the transceiver cannot take over.) */
    /* USB clock = PLL/2.5 = 48 MHz (RCU_CFG0 USBDPSC[23:22]=0b10 for 120 MHz PLL) */
    RCU_CFG0 = (RCU_CFG0 & ~(3u<<22)) | (2u<<22);
    RCU_APB1EN |= (1u<<23);               /* USBDEN */
    /* exit power-down, release reset */
    USB_CNTR = CNTR_FRES;                 /* force reset, keep PDWN=0 */
    { /* a wait in time: datasheet tSTARTUP = 1 us. Enable the DWT first (idempotent, same writes as mon.h
       * dwt_on): a stopped CYCCNT would turn a deadline into a hang. */
      *(volatile uint32_t*)0xE000EDFCu |= (1u<<24); *(volatile uint32_t*)0xE0001000u |= 1u;
      uint32_t t0 = DWT_CYCCNT_LOCAL;
      while((uint32_t)(DWT_CYCCNT_LOCAL - t0) < 220u * (CYCLES_PER_MS_LOCAL / 1000u)){ } }
    /* Interrupt-driven, like stock: stock's vector table carries real USB handlers at IRQ20 (USBD_LP) and
     * IRQ42 (USBD_WKUP). Polling from SysTick alone is not enough: the SCT HPI byte strobes are
     * cpsid-atomic and a long op runs thousands of them back to back, which defers SysTick, so with the
     * cable out at boot the background RX service can starve the pump, the host's descriptor reads go
     * unanswered, and it resets the bus forever. An interrupt is delayed by one strobe, not until the
     * next tick.
     *
     * The SysTick polls stay as well, so USB keeps working even if the interrupt path were wrong (USB is
     * the console and the dfu recovery net).
     * Storm-safe: usb_cdc_poll_locked() clears every source enabled here (~ISTR_SUSP, ~ISTR_WKUP,
     * ~ISTR_RESET, and CTR is drained by a while-loop over the endpoints). An enabled-but-uncleared
     * source would be a dead radio. */
    USB_CNTR = CNTR_CTRM | CNTR_WKUPM | CNTR_SUSPM | CNTR_RESETM;
    REG(0xE000E400u + 20u) = 0x80u;       /* IRQ20 priority: mid; must not outrank the RTOS handlers */
    REG(0xE000E100u) = (1u << 20);        /* NVIC ISER0: enable USBD_LP_CAN0_RX0 */
    USB_ISTR = 0;
    USB_BTABLE = 0;
    USB_DADDR = 0x80;
    /* Enable the D+ pull-up (soft-connect) = drive PE2 high. The radio gates its USB pull-up with this
     * GPIO, which the bootloader and the stock app assert too. Do it last so the peripheral is ready
     * when the host sees D+ rise and resets. */
    RCU_APB2EN |= (1u<<6);                                              /* GPIOE clock (IOPEEN) */
    { uint32_t pm; __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");   /* GPIOE CRL is shared (PE5 PA enable, PE6 T/R): masked RMW (no mon.h in this TU) */
      REG(0x40011800u) = (REG(0x40011800u) & ~(0xFu<<8)) | (0x3u<<8);     /* PE2 -> output push-pull */
      __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory"); }
    REG(0x40011810u) = (1u<<2);                                         /* PE2 BSRR = HIGH -> connect */
}

int  usb_cdc_ready(void){ return g_configured && g_dtr; }
int  usb_cdc_rx_ready(void){ usb_cdc_poll(); return rx_h!=rx_t; }
int  usb_cdc_getc(void){
    usb_cdc_poll();
    uint32_t _p=usb_lock();                       /* atomic vs bulk_out_done (rx_h) + the idle-thread poll */
    if (rx_h==rx_t){ usb_unlock(_p); return -1; }
    uint8_t c=rx_buf[rx_t]; rx_t=(uint16_t)((rx_t+1)%RB);
    if (rx_clean) rx_clean--;                     /* #166: the byte read was one already found stop-free */
    usb_unlock(_p); return c;
}
/* #166: "is there a stop key in what the host has sent", for a loop that is NOT running a console command (a PTT over keyed
 * from the REPL's idle loop). Such a loop must not read the console a byte at a time: every non-stop byte it reads is a
 * byte of the next command, gone (a `hop clear` sent while a radio aired an over was never run, and `plan` arrived as
 * `lan`). Looking past the head instead keeps the queue for the REPL and still finds the teardown's bare ESC behind
 * whatever is queued ahead of it. A stop byte found is taken with everything ahead of it, which is what the old
 * byte-at-a-time read did on its way to the same stop byte; with none, nothing is taken. rx_clean counts the unread
 * bytes already found stop-free (a COUNT from rx_t, so it cannot alias however much input flows through; usb_cdc_getc,
 * the only other reader, counts it down), so a loop that asks every pass looks only at what arrived since (the scan
 * runs with interrupts masked). */
int usb_cdc_rx_take_stop(int (*is_stop)(int)){
    usb_cdc_poll();
    uint32_t _p=usb_lock();
    uint16_t len = (uint16_t)((rx_h + RB - rx_t) % RB);
    if (rx_clean > len) rx_clean = len;           /* cannot happen (only the readers shrink len); clamp, never overrun */
    for (uint16_t i = rx_clean; i < len; i++){
        uint16_t at = (uint16_t)((rx_t + i) % RB);
        int c = rx_buf[at];
        if (is_stop(c)){ rx_t = (uint16_t)((at + 1u) % RB); rx_clean = 0; usb_unlock(_p); return c; }
    }
    rx_clean = len;
    usb_unlock(_p); return -1;
}
void usb_cdc_putc(uint8_t c){
    uint16_t nh=(uint16_t)((tx_h+1)%TB);
    uint32_t spin=0;
    /* Wait for room, draining to the host. On a dead/stalled host, time out by dropping this one byte
     * (return): writing anyway would set tx_h==tx_t and silently discard the entire pending buffer.
     * The spin runs with IRQs on (usb_cdc_poll self-locks briefly); only the push is the RMW section.
     * No host -> drop immediately, do not spin: with no host attached nothing drains tx_buf, so a spin
     * per character (boot prints a lot) would make a radio booted without USB look hung. A standalone
     * radio has no console consumer, so there is nothing to wait for. The spin is kept for the
     * configured case, where a real host is draining and back-pressure is meaningful.
     * Both early returns count the dropped byte: `dfu recv` reports progress by printing "ACK p", and
     * without the counter "the ACK was never written" and "the ACK was written and lost on the wire"
     * are indistinguishable, and they have opposite fixes. */
    if (!usb_cdc_configured()){ if(g_tx_drops != 0xFFFFFFFFu) g_tx_drops++; return; }  /* cable out: no consumer */
    if (g_tx_stalled){ if(g_tx_drops != 0xFFFFFFFFu) g_tx_drops++; return; }           /* nobody collecting */
    /* The watchdog is fed via the supervised path, not a raw IWDG reload: wdt_kick() sets the flag and the
     * tick reloads; wdt_kick_now() is only for sections running with the tick paused or IRQs disabled. This
     * spin runs with interrupts on, so a raw reload here would let a livelock feed the watchdog.
     * The spin is bounded in time, not by an iteration count. The latch (g_tx_stalled) is cleared by
     * bulk_in_done() on any completed IN transfer, so a host that reads sporadically re-arms the wait for
     * the next byte; with heavy printing the foreground would never reach its idle loop, and the radio would
     * sit enumerated, watchdog fed, and silent. A count is a guess about speed; a deadline is not.
     * Bounded twice, deliberately:
     *   · a DWT deadline is the real bound. It cannot be wrong about how long it waits.
     *   · a much smaller iteration cap survives DWT not running (CYCCNT is 0 before it is enabled, so a
     *     deadline alone could spin forever that early).
     * The trade: less back-pressure means a genuinely slow host can lose a few console bytes sooner.
     * Those drops are counted (g_tx_drops) and visible in `usb`. Losing characters is far cheaper than
     * losing the radio.
     * nh is re-read under the lock: a second producer (another thread's putc, or usb_cdc_putc_nb) may
     * have pushed in between, and writing a stale head would overwrite its byte and rewind tx_h. */
    uint32_t t0 = DWT_CYCCNT_LOCAL;                    /* local: mon.h cannot be included here (above) */
    const uint32_t deadline = 20u * CYCLES_PER_MS_LOCAL;  /* 20 ms of back-pressure */
    for (;;) {
        while (nh==tx_t){
            mon_wdt_kick_extern(); usb_cdc_poll();
            if(++spin > 20000u){ g_tx_stalled=1; g_tx_stall_n++; return; }               /* DWT-independent backstop */
            if((uint32_t)(DWT_CYCCNT_LOCAL - t0) > deadline){ g_tx_stalled=1; g_tx_stall_n++; return; }
            nh=(uint16_t)((tx_h+1)%TB);
        }
        uint32_t _p=usb_lock();                   /* atomic push vs bulk_in_kick in the idle-thread poll */
        nh=(uint16_t)((tx_h+1)%TB);
        if (nh!=tx_t){ tx_buf[tx_h]=c; tx_h=nh; bulk_in_kick(); usb_unlock(_p); return; }
        usb_unlock(_p);                           /* another producer filled it meanwhile: wait again */
    }
}
/* Bytes free in the TX ring — lets a caller check room for a WHOLE line before writing any of it, so
 * a full buffer can never tear a record in half. */
int usb_cdc_tx_space(void){
    uint16_t h=tx_h, t=tx_t;
    uint16_t used=(uint16_t)((h>=t)?(h-t):(TB-(t-h)));
    return (int)(TB-1u-used);
}
/* Non-blocking push, for the event trace, which must never stall the relay loop. usb_cdc_putc waits for
 * buffer room; calling that from the TX relay would manufacture the cadence spike the trace exists to
 * find. This returns 0 immediately when the ring is full and lets the caller count the drop instead.
 * Returns 1 if the byte was queued. */
int usb_cdc_putc_nb(uint8_t c){
    uint16_t nh=(uint16_t)((tx_h+1)%TB);
    if (nh==tx_t) return 0;                       /* full: drop, do not wait */
    uint32_t _p=usb_lock();
    nh=(uint16_t)((tx_h+1)%TB);
    if (nh==tx_t){ usb_unlock(_p); return 0; }    /* re-check under the lock */
    tx_buf[tx_h]=c; tx_h=nh; bulk_in_kick();
    usb_unlock(_p);
    return 1;
}
void usb_cdc_flush(void){ usb_cdc_poll(); uint32_t _p=usb_lock(); bulk_in_kick(); usb_unlock(_p); usb_cdc_poll(); }
