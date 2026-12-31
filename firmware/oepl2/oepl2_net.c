/******************************************************************************
 * OEPL2 frames over 802.15.4 (RAIL), see oepl2_net.h.
 *
 * Spec: OEPL2_Protocol spec/03-radio.md, spec/02-security.md.
 * Reference: the nRF52811 M3 tag's net.cpp; RAIL usage as in Steven's OEPL1
 * oepl_radio.c (oepl_radio_init(), send_ping(), try_ingest_packet()).
 *****************************************************************************/
#include "oepl2_net.h"

#include <stdio.h>
#include <string.h>

#include "em_device.h"
#include "rail.h"
#include "rail_ieee802154.h"
#include "sl_rail_util_init.h"
#include "sl_power_manager.h"
#include "sl_sleeptimer.h"

#include "oepl2_defs.h"
#include "oepl2_crypto.h"
#include "oepl2_store.h"
#include "oepl_hw_abstraction.h"

// -----------------------------------------------------------------------------
//                                   Frames
// -----------------------------------------------------------------------------
// spec/03 "Radio": data frames with PAN id compression and a 64-bit source
// address:
//   broadcast: 41 C8 seq 32 4F FF FF src[8]          (15 bytes of header)
//   unicast:   41 CC seq 32 4F dst[8] src[8]         (21 bytes of header)
// then the payload: type, and for sealed types counter(4) | ciphertext | MIC(8).
#define FCF_BROADCAST 0xC841  // frame control, little endian: data, PAN id compression, short dst, long src
#define FCF_UNICAST   0xCC41  // the same with a long destination address

// RAIL's FIFOs carry the PHY header (the frame length, FCS included) in front
// of the MAC frame; the FCS itself is added and checked by the radio
// (as in Steven's oepl_radio.c: packet[0] = length).
#define PHR_LEN 1
#define FCS_LEN 2

static RAIL_Handle_t rail(void)
{
  return sl_rail_util_get_handle(SL_RAIL_UTIL_HANDLE_INST0);
}

// -----------------------------------------------------------------------------
//                                    State
// -----------------------------------------------------------------------------
uint8_t oepl2_self_mac[8];
uint32_t oepl2_net_ctr;
uint32_t oepl2_net_rx_forged;

// Transmit buffer: PHR + MAC frame (at most 127 bytes with the FCS)
static uint8_t tx_buf[PHR_LEN + 127];
static uint8_t tx_len;          // PHR + frame without FCS, as written to the FIFO
static uint8_t tx_seq;          // 802.15.4 sequence number
static uint8_t tx_fifo[128];    // RAIL's own TX FIFO memory (RAIL_SetTxFifo)
static uint8_t channel_now;
static bool radio_is_on;

// Outcome of the last transmission, set by the radio interrupt
static volatile enum { TX_IDLE, TX_BUSY, TX_DONE, TX_FAILED } tx_state;

// Receive ring, filled in the radio interrupt. Four frames is more than the
// main loop ever lets pile up: an image part takes 0.6 ms to decrypt, and one
// arrives every 4 ms at most (127 bytes at 250 kbit/s).
#define RX_SLOTS 4
typedef struct {
  uint8_t data[PHR_LEN + 127];  // PHR + MAC frame without FCS
  uint8_t len;                  // bytes in data, PHR included
  int8_t rssi;
  uint8_t lqi;
} rx_slot_t;
static rx_slot_t rx_ring[RX_SLOTS];
static volatile uint8_t rx_head, rx_tail;  // written by the IRQ / by the main loop
static uint8_t rx_held = 0xFF;             // slot handed out by oepl2_net_next()
static volatile uint32_t rx_dropped;

// spec/03 "Tags check the channel before sending (CCA, at most about 5 ms of
// backoff)": the 802.15.4 CSMA-CA procedure with a short backoff, 3 tries of
// 0..3, 0..7, 0..7 backoff periods of 320 us, i.e. at most about 5.4 ms.
static const RAIL_CsmaConfig_t csma_config = {
  .csmaMinBoExp = 2,
  .csmaMaxBoExp = 3,
  .csmaTries = 3,
  .ccaThreshold = -75,
  .ccaBackoff = 320,
  .ccaDuration = 128,
  .csmaTimeout = 0,
};

