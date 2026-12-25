/*

  usb_serial.c - USB serial port implementation for STM32F103C8 ARM processors

  Part of grblHAL

  Copyright (c) 2019-2026 Terje Io

  grblHAL is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  grblHAL is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with grblHAL. If not, see <http://www.gnu.org/licenses/>.

*/

#include "driver.h"

#if USB_SERIAL_CDC

#include "usb_serial.h"
#include "grbl/hal.h"
#include "grbl/protocol.h"

#include "main.h"
#include "usbd_cdc_if.h"
#include "usb_device.h"

static stream_rx_buffer_t rxbuf = {0};
static stream_block_tx_buffer2_t txbuf = {0};
static enqueue_realtime_command_ptr enqueue_realtime_command = protocol_enqueue_realtime_command;

volatile usb_linestate_t usb_linestate = {0};

extern USBD_HandleTypeDef hUsbDeviceFS;

static bool is_connected (void)
{
    return hUsbDeviceFS.dev_state == USBD_STATE_CONFIGURED && usb_linestate.pin.dtr && hal.get_elapsed_ticks() - usb_linestate.timestamp >= 15;
}

//
// Returns number of free characters in the input buffer
//
static uint16_t usbRxFree (void)
{
    uint16_t tail = rxbuf.tail, head = rxbuf.head;

    return RX_BUFFER_SIZE - BUFCOUNT(head, tail, RX_BUFFER_SIZE);
}

//
// Flushes the input buffer
//
static void usbRxFlush (void)
{
    rxbuf.tail = rxbuf.head;
}

//
// Flushes and adds a CAN character to the input buffer
//
static void usbRxCancel (void)
{
    rxbuf.data[rxbuf.head] = ASCII_CAN;
    rxbuf.tail = rxbuf.head;
    rxbuf.head = BUFNEXT(rxbuf.head, rxbuf);
}

// While a write waits for the port it runs the realtime hooks, and those may write too (a message, a status
// report). Such output is held here and sent when the line in progress is complete, instead of being copied
// over it. Approach from bisonactual/flexihal-motion (9fdcceb).
#ifndef USB_TX_HOLD_SIZE
#define USB_TX_HOLD_SIZE 512
#endif

static struct {
    bool busy;                      // a write is in progress, any other comes from inside its wait
    bool skip;                      // the line being held did not fit, the rest of it is dropped too
    uint16_t length;                // bytes held
    uint16_t line;                  // bytes up to the end of the last complete line
    uint8_t data[USB_TX_HOLD_SIZE];
} held = {0};

static void tx_clear (void)
{
    txbuf.s = txbuf.use_tx2data ? txbuf.data2 : txbuf.data;
    txbuf.length = 0;
}

static void held_clear (void)
{
    held.length = held.line = 0;
    held.skip = false;
}

static void usb_hold (const uint8_t *s, size_t length, bool end)
{
    if(!held.skip) {
        if(held.length + length <= sizeof(held.data)) {
            memcpy(&held.data[held.length], s, length);
            held.length += length;
        } else {
            held.length = held.line; // whole lines only
            held.skip = true;
        }
    }

    if(end) {
        held.line = held.length;
        held.skip = false;
    }
}

//
// Writes current buffer to the USB output stream, swaps buffers.
// The buffer is empty on return, also when it could not be sent.
//
static bool usb_write (void)
{
    static uint8_t dummy = 0;

    if(!is_connected()) {
        tx_clear();
        return true;
    }

    txbuf.s = txbuf.use_tx2data ? txbuf.data2 : txbuf.data;

    while(CDC_Transmit_FS(txbuf.s, txbuf.length) == USBD_BUSY) {
        if(!hal.stream_blocking_callback() || !is_connected()) {
            tx_clear();
            return false;
        }
    }

    // The port reads from this buffer from now on: swap before waiting to send the empty packet.
    bool whole = txbuf.length % 64 == 0;

    txbuf.use_tx2data = !txbuf.use_tx2data;
    tx_clear();

    if(whole) {
        while(CDC_Transmit_FS(&dummy, 0) == USBD_BUSY) {
            if(!hal.stream_blocking_callback() || !is_connected())
                return false;
        }
    }

    return true; // usb_linestate.pin.dtr
}

static bool usb_put (const uint8_t *s, size_t length, bool end)
{
    if(txbuf.length && (txbuf.length + length) > txbuf.max_length) {
        if(!usb_write())
            return false;
    }

    while(length > txbuf.max_length) {
        txbuf.length = txbuf.max_length;
        memcpy(txbuf.s, s, txbuf.length);
        if(!usb_write())
            return false;
        length -= txbuf.max_length;
        s += txbuf.max_length;
    }

    memcpy(txbuf.s, s, length);
    txbuf.length += length;
    txbuf.s += length;

    return !end || usb_write();
}

