// Just enough of the driver's headers for Src/usb_serial.c on the host.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define USB_SERIAL_CDC 1
#define On 1
#define ASCII_CAN 0x18
#define ASCII_LF '\n'
#define RX_BUFFER_SIZE 1024
#define BLOCK_TX_BUFFER_SIZE 256
#define BUFNEXT(ptr, buffer) ((ptr + 1) & (sizeof(buffer.data) - 1))
#define BUFCOUNT(head, tail, size) ((head >= tail) ? (head - tail) : (size - tail + head))
#define USBD_OK 0
#define USBD_BUSY 1
#define USBD_STATE_CONFIGURED 3
typedef bool (*enqueue_realtime_command_ptr)(uint8_t c);
typedef struct { volatile uint_fast16_t head, tail; bool overflow; uint8_t data[RX_BUFFER_SIZE]; } stream_rx_buffer_t;
typedef struct { uint_fast16_t length, max_length; uint8_t *s; bool use_tx2data;
                 uint8_t data[BLOCK_TX_BUFFER_SIZE], data2[BLOCK_TX_BUFFER_SIZE]; } stream_block_tx_buffer2_t;
typedef struct { struct { uint8_t dtr; } pin; uint32_t timestamp; } usb_linestate_t;
typedef struct { uint8_t dev_state; } USBD_HandleTypeDef;
typedef enum { StreamType_Serial } stream_type_t;
typedef struct {
    stream_type_t type; struct { bool is_usb, linestate_event; } state;
    bool (*is_connected)(void); int32_t (*read)(void); void (*write)(const char *s);
    bool (*write_char)(const uint8_t c); void (*write_n)(const uint8_t *s, uint16_t length);
    bool (*enqueue_rt_command)(uint8_t c); uint16_t (*get_rx_buffer_free)(void);
    void (*reset_read_buffer)(void); void (*cancel_read_buffer)(void); bool (*suspend_read)(bool);
    enqueue_realtime_command_ptr (*set_enqueue_rt_handler)(enqueue_realtime_command_ptr);
} io_stream_t;
typedef struct { uint32_t (*get_elapsed_ticks)(void); bool (*stream_blocking_callback)(void); } hal_t;
extern hal_t hal;
uint8_t CDC_Transmit_FS (uint8_t *buf, uint16_t len);
void MX_USB_DEVICE_Init (void);
bool protocol_enqueue_realtime_command (uint8_t c);
bool stream_rx_suspend (stream_rx_buffer_t *b, bool s);