// -----------------------------------------------------------------------------
//                                 Radio setup
// -----------------------------------------------------------------------------
void oepl2_net_init(void)
{
  // The MAC is the chip's EUI-64, least significant byte first on air
  // (oepl_radio.c get_mac_le()).
  memcpy(oepl2_self_mac, (const uint8_t*)&DEVINFO->EUI64L, 8);

  // Let RAIL keep the power manager at EM1 while the radio is busy, and stop
  // the radio's timer sync in sleep: we never schedule radio events across a
  // sleep (oepl_radio_init() does the same).
  RAIL_InitPowerManager();
  RAIL_ConfigSleep(rail(), RAIL_SLEEP_CONFIG_TIMERSYNC_DISABLED);
  RAIL_SetTxFifo(rail(), tx_fifo, 0, sizeof(tx_fifo));

  // Address filter: frames to our PAN, and to our long address or broadcast.
  // Saves the main loop from looking at other tags' traffic.
  RAIL_IEEE802154_SetPanId(rail(), OEPL2_PAN, 0);
  RAIL_IEEE802154_SetLongAddress(rail(), oepl2_self_mac, 0);
}

void oepl2_net_radio_on(uint8_t channel)
{
  oepl2_net_flush();
  channel_now = channel;
  RAIL_StartRx(rail(), channel, NULL);
  radio_is_on = true;
}

void oepl2_net_radio_off(void)
{
  // Abort whatever runs, and wait until the radio is really idle, so no
  // interrupt adds frames to the ring after this.
  RAIL_Idle(rail(), RAIL_IDLE_ABORT, true);
  radio_is_on = false;
  oepl2_net_flush();
}

// -----------------------------------------------------------------------------
//                          The radio interrupt (RAIL)
// -----------------------------------------------------------------------------
void oepl2_net_rail_event(RAIL_Handle_t handle, RAIL_Events_t events)
{
  if(events & RAIL_EVENT_RX_PACKET_RECEIVED) {
    RAIL_RxPacketInfo_t info;
    RAIL_RxPacketHandle_t ph = RAIL_GetRxPacketInfo(handle, RAIL_RX_PACKET_HANDLE_NEWEST, &info);
    uint8_t next = (uint8_t)((rx_head + 1) % RX_SLOTS);
    if(ph != RAIL_RX_PACKET_HANDLE_INVALID
       && info.packetStatus == RAIL_RX_PACKET_READY_SUCCESS
       && info.packetBytes > PHR_LEN + 3 && info.packetBytes <= sizeof(rx_ring[0].data)) {
      RAIL_RxPacketDetails_t details;
      // Details without the time stamp: cheaper, and the time isn't needed
      if(RAIL_GetRxPacketDetailsAlt(handle, ph, &details) == RAIL_STATUS_NO_ERROR && !details.isAck) {
        if(next == rx_tail) {
          rx_dropped++;  // ring full: the frame is lost (a tag asks again for what it missed)
        } else {
          rx_slot_t* s = &rx_ring[rx_head];
          RAIL_CopyRxPacket(s->data, &info);
          s->len = (uint8_t)info.packetBytes;
          s->rssi = details.rssi;
          s->lqi = details.lqi;
          rx_head = next;
        }
      }
    }
    // Not held: RAIL releases the packet when this callback returns
  }

  if(events & RAIL_EVENT_TX_PACKET_SENT) {
    tx_state = TX_DONE;
  }
  if(events & (RAIL_EVENT_TX_CHANNEL_BUSY | RAIL_EVENT_TX_ABORTED | RAIL_EVENT_TX_BLOCKED | RAIL_EVENT_TX_UNDERFLOW)) {
    tx_state = TX_FAILED;
  }
}

// -----------------------------------------------------------------------------
//                                    Time
// -----------------------------------------------------------------------------
uint32_t oepl2_ms(void)
{
  uint64_t ms = 0;
  sl_sleeptimer_tick64_to_ms(sl_sleeptimer_get_tick_count64(), &ms);
  return (uint32_t)ms;
}

static volatile bool wake_timer_fired;
static void wake_timer_cb(sl_sleeptimer_timer_handle_t* h, void* data)
{
  (void)h;
  (void)data;
  wake_timer_fired = true;
}

// Sleep until `ms` have passed, or until a frame arrives when stop_on_rx.
// The power manager picks the deepest mode allowed: EM1 while RAIL receives,
// EM2 otherwise; the sleeptimer (or the radio interrupt) wakes us.
static void sleep_until(uint32_t ms, bool stop_on_rx, volatile const uint32_t* stop)
{
  static sl_sleeptimer_timer_handle_t timer;
  if(ms == 0) {
    return;
  }
  wake_timer_fired = false;
  // As all of Steven's timers: no high-precision HF clock needed at wake-up
  sl_sleeptimer_start_timer_ms(&timer, ms, wake_timer_cb, NULL, 0, SL_SLEEPTIMER_NO_HIGH_PRECISION_HF_CLOCKS_REQUIRED_FLAG);
  while(!wake_timer_fired && !(stop_on_rx && rx_tail != rx_head) && !(stop && *stop)) {
    sl_power_manager_sleep();
  }
  sl_sleeptimer_stop_timer(&timer);
  // Done with it: a flag left set would keep oepl2_net_event_pending() true,
  // and the power manager would never let the chip sleep again.
  wake_timer_fired = false;
}

