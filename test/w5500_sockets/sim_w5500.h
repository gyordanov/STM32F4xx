// A W5500 as seen over SPI, with simulated TCP peers and a DHCP server on its cable.
// It models registers, buffers and socket states, not packets: no loss, reordering or real timing.
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    // set by the test
    const uint8_t *out;     // what the peer sends
    size_t out_len;
    bool fin_after_out;     // half-close once it is sent
    bool stubborn;          // does not close its side when it gets a FIN
    bool vanished;          // silently gone
    unsigned rate_in;       // most bytes taken per ms, 0: reads nothing
    unsigned rate_out;      // most bytes sent per ms
    size_t head;            // this much at once first, as clients send a request's header
    unsigned ack_delay;     // ms
    unsigned delayed_ack;   // ms a single segment waits for its acknowledge, two get it at once
    // results
    bool refused, connected, got_fin, got_rst, sent_fin;
    size_t out_pos;
    uint8_t *in;
    size_t in_len, in_cap;
    int sn;
} peer_t;

typedef struct {
    bool cable;
    bool spi_dead;
    bool sendok_on_transmit;    // SENDOK once transmitted, else once acknowledged: the data sheet leaves it open
    unsigned fsr_lag;           // ms after SEND during which the free size still reads as before it
    bool dhcp_on, dhcp_nak;
    uint32_t dhcp_lease;
    uint8_t dhcp_ip;            // last byte of the address handed out
    unsigned dhcp_discovers, dhcp_requests, dhcp_unicasts, dhcp_acks;
    unsigned lossy_discon;      // DISCON or CLOSE with data the peer had not acknowledged
    unsigned long spi_bytes, spi_frames;
    uint32_t now;
} sim_t;

extern sim_t sim;

void sim_init (void);
void sim_attach (void);             // registers the SPI callbacks
void sim_power_cycle (void);        // the chip loses everything
void sim_step (void);               // 1 ms
void sim_connect (peer_t *p, uint16_t port);
void sim_peer_reset (peer_t *p);    // the peer sends a RST
void sim_peer_free (peer_t *p);
int sim_listening (uint16_t port);
uint8_t sim_sr (int sn);