//
// Sends what was held. More may be added while this waits, it is limited to a few rounds
// so that a hook that writes on every pass cannot keep the caller here.
//
static void usb_send_held (void)
{
    uint_fast8_t rounds = 4;

    while(held.length && rounds--) {

        uint16_t left = held.length;

        while(left) {

            uint16_t n = left > txbuf.max_length ? txbuf.max_length : left;

            memcpy(txbuf.s, held.data, n);
            txbuf.length = n;
            if(!usb_write()) {
                held_clear();
                return;
            }

            left -= n;
            held.length -= n;
            held.line = held.line > n ? held.line - n : 0;
            memmove(held.data, &held.data[n], held.length);
        }
    }
}

// end: the line (or block) is complete with this
static void usb_send (const uint8_t *s, size_t length, bool end)
{
    if(length == 0)
        return;

    if(held.busy) {
        usb_hold(s, length, end);
        return;
    }

    if(!is_connected()) {
        tx_clear();
        held_clear();
        return;
    }

    held.busy = true;
    if(usb_put(s, length, end) && end)
        usb_send_held();
    held.busy = false;
}

//
// Writes a null terminated string to the USB output stream, blocks if buffer full
// Buffers string up to EOL (LF) before transmitting
//
static void usbWriteS (const char *s)
{
    size_t length = strlen(s);

    usb_send((const uint8_t *)s, length, length && s[length - 1] == ASCII_LF);
}

//
// Writes a single character to the USB output stream, blocks if buffer full
//
static bool usbPutC (const uint8_t c)
{
    static uint8_t buf[2], idx = 0;

    if(held.busy || txbuf.length || !is_connected()) {
        usb_send(&c, 1, c == ASCII_LF);
        return true;
    }

    bool ok = true;

    held.busy = true;

    idx ^= 1; // the port may still be reading the previous character
    buf[idx] = c;

    while(ok && CDC_Transmit_FS(&buf[idx], 1) == USBD_BUSY)
        ok = hal.stream_blocking_callback() && is_connected();

    if(ok)
        usb_send_held();

    held.busy = false;

    return ok;
}

//
// Writes a number of characters from string to the USB output stream, blocks if buffer full
//
static void usbWrite (const uint8_t *s, uint16_t length)
{
    usb_send(s, length, true);
}

//
// usbGetC - returns -1 if no data available
//
static int32_t usbGetC (void)
{
    uint_fast16_t tail = rxbuf.tail;            // Get buffer pointer

    if(tail == rxbuf.head)
        return -1; // no data available

    int32_t data = (int32_t)rxbuf.data[tail];   // Get next character
    rxbuf.tail = BUFNEXT(tail, rxbuf);          // and update pointer

    return data;
}

static bool usbSuspendInput (bool suspend)
{
    return stream_rx_suspend(&rxbuf, suspend);
}

static bool usbEnqueueRtCommand (uint8_t c)
{
    return enqueue_realtime_command(c);
}

static enqueue_realtime_command_ptr usbSetRtHandler (enqueue_realtime_command_ptr handler)
{
    enqueue_realtime_command_ptr prev = enqueue_realtime_command;

    if(handler)
        enqueue_realtime_command = handler;

    return prev;
}

// NOTE: USB interrupt priority should be set lower than stepper/step timer to avoid jitter
// It is set in HAL_PCD_MspInit() in usbd_conf.c
const io_stream_t *usbInit (void)
{
    static const io_stream_t stream = {
        .type = StreamType_Serial,
        .state.is_usb = On,
        .state.linestate_event = On,
        .is_connected = is_connected,
        .read = usbGetC,
        .write = usbWriteS,
        .write_char = usbPutC,
        .write_n = usbWrite,
        .enqueue_rt_command = usbEnqueueRtCommand,
        .get_rx_buffer_free = usbRxFree,
        .reset_read_buffer = usbRxFlush,
        .cancel_read_buffer = usbRxCancel,
        .suspend_read = usbSuspendInput,
        .set_enqueue_rt_handler = usbSetRtHandler
    };

    MX_USB_DEVICE_Init();

    txbuf.s = txbuf.data;
    txbuf.max_length = BLOCK_TX_BUFFER_SIZE;

    return &stream;
}

// NOTE: add a call to this function as the first line CDC_Receive_FS() in usbd_cdc_if.c
void usbBufferInput (uint8_t *data, uint32_t length)
{
    while(length--) {
        if(!enqueue_realtime_command(*data)) {                  // Check and strip realtime commands,
            uint16_t next_head = BUFNEXT(rxbuf.head, rxbuf);    // Get and increment buffer pointer
            if(next_head == rxbuf.tail)                         // If buffer full
                rxbuf.overflow = 1;                             // flag overflow
            else {
                rxbuf.data[rxbuf.head] = *data;                 // if not add data to buffer
                rxbuf.head = next_head;                         // and update pointer
            }
        }
        data++;                                                 // next...
    }
}

#endif