void oepl2_sleep_ms(uint32_t ms)
{
  sleep_until(ms, false, NULL);
}

void oepl2_sleep_ms_or(uint32_t ms, volatile const uint32_t* stop)
{
  sleep_until(ms, false, stop);
}

bool oepl2_net_event_pending(void)
{
  return wake_timer_fired || rx_tail != rx_head || tx_state == TX_DONE || tx_state == TX_FAILED;
}

// -----------------------------------------------------------------------------
//                                   Sending
// -----------------------------------------------------------------------------

// Write the MAC header for dst (NULL: broadcast) into tx_buf, and return the
// offset where the payload starts (PHR included).
static uint8_t header(const uint8_t* dst)
{
  uint8_t* p = &tx_buf[PHR_LEN];
  oepl2_wr16(p, dst ? FCF_UNICAST : FCF_BROADCAST);
  p[2] = ++tx_seq;
  oepl2_wr16(&p[3], OEPL2_PAN);
  if(dst) {
    memcpy(&p[5], dst, 8);
    p += 13;
  } else {
    oepl2_wr16(&p[5], 0xFFFF);
    p += 7;
  }
  memcpy(p, oepl2_self_mac, 8);
  return (uint8_t)(p + 8 - tx_buf);
}

// Hand tx_buf[0..len) to the radio: CSMA-CA, then wait for the outcome.
// After sending RAIL goes back to receiving on the same channel (the
// project's transition settings), so an answer is never missed.
static bool transmit(uint8_t len)
{
  tx_buf[0] = (uint8_t)(len - PHR_LEN + FCS_LEN);  // PHR: frame length with FCS
  tx_state = TX_BUSY;
  if(RAIL_WriteTxFifo(rail(), tx_buf, len, true) != len) {
    return false;
  }
  if(RAIL_StartCcaCsmaTx(rail(), channel_now, RAIL_TX_OPTIONS_DEFAULT, &csma_config, NULL) != RAIL_STATUS_NO_ERROR) {
    return false;
  }
  // A 127-byte frame takes 4.3 ms on air, the backoff at most 5.4 ms
  uint32_t t0 = oepl2_ms();
  while(tx_state == TX_BUSY && oepl2_ms() - t0 < 20) {
    sl_power_manager_sleep();
  }
  bool sent = tx_state == TX_DONE;
  tx_state = TX_IDLE;  // (see oepl2_net_event_pending())
  return sent;
}

// The next message counter. When n wraps, a new epoch is stored first
// (spec/02 "Stored before use"); if that fails, a reboot lets the start-up code
// deal with it (oepl2_store_next_epoch() may then drop the key).
static uint32_t next_ctr(void)
{
  uint32_t c = oepl2_net_ctr++;
  if((oepl2_net_ctr & 0xFFFF) == 0) {
    uint16_t e = oepl2_store_next_epoch();
    if(e != (uint16_t)((c >> 16) + 1)) {
      printf("OEPL2 net: no next epoch, rebooting\n");
      oepl_hw_reboot();
    }
    oepl2_net_ctr = (uint32_t)e << 16;
  }
  return c;
}

bool oepl2_net_send_join_req(uint8_t hw_type, uint16_t fw, uint16_t w, uint16_t h,
                             uint8_t colors, uint8_t rejects)
{
  // spec/03: `proto(=2) hwType fwVer(2) width(2) height(2) colors flags rejects`
  // flags bit 0: the rejects byte follows (it always does here). Setup mode
  // (bit 1) and the label's model code (bit 2) are not used by this firmware.
  uint8_t n = header(NULL), *p = &tx_buf[n];
  p[0] = OEPL2_MSG_JOIN_REQ;
  p[1] = OEPL2_PROTOCOL_VERSION;
  p[2] = hw_type;
  oepl2_wr16(&p[3], fw);
  oepl2_wr16(&p[5], w);
  oepl2_wr16(&p[7], h);
  p[9] = colors;
  p[10] = 0x01;
  p[11] = rejects;
  return transmit(n + 12);
}

uint32_t oepl2_net_send_discover(void)
{
  // spec/03: `ctr(4) flags`, plain. The counter lets the tag match the
  // AP_HERE answers to this DISCOVER (they echo it, sealed under Ka).
  uint8_t n = header(NULL), *p = &tx_buf[n];
  uint32_t c = next_ctr();
  p[0] = OEPL2_MSG_DISCOVER;
  oepl2_wr32(&p[1], c);
  p[5] = 0;
  transmit(n + 6);
  return c;
}

