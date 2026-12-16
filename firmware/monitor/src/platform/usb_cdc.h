/* Minimal USB CDC-ACM for the GD32F303 (STM32F103-compatible USB device peripheral).
 * Polled (no IRQ): call usb_cdc_poll() frequently. Presents /dev/ttyACM* so the monitor
 * REPL runs over the same native-USB port used for flashing; no TTL adapter is needed. */
#ifndef USB_CDC_H
#define USB_CDC_H
#include <stdint.h>

void usb_cdc_init(void);          /* set USB 48 MHz clock, enable peripheral, connect D+ */
void usb_cdc_poll(void);          /* service USB events; call often (loops + wait_key)   */
int  usb_cdc_ready(void);         /* 1 once the host has configured the device (DTR up)  */
int  usb_cdc_rx_ready(void);      /* >0 if an RX byte is available                       */
int  usb_cdc_getc(void);          /* next RX byte, or -1 if none                          */
int  usb_cdc_rx_take_stop(int (*is_stop)(int)); /* the first unread byte is_stop() accepts, taken with everything queued
                                  * ahead of it; -1 = none, and then nothing is taken (#166)                         */
void usb_cdc_putc(uint8_t c);     /* queue a TX byte (auto-flushes; polls while waiting)  */
int  usb_cdc_tx_space(void);      /* bytes free in the TX ring (check before a whole line) */
int  usb_cdc_putc_nb(uint8_t c);  /* non-blocking: 1=queued, 0=ring full (drop). For the event trace. */
void usb_cdc_flush(void);         /* push any buffered TX to the host                     */
void usb_cdc_status(uint32_t *rst,uint32_t *setup,uint32_t *istr,uint32_t *daddr); /* LCD diag */
uint32_t usb_cdc_cntr(void);      /* USB_CNTR readback (peripheral-alive check)            */
int  usb_cdc_configured(void);    /* 1 once the host has enumerated the device (SET_CONFIGURATION); sticky */
int  usb_cdc_present(void);       /* live presence: enumerated and not suspended; 0 on cable removal */
uint32_t usb_cdc_susp_cnt(void);  /* SUSP events (cable removed / bus idle) since boot */
uint32_t usb_cdc_tx_stalls(void);   /* times the host stopped collecting IN transfers */
int      usb_cdc_tx_stalled(void);  /* 1 = console output is being dropped right now         */
uint32_t usb_cdc_rx_drops(void);    /* bytes LOST to a full RX ring since boot (0 = none)    */
uint32_t usb_cdc_in_done_n(void);  /* IN transfers the host has collected since boot            */
int      usb_cdc_in_busy(void);    /* 1 = a packet is armed on the IN endpoint, not yet collected */
uint32_t usb_cdc_tx_drops(void);    /* output bytes discarded by putc since boot (0 = none)  */
int  usb_cdc_suspended(void);     /* live SUSP flag (1 = currently suspended/removed)                 */
void usb_cdc_on_present(void (*cb)(int present)); /* register insert(1)/remove(0) callback (audio routing) */

#endif