// nonce = sender mac(8) | ctr(4, LE) | keyId(1)  (spec/02 "Sealed frames")
static void make_nonce(uint8_t nonce[OEPL2_CCM_NONCE_LEN], const uint8_t src[8], uint32_t ctr, uint8_t key_id)
{
  memcpy(nonce, src, 8);
  oepl2_wr32(&nonce[8], ctr);
  nonce[12] = key_id;
}

uint32_t oepl2_net_seal(uint8_t type, const uint8_t dst[8], const uint8_t key[16], uint8_t key_id,
                        const uint8_t* body, uint8_t len, uint8_t ack_token[8])
{
  uint8_t nonce[OEPL2_CCM_NONCE_LEN];
  uint8_t n = header(dst);
  uint32_t c = next_ctr();
  // type | ctr(4) | ciphertext | MIC(8). The AAD is the MAC header, the
  // type and the counter: everything in front of the ciphertext.
  tx_buf[n] = type;
  oepl2_wr32(&tx_buf[n + 1], c);
  make_nonce(nonce, oepl2_self_mac, c, key_id);
  oepl2_ccm_encrypt(key, nonce, &tx_buf[PHR_LEN], (size_t)(n + 5 - PHR_LEN), body, len, &tx_buf[n + 5]);
  tx_len = (uint8_t)(n + 5 + len + OEPL2_CCM_MIC_LEN);
  if(ack_token) {
    oepl2_ccm_s0_tail(key, nonce, ack_token);
  }
  return c;
}

bool oepl2_net_send_sealed(void)
{
  return transmit(tx_len);
}

// -----------------------------------------------------------------------------
//                                  Receiving
// -----------------------------------------------------------------------------
void oepl2_net_flush(void)
{
  rx_held = 0xFF;
  rx_tail = rx_head;
}

bool oepl2_net_next(oepl2_frame_t* f)
{
  // Give back the slot handed out last time
  if(rx_held != 0xFF) {
    rx_tail = (uint8_t)((rx_held + 1) % RX_SLOTS);
    rx_held = 0xFF;
  }
  while(rx_tail != rx_head) {
    rx_slot_t* s = &rx_ring[rx_tail];
    uint8_t* raw = &s->data[PHR_LEN];
    uint8_t raw_len = (uint8_t)(s->len - PHR_LEN);
    uint16_t fcf = oepl2_rd16(raw);

    // The header length follows from the frame control field: OEPL2 frames
    // always compress the PAN id and carry a long source address; the
    // destination is long (unicast to us) or short (broadcast).
    uint8_t dst_mode = (fcf >> 10) & 3, src_mode = (fcf >> 14) & 3;
    uint8_t hdr = 3 + 2 + (dst_mode == 3 ? 8 : 2) + 8;
    if((fcf & 0x0007) != 1 || !(fcf & 0x0040) || src_mode != 3 || (dst_mode != 2 && dst_mode != 3)
       || raw_len < hdr + 1) {
      rx_tail = (uint8_t)((rx_tail + 1) % RX_SLOTS);  // not an OEPL2 frame
      continue;
    }

    f->raw = raw;
    f->raw_len = raw_len;
    f->hdr_len = hdr;
    f->rssi = s->rssi;
    f->lqi = s->lqi;
    f->src = &raw[hdr - 8];
    f->type = raw[hdr];
    if(f->type < 0x40) {
      // plain: the body follows the type
      f->body = &raw[hdr + 1];
      f->len = (uint8_t)(raw_len - hdr - 1);
    } else {
      // sealed: the body follows type and counter; its length is known once opened
      f->body = &raw[hdr + 5];
      f->len = 0;
    }
    rx_held = rx_tail;
    return true;
  }
  return false;
}

bool oepl2_net_receive(oepl2_frame_t* f, uint32_t t0, uint32_t ms)
{
  while(1) {
    if(oepl2_net_next(f)) {
      return true;
    }
    uint32_t gone = oepl2_ms() - t0;
    if(gone >= ms) {
      return false;
    }
    sleep_until(ms - gone, true, NULL);
  }
}

bool oepl2_net_open(oepl2_frame_t* f, const uint8_t key[16], uint8_t key_id)
{
  uint8_t nonce[OEPL2_CCM_NONCE_LEN];
  uint8_t sec_hdr = (uint8_t)(f->hdr_len + 5);  // header + type + counter: the AAD
  if(f->type < 0x40 || f->raw_len < sec_hdr + OEPL2_CCM_MIC_LEN) {
    return false;
  }
  uint8_t len = (uint8_t)(f->raw_len - sec_hdr - OEPL2_CCM_MIC_LEN);
  make_nonce(nonce, f->src, oepl2_rd32(&f->raw[f->hdr_len + 1]), key_id);
  if(oepl2_ccm_decrypt(key, nonce, f->raw, sec_hdr, f->body, len, f->body)) {
    f->len = len;
    return true;
  }
  f->len = 0;
  oepl2_net_rx_forged++;
  return false;
}
