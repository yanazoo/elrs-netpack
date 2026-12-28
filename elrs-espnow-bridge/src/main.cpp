#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_idf_version.h>
#if __has_include(<esp_mac.h>)
#include <esp_mac.h>
#endif
#include "msp.h"
#include "msptypes.h"

// UART to the host (elrs-netpack's XIAO ESP32-S3, or a lap timer).
// Defaults are the ESP32 Wrover-E wiring; other boards set these in
// platformio.ini (env:xiao_esp32c3: Serial1 on D7/GPIO20 RX, D6/GPIO21 TX).
// Wire: bridge RX ← host TX
//       bridge TX → host RX
//       GND       ↔ GND
#ifndef UART_RX_PIN
#define UART_RX_PIN  26
#endif
#ifndef UART_TX_PIN
#define UART_TX_PIN  27
#endif
#ifndef BRIDGE_SERIAL
#define BRIDGE_SERIAL Serial2
#endif
#define UART_BAUD    115200
// The host's buffers. A race's OSD can come in faster than a busy channel 1
// takes it (20 pilots' radios sending telemetry, three copies of every
// packet): 4 KB overflowed, and rows went to the wrong pilot. Not much more
// than this either: what waits here is old by the time it goes out (a host
// that uses MSP_BRIDGE_SYNC never has more than two bursts here). To the
// host: what was heard is written without waiting for the UART.
#define HOST_RX_BUF  8192
#define HOST_TX_BUF  2048

// Per-packet / per-UID-switch logging. Off by default: a lap timer switches
// UID several times a second (one burst per pilot for the race clock), and
// printing three lines each time held up loop() and made the OSD late.
// Build with -DBRIDGE_VERBOSE to see them.
#ifdef BRIDGE_VERBOSE
#define VLOG(...) Serial.printf(__VA_ARGS__)
#else
#define VLOG(...) do {} while (0)
#endif

#ifndef ESPNOW_CHANNEL
#define ESPNOW_CHANNEL 1
#endif

static uint8_t sendAddress[6] = {0};
static uint8_t bindAddress[6] = {0};
static uint8_t appliedMac[6]  = {0};  // MAC currently applied via esp_wifi_set_mac
static bool    macApplied     = false;
static uint8_t ownMac[6]      = {0};  // the station interface's MAC from the factory
static wifi_interface_t sendIf = WIFI_IF_STA;   // see "Answering for the race director"

static MSP mspFromS3;      // parse bytes arriving from XIAO over UART
static uint32_t hostErrors = 0;   // its broken frames so far
static MSP mspFromEspnow;  // parse bytes arriving from backpack over ESP-NOW

// ── Sending: connectionless, every burst three times ────────────────────────
// Goggles' backpacks (ELRS VRx) accept an OSD packet when it comes from
// their bind-phrase UID. So this ESP32 takes the pilot's UID as its MAC and
// sends to the broadcast address: no ACK, no waiting, no retries (like UDP).
// Before, packets were sent to the UID itself and every one waited for the
// goggles' ACK and was retried: goggles that were off (up to 8 of them at a
// field) held up everyone else's OSD, and two goggles on one bind phrase
// ACKed at once, collided and looked like a failure.
// Instead each burst (what the host sends for one pilot: SET_SEND_UID, the
// OSD packets, display) goes out SEND_REPEATS times in a row, a few ms
// apart: one lost packet (10 % loss -> 0.1 % with three copies) is covered
// by the next copy; the host's own timed repeats cover longer dropouts.
// Every packet is idempotent (write a row, display, clear), so goggles that
// get two or three copies show the same.
#ifndef SEND_REPEATS
#define SEND_REPEATS   3
#endif
// Copies of one packet at least this far apart. ELRS 2.4 GHz TXs (one per
// pilot, right next to the goggles) hop to a new frequency every packet,
// every few ms, and about a third of the hops fall in ESP-NOW's channel 1:
// a copy a few ms later meets a different hop. A full burst takes longer
// than this anyway; a short one (a race-clock tick: row + display) waits.
#define COPY_GAP_US    3000
#define BURST_MAX      32    // packets in one burst (a full screen is ~20)
#define BURST_IDLE_MS  20    // a host that doesn't end its bursts: send after this quiet
#define SEND_CB_TIMEOUT_MS 10
#define SEND_IN_FLIGHT 4     // at most this many packets handed to the radio at once
#define SEND_DRAIN_MS  100   // before the MAC changes: let the last ones leave
#define MSP_MAX_FRAME  (MSP_PORT_INBUF_SIZE + 9)  // $X< + header(5) + payload + crc

static const uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ── Listen filter (set by the host) ──────────────────────────────────────────
// Everything this ESP32 hears on channel 1 used to go to the host: the race
// director's switch, but also every other bridge's broadcast OSD and other
// backpacks' traffic. A lap timer sends MSP_BRIDGE_SET_LISTEN with the race
// director's UID: from then on only frames *from* that UID are passed on
// (the RD's TX backpack sends from its UID), so a pilot's own DVR switch,
// heard while the bridge is on that pilot's UID, can't start the race, and
// nothing else floods the UART / TCP link. The bridge answers so the host
// knows the filter is on. Size 0 clears it (forward everything, as before,
// for hosts that never send it, e.g. RotorHazard's vrxc_elrs).
#define MSP_BRIDGE_SET_LISTEN 0x0F01
static bool    listenSet = false;
static uint8_t listenUid[6];

// ── Link watch (asked for by the host) ───────────────────────────────────────
// A pilot's TX backpack with Backpack > Telemetry = ESPNOW (ELRS 3.4+) sends
// the TX module's CRSF telemetry, link statistics among it, to its bind
// phrase UID over ESP-NOW, a few times a second while the radio is on. The
// uplink LQ says whether the radio is linked to the aircraft. The bridge
// listens to channel 1 in promiscuous mode (frames to every UID, not just its
// own MAC) and reports per UID: MSP_BRIDGE_LINK_REPORT, payload uid[6],
// uplink LQ, age (1/10 s). Only while a host keeps asking for it
// (MSP_BRIDGE_LINK_WATCH [1], every few seconds): a host that never asks
// (RotorHazard's vrxc_elrs) sees nothing new.
#define MSP_BRIDGE_LINK_WATCH  0x0F03
#define MSP_BRIDGE_LINK_REPORT 0x0F04
#define CRSF_FRAMETYPE_LINK_STATISTICS 0x14
#define LINK_WATCH_HOLD_MS   20000   // off again without a refresh from the host
#define LINK_REPORT_EVERY_MS 1000    // per UID, or at once when it links / unlinks
#define LINK_FORGET_MS       5000    // nothing heard from a UID for this long
#define LINK_SLOTS             48    // more radios than a meeting has: with fewer, they push each other out
// While watching, also: the TX's VTX settings (Lua VTX Administrator), which
// the TX sends when it links and the backpack passes on to the goggles at the
// same UID (MSP_SET_VTX_CONFIG). Reported at once: MSP_BRIDGE_VTX_REPORT,
// payload uid[6] and the VTX config's first two bytes (band/channel index,
// or a frequency in MHz, little-endian).
#define MSP_BRIDGE_VTX_REPORT  0x0F05
#define MSP_SET_VTX_CONFIG     89
#define VTX_QUEUE              32    // one entry per radio waiting to be reported
struct VtxSeen { uint8_t uid[6]; uint8_t b0, b1; };
static VtxSeen  vtxQ[VTX_QUEUE];
static volatile uint8_t vtxHead = 0, vtxTail = 0;   // written under linkMux
struct LinkSeen {
    uint8_t  uid[6];
    uint8_t  lq;
    bool     used;
    uint32_t at;       // millis() when last heard
    uint32_t sentAt;   // last report to the host
    uint8_t  sentLq;
};
static LinkSeen      links[LINK_SLOTS];
static portMUX_TYPE  linkMux = portMUX_INITIALIZER_UNLOCKED;
static bool          linkWatch = false;
static uint32_t      linkWatchAt = 0;

// Frames heard over ESP-NOW wait here for loop() to pass them to the host:
// the receive callback runs in the WiFi task and must not block on the UART.
// loop() can be busy for a few hundred ms sending a race's OSD (every pilot's
// clock, three copies each): the queue must hold what arrives meanwhile.
#define RX_QUEUE_LEN 16
struct RxItem {
    uint8_t len;
    uint8_t data[250];
};
static RxItem            rxQueue[RX_QUEUE_LEN];
static volatile uint8_t  rxHead = 0, rxTail = 0;   // written by loop / the callback
static volatile uint32_t rxDropped = 0;

static bool sameUid(const uint8_t *a, const uint8_t *b)
{
    return (a[0] & ~0x01) == (b[0] & ~0x01) && memcmp(a + 1, b + 1, 5) == 0;
}

struct BurstPkt {
    uint8_t len;
    uint8_t data[MSP_MAX_FRAME];
};
static BurstPkt      burst[BURST_MAX];
static uint8_t       burstLen    = 0;
static uint32_t      burstLastMs = 0;
// Packets handed to the radio (txQueued, written by loop() only) and those
// that have left it (txLeft, written by the send callback only, in the WiFi
// task): equal = nothing waiting.
static volatile uint32_t txQueued = 0, txLeft = 0;

// ── Pacing the host ──────────────────────────────────────────────────────────
// The host may end each pilot's burst with MSP_BRIDGE_SYNC [n]: answered with
// the same [n] once everything before it has gone out over the radio. A host
// that waits for the answers never gets more than a burst or two ahead, so on
// a busy channel the goggles get the newest screen, not one from a queue
// seconds old. MSP_BRIDGE_SET_LISTEN's answer says the bridge does this
// (second byte, bit 0). A host that sends none (RotorHazard's vrxc_elrs) is
// served as before.
#define MSP_BRIDGE_SYNC 0x0F06
#define BRIDGE_CAP_SYNC 0x01

// ── Answering for the race director ──────────────────────────────────────────
// With Backpack > Telemetry on, the race director's radio sends to its own UID
// all the time. A frame nobody answers is sent over and over, the next ones
// wait behind it, and once the queue is full its backpack throws new ones
// away: a flip of the switch, sent only once, was lost there. This ESP32
// answers frames to its MAC, but while OSD goes out that is a pilot's UID. So
// while the host listens for the race director, the WiFi's second interface
// (the access point's) keeps the RD's UID as its MAC: the radio then answers
// for both, whatever the station interface's MAC is at the moment. OSD for the
// RD's own goggles goes out through it too (two interfaces can't have the
// same MAC).
// The access point is there for its address only: hidden, a random key, one
// beacon every 10 s, no network behind it. If it can't be started, the bridge
// answers as before: whenever the host has it on the RD's UID.
#define BRIDGE_CAP_RD_ANSWER 0x02   // MSP_BRIDGE_SET_LISTEN's answer: it is on
static bool    rdAnswer = false;
static bool    rdAnswerFailed = false;   // not tried again until the host names another RD
static uint8_t rdAnswerUid[6];

// ── helpers ──────────────────────────────────────────────────────────────────

static bool isNonZero(const uint8_t *addr)
{
    for (int i = 0; i < 6; i++) if (addr[i]) return true;
    return false;
}

static void registerBroadcastPeer()
{
    esp_now_peer_info_t p = {};
    memcpy(p.peer_addr, broadcastAddress, 6);
    p.channel = ESPNOW_CHANNEL;
    p.ifidx = sendIf;
    p.encrypt = false;
    if (esp_now_add_peer(&p) != ESP_OK) Serial.println("[espnow] failed to add broadcast peer");
}

static void reinitEspNow();

// ── ESP-NOW callbacks ─────────────────────────────────────────────────────────
// コールバックのシグネチャは ESP-IDF / Arduino-ESP32 のバージョンで変化した:
//   recv: const uint8_t* mac  →  const esp_now_recv_info_t*  (Arduino 3.x / IDF 5.x)
//   send: const uint8_t* mac  →  const wifi_tx_info_t*       (IDF 5.4+)
// どちらも第1引数（MAC/送信情報）は未使用なので、型だけ合わせる。
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0)
static void onDataSent(const wifi_tx_info_t * /*info*/, esp_now_send_status_t status)
#else
static void onDataSent(const uint8_t * /*mac*/, esp_now_send_status_t status)
#endif
{
    // Broadcast: no ACK, so this only says the packet has left the radio.
    (void)status;
    txLeft = txLeft + 1;
}

// The race director's frames reach the host two ways (see onSniff): through
// ESP-NOW while the bridge is on the RD's UID, and sniffed. The same frame
// heard again within RX_DEDUP_MS (the other way, or the sender's retries of
// an unanswered frame) is passed on once. Hearing it again starts the time
// over. A switch flipped back and forth is a different frame each time, so it
// still goes through.
// On a busy channel the retries of one flip can be heard further apart than
// that. onSniff knows them for certain (`retry`): passed on again, a push
// button pressed once would start the race and stop it a second later.
#define RX_DEDUP_MS 500
static uint8_t  lastRx[16];
static uint8_t  lastRxLen = 0;
static uint32_t lastRxAt = 0;

// WiFi task (receive and sniff callbacks): queue a frame for the host.
static void queueRx(const uint8_t *data, int len, bool retry = false)
{
    if (len <= 0 || len > (int)sizeof(rxQueue[0].data)) return;
    uint32_t now = millis();
    if (len == lastRxLen && memcmp(data, lastRx, len) == 0 && (retry || now - lastRxAt < RX_DEDUP_MS))
    {
        lastRxAt = now;
        return;
    }
    uint8_t next = (rxTail + 1) % RX_QUEUE_LEN;
    if (next == rxHead) { rxDropped = rxDropped + 1; return; }          // host link backed up
    rxQueue[rxTail].len = (uint8_t)len;
    memcpy(rxQueue[rxTail].data, data, len);
    rxTail = next;
    if (len <= (int)sizeof lastRx)
    {
        memcpy(lastRx, data, len);
        lastRxLen = (uint8_t)len;
        lastRxAt = now;
    }
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    const uint8_t *mac = info->src_addr;
#else
static void onDataRecv(const uint8_t *mac, const uint8_t *data, int len)
{
#endif
    if (listenSet)
    {
        if (!sameUid(mac, listenUid)) return;   // not the race director
        // Only the switch. The RD's TX backpack also sends its CRSF telemetry
        // (Backpack > Telemetry = ESPNOW) to this UID, many frames a second
        // while the RD's radio is linked: they filled the queue while loop()
        // was sending OSD, and the switch that came next was dropped (the
        // race didn't start or stop). The host uses nothing else from here.
        if (len < 9 || data[0] != '$' || data[1] != 'X' ||
            (uint16_t)(data[4] | (data[5] << 8)) != MSP_ELRS_BACKPACK_SET_RECORDING_STATE) return;
    }
    queueRx(data, len);
}

// loop(): pass what was heard to the host. Also called between the copies
// of an OSD burst and between the host's packets, so a switch isn't held
// up (or dropped from a full queue) while a race's OSD goes out.
static uint32_t rxDroppedLogged = 0;
static void forwardRx()
{
    while (rxHead != rxTail)
    {
        BRIDGE_SERIAL.write(rxQueue[rxHead].data, rxQueue[rxHead].len);
        rxHead = (rxHead + 1) % RX_QUEUE_LEN;
    }
    uint32_t d = rxDropped;
    if (d != rxDroppedLogged)
    {
        Serial.printf("[rx] %lu frame(s) dropped: host link backed up\n", (unsigned long)(d - rxDroppedLogged));
        rxDroppedLogged = d;
    }
}

// ── Link watch: sniffing ─────────────────────────────────────────────────────

static uint8_t crc8DvbS2(uint8_t crc, uint8_t a)
{
    crc ^= a;
    for (int i = 0; i < 8; i++) crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0xD5) : (uint8_t)(crc << 1);
    return crc;
}

static void noteLink(const uint8_t *uid, uint8_t lq)
{
    uint32_t now = millis();
    portENTER_CRITICAL(&linkMux);
    int slot = -1, freeSlot = -1, oldest = 0;
    for (int i = 0; i < LINK_SLOTS; i++)
    {
        if (!links[i].used) { if (freeSlot < 0) freeSlot = i; continue; }
        if (sameUid(links[i].uid, uid)) { slot = i; break; }
        if ((int32_t)(links[i].at - links[oldest].at) < 0) oldest = i;
    }
    if (slot < 0)
    {
        slot = freeSlot >= 0 ? freeSlot : oldest;
        links[slot] = LinkSeen{};
        memcpy(links[slot].uid, uid, 6);
        links[slot].sentLq = 0xFF;   // new: report it at once
        links[slot].used = true;
    }
    links[slot].lq = lq;
    links[slot].at = now;
    portEXIT_CRITICAL(&linkMux);
}

// Promiscuous receive (WiFi task): an ESP-NOW frame carrying a TX backpack's
// CRSF link statistics. ESP-NOW is an 802.11 action frame: header (24),
// category 127 + OUI 18:FE:34 + 4 random bytes, then the vendor element
// (DD, length, 18:FE:34, type 4, version) and the body, here an MSP v2 frame
// MSP_ELRS_BACKPACK_CRSF_TLM whose payload is the CRSF frame.
static void onSniff(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (type != WIFI_PKT_MGMT) return;
    const wifi_promiscuous_pkt_t *p = (const wifi_promiscuous_pkt_t *)buf;
    const uint8_t *f = p->payload;
    int len = (int)p->rx_ctrl.sig_len;
    if (len < 48 || f[0] != 0xD0) return;   // action frame
    if (f[24] != 0x7F || f[25] != 0x18 || f[26] != 0xFE || f[27] != 0x34) return;
    if (f[32] != 0xDD || f[34] != 0x18 || f[35] != 0xFE || f[36] != 0x34 || f[37] != 0x04) return;
    if (f[4] & 0x01) return;               // to a group / broadcast: not a pilot's UID
    int bodyLen = (int)f[33] - 5;
    const uint8_t *b = f + 39;
    if (bodyLen < 9 || 39 + bodyLen > len) return;
    if (b[0] != '$' || b[1] != 'X' || b[2] != '<') return;
    uint16_t fn = b[4] | (b[5] << 8), sz = b[6] | (b[7] << 8);
    bool rdSwitch = fn == MSP_ELRS_BACKPACK_SET_RECORDING_STATE;
    if (rdSwitch ? !listenSet : (!linkWatch || (fn != MSP_ELRS_BACKPACK_CRSF_TLM && fn != MSP_SET_VTX_CONFIG))) return;
    if (8 + sz + 1 > bodyLen || sz < (rdSwitch ? 1 : fn == MSP_SET_VTX_CONFIG ? 2 : 6)) return;
    uint8_t crc = 0;
    for (int i = 3; i < 8 + sz; i++) crc = crc8DvbS2(crc, b[i]);
    if (crc != b[8 + sz]) return;
    if (rdSwitch)
    {
        // The race director's switch, sent once per flip to the RD's UID.
        // ESP-NOW hands the bridge only frames to the MAC it has right now,
        // and during the OSD bursts that is a pilot's UID: the flip was
        // missed. Sniffed, it is heard whatever the bridge's MAC is (and
        // again in each retry the TX backpack makes while nobody answers).
        if (!sameUid(f + 4, listenUid) && !sameUid(f + 10, listenUid)) return;
        // A retry is the same frame over again: its sequence number and the
        // four random bytes ESP-NOW gives each frame are those of the last.
        static uint8_t lastId[6];
        uint8_t id[6] = {f[22], f[23], f[28], f[29], f[30], f[31]};
        bool retry = memcmp(id, lastId, sizeof id) == 0;
        memcpy(lastId, id, sizeof id);
        queueRx(b, 9 + sz, retry);
        return;
    }
    if (fn == MSP_SET_VTX_CONFIG)
    {
        // One entry per radio: the retries of a frame nobody answers would
        // fill the queue and push out the other pilots' settings.
        portENTER_CRITICAL(&linkMux);
        uint8_t i = vtxTail;
        while (i != vtxHead && !sameUid(vtxQ[i].uid, f + 4)) i = (uint8_t)((i + 1) % VTX_QUEUE);
        uint8_t next = (uint8_t)((vtxHead + 1) % VTX_QUEUE);
        if (i != vtxHead || next != vtxTail)
        {
            memcpy(vtxQ[i].uid, f + 4, 6);
            vtxQ[i].b0 = b[8];
            vtxQ[i].b1 = b[9];
            if (i == vtxHead) vtxHead = next;
        }
        portEXIT_CRITICAL(&linkMux);
        return;
    }
    const uint8_t *crsf = b + 8;   // [address, length, type, payload...]
    if (crsf[2] != CRSF_FRAMETYPE_LINK_STATISTICS) return;
    noteLink(f + 4, crsf[5]);      // addr1 = the pilot's UID; payload[2] = uplink LQ
}

// Sniffing runs while the host watches links or listens for the race
// director (MSP_BRIDGE_SET_LISTEN).
static bool sniffing = false;
static void updateSniff()
{
    bool on = linkWatch || listenSet;
    if (on == sniffing) return;
    sniffing = on;
    if (on)
    {
        wifi_promiscuous_filter_t filt = {};
        filt.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT;
        esp_wifi_set_promiscuous_filter(&filt);
        esp_wifi_set_promiscuous_rx_cb(onSniff);
        esp_wifi_set_promiscuous(true);
    }
    else
    {
        esp_wifi_set_promiscuous(false);
    }
}

static void setLinkWatch(bool on)
{
    if (on == linkWatch) return;
    linkWatch = on;
    if (!on)
    {
        portENTER_CRITICAL(&linkMux);
        memset(links, 0, sizeof links);
        portEXIT_CRITICAL(&linkMux);
    }
    updateSniff();
    Serial.printf("[link] watch %s\n", on ? "on" : "off");
}

static void sendToHost(mspPacket_t &pkt)
{
    MSP msp;
    uint8_t buf[MSP_MAX_FRAME];
    uint8_t size = msp.getTotalPacketSize(&pkt);
    if (size <= MSP_MAX_FRAME && msp.convertToByteArray(&pkt, buf)) BRIDGE_SERIAL.write(buf, size);
}

// loop(): report each UID heard, at once when it links or unlinks, else
// once a second; drop UIDs not heard for LINK_FORGET_MS. Also called while
// bursts go out (serviceHost): with the host's OSD waiting without a pause,
// loop() didn't come round for many seconds, no radio was reported, and the
// timer showed every link as lost.
static void reportLinks()
{
    if (!linkWatch) return;
    static uint32_t lastRun = 0;
    uint32_t now = millis();
    if (now - lastRun < 10) return;
    lastRun = now;
    if (now - linkWatchAt > LINK_WATCH_HOLD_MS) { setLinkWatch(false); return; }
    for (;;)
    {
        VtxSeen v;
        portENTER_CRITICAL(&linkMux);
        bool any = vtxTail != vtxHead;
        if (any)
        {
            v = vtxQ[vtxTail];
            vtxTail = (uint8_t)((vtxTail + 1) % VTX_QUEUE);
        }
        portEXIT_CRITICAL(&linkMux);
        if (!any) break;
        mspPacket_t r;
        r.reset();
        r.makeCommand();
        r.function = MSP_BRIDGE_VTX_REPORT;
        for (int k = 0; k < 6; k++) r.addByte(v.uid[k]);
        r.addByte(v.b0);
        r.addByte(v.b1);
        sendToHost(r);
    }
    for (int i = 0; i < LINK_SLOTS; i++)
    {
        LinkSeen e;
        portENTER_CRITICAL(&linkMux);
        e = links[i];
        bool due = e.used && (e.sentLq == 0xFF || (e.lq > 0) != (e.sentLq > 0) ||
                              now - e.sentAt >= LINK_REPORT_EVERY_MS);
        bool gone = e.used && now - e.at > LINK_FORGET_MS;
        if (gone) links[i].used = false;
        else if (due) links[i].sentAt = now, links[i].sentLq = e.lq;
        portEXIT_CRITICAL(&linkMux);
        if (gone || !due) continue;
        mspPacket_t r;
        r.reset();
        r.makeCommand();
        r.function = MSP_BRIDGE_LINK_REPORT;
        for (int k = 0; k < 6; k++) r.addByte(e.uid[k]);
        r.addByte(e.lq);
        uint32_t ageDs = (now - e.at) / 100;
        r.addByte(ageDs > 255 ? 255 : (uint8_t)ageDs);
        sendToHost(r);
    }
}

// What was heard goes to the host: between the copies of a burst and between
// the host's packets, whatever else is going on.
static void serviceHost()
{
    forwardRx();
    reportLinks();
}

// ── ESP-NOW init ──────────────────────────────────────────────────────────────

static void reinitEspNow()
{
    esp_now_deinit();
    txQueued = txLeft;   // nothing is waiting now, and no callback will come for it
    if (esp_now_init() != ESP_OK) { Serial.println("[espnow] init failed"); return; }
    esp_now_register_send_cb(onDataSent);
    esp_now_register_recv_cb(onDataRecv);
    registerBroadcastPeer();
    if (sniffing) esp_wifi_set_promiscuous(true);   // a MAC change must not end the sniffing
    VLOG("[espnow] (re)initialized\n");
}

// ── Bursts ───────────────────────────────────────────────────────────────────

// Wait until at most `left` packets are still with the radio.
static bool waitSent(int32_t left, uint32_t timeoutMs)
{
    uint32_t start = millis();
    while ((int32_t)(txQueued - txLeft) > left)
    {
        if (millis() - start >= timeoutMs) return false;
        delayMicroseconds(100);
    }
    return true;
}

static void sendOne(const BurstPkt &p)
{
    // A busy channel: not more than the radio holds. Not one gone in all that
    // time: a callback got lost, count from here.
    if (!waitSent(SEND_IN_FLIGHT - 1, SEND_DRAIN_MS)) txQueued = txLeft;
    txQueued = txQueued + 1;   // before the call: the callback may come first
    if (esp_now_send(broadcastAddress, p.data, p.len) != ESP_OK)
    {
        txQueued = txQueued - 1;   // not taken: next copy
        return;
    }
    waitSent(0, SEND_CB_TIMEOUT_MS);
}

// Send the collected burst SEND_REPEATS times (under the MAC it was collected
// for) and start a new one.
static void flushBurst()
{
    if (burstLen == 0) return;
    for (int r = 0; r < SEND_REPEATS; r++)
    {
        uint32_t start = micros();
        for (uint8_t i = 0; i < burstLen; i++)
        {
            sendOne(burst[i]);
            forwardRx();
        }
        serviceHost();
        uint32_t took = micros() - start;
        if (r + 1 < SEND_REPEATS && took < COPY_GAP_US) delayMicroseconds(COPY_GAP_US - took);
    }
    VLOG("[espnow] burst of %u sent x%d\n", burstLen, SEND_REPEATS);
    burstLen = 0;
}

// ── Who the packets come from ────────────────────────────────────────────────

static bool setStationMac(const uint8_t *mac)
{
    if (macApplied && sameUid(mac, appliedMac)) return true;
    if (esp_wifi_set_mac(WIFI_IF_STA, mac) != ESP_OK) return false;
    memcpy(appliedMac, mac, 6);
    macApplied = true;
    return true;
}

// Hidden, a key nobody knows, one beacon every 10 s: see "Answering for the
// race director".
static esp_err_t startAccessPoint()
{
    esp_wifi_set_storage(WIFI_STORAGE_RAM);   // nothing of this into the flash
    wifi_config_t c = {};
    c.ap.ssid_len = snprintf((char *)c.ap.ssid, sizeof c.ap.ssid, "elrs-bridge");
    for (size_t i = 0; i < sizeof c.ap.password; i++) c.ap.password[i] = "0123456789abcdef"[random(16)];
    c.ap.channel = ESPNOW_CHANNEL;
    c.ap.authmode = WIFI_AUTH_WPA2_PSK;
    c.ap.ssid_hidden = 1;   // and no answers to the phones' scans
    c.ap.max_connection = 1;
    c.ap.beacon_interval = 10000;
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (e != ESP_OK) return e;
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);   // 20 MHz, as the station
    return esp_wifi_set_config(WIFI_IF_AP, &c);
}

// Answer frames to the race director's UID from now on (nullptr: no longer).
// useSendAddress() after it.
static void setRdAnswer(const uint8_t *uid)
{
    if (uid ? (rdAnswer || rdAnswerFailed) && sameUid(uid, rdAnswerUid) : !rdAnswer) return;
    waitSent(0, SEND_DRAIN_MS);
    esp_err_t e = ESP_FAIL;
    if (uid)
    {
        // Two interfaces can't have one MAC: the station off this UID first.
        if (macApplied && sameUid(uid, appliedMac)) setStationMac(ownMac);
        e = rdAnswer ? ESP_OK : startAccessPoint();
        if (e == ESP_OK) e = esp_wifi_set_mac(WIFI_IF_AP, uid);
        memcpy(rdAnswerUid, uid, 6);
        if (e == ESP_OK) Serial.println("[rd] answering for the race director all the time");
        else Serial.printf("[rd] no access point (0x%x): answering between the OSD only\n", (unsigned)e);
    }
    rdAnswer = e == ESP_OK;
    rdAnswerFailed = uid && !rdAnswer;
    if (!rdAnswer)
    {
        // The station is refused the MAC the access point had last, even with
        // the access point off: that one gets its own back first.
        uint8_t mac[6];
        if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) == ESP_OK) esp_wifi_set_mac(WIFI_IF_AP, mac);
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
        sendIf = WIFI_IF_STA;
    }
    esp_wifi_set_max_tx_power(84);
    reinitEspNow();
}

// Packets from now on come from sendAddress: the goggles only accept those
// from their UID. The race director's own goggles get theirs through the
// interface that has the RD's UID, the others through the station's.
static void useSendAddress()
{
    if (!isNonZero(sendAddress)) return;
    bool rd = rdAnswer && sameUid(sendAddress, rdAnswerUid);
    const uint8_t *mac = rd ? ownMac : sendAddress;
    wifi_interface_t ifx = rd ? WIFI_IF_AP : WIFI_IF_STA;
    // 同じ UID なら MAC 変更 + ESP-NOW 再初期化をスキップする（毎秒の
    // レースクロックで UID が変わらないときに loop() を止めないため）。
    if (macApplied && sameUid(mac, appliedMac) && ifx == sendIf) return;
    // The last pilot's packets first: on a busy channel some may still wait
    // for their turn, and they'd be lost.
    waitSent(0, SEND_DRAIN_MS);
    sendIf = ifx;
    bool ok = setStationMac(mac);
    if (!ok && rdAnswer)
    {
        // Not expected. But without its UID no goggles show anything: go
        // back to the station interface alone.
        setRdAnswer(nullptr);
        rdAnswerFailed = true;
        ok = setStationMac(sendAddress);
    }
    reinitEspNow();
    if (!ok)
    {
        // Nothing until the host names a pilot again, rather than this
        // pilot's OSD on the goggles of the last one.
        Serial.println("[uid] MAC not changed: burst dropped");
        memset(sendAddress, 0, sizeof sendAddress);
        return;
    }
    VLOG("[uid] set to [%d,%d,%d,%d,%d,%d]\n",
        sendAddress[0], sendAddress[1], sendAddress[2],
        sendAddress[3], sendAddress[4], sendAddress[5]);
}

// ── MSP packet handler (packets received from XIAO via UART) ─────────────────

static void handlePacketFromS3(mspPacket_t *pkt)
{
    switch (pkt->function)
    {
    case MSP_ELRS_SET_SEND_UID:
    {
        uint8_t mode = pkt->readByte();
        memset(sendAddress, 0, 6);
        if (mode == 0x01)
        {
            for (int i = 0; i < 6; i++) sendAddress[i] = pkt->readByte();
            sendAddress[0] &= ~0x01;  // clear multicast bit
        }
        else
        {
            memcpy(sendAddress, bindAddress, 6);
        }

        // The previous pilot's burst is complete: send it with its MAC.
        flushBurst();
        useSendAddress();
        break;
    }
    case MSP_BRIDGE_SET_LISTEN:
    {
        flushBurst();
        listenSet = pkt->payloadSize >= 6;
        for (int i = 0; i < 6 && listenSet; i++) listenUid[i] = pkt->readByte();
        listenUid[0] &= ~0x01;  // clear multicast bit: it becomes a MAC (setRdAnswer)
        updateSniff();
        setRdAnswer(listenSet ? listenUid : nullptr);
        useSendAddress();
        // Answer, so the host knows the filter is on (payload: 1 = on) and
        // what else this bridge can do.
        mspPacket_t resp;
        resp.reset();
        resp.makeResponse();
        resp.function = MSP_BRIDGE_SET_LISTEN;
        resp.addByte(listenSet ? 1 : 0);
        resp.addByte(BRIDGE_CAP_SYNC | (rdAnswer ? BRIDGE_CAP_RD_ANSWER : 0));
        sendToHost(resp);
        break;
    }
    case MSP_BRIDGE_SYNC:
    {
        flushBurst();
        waitSent(0, SEND_DRAIN_MS);
        mspPacket_t resp;
        resp.reset();
        resp.makeResponse();
        resp.function = MSP_BRIDGE_SYNC;
        resp.addByte(pkt->payloadSize >= 1 ? pkt->readByte() : 0);
        sendToHost(resp);
        break;
    }
    case MSP_BRIDGE_LINK_WATCH:
    {
        bool on = pkt->payloadSize >= 1 && pkt->readByte() == 1;
        linkWatchAt = millis();
        setLinkWatch(on);
        mspPacket_t resp;
        resp.reset();
        resp.makeResponse();
        resp.function = MSP_BRIDGE_LINK_WATCH;
        resp.addByte(on ? 1 : 0);
        sendToHost(resp);
        break;
    }
    default:
    {
        // Forward all other MSP packets via ESP-NOW to the backpack
        if (!isNonZero(sendAddress))
        {
            // Once a second at most: a line per dropped packet would hold up
            // loop() (the log port waits when nobody reads it).
            static uint32_t loggedAt = 0;
            if (!loggedAt || millis() - loggedAt >= 1000)
            {
                Serial.printf("[espnow] no peer yet, drop MSP 0x%04X\n", pkt->function);
                loggedAt = millis();
            }
            break;
        }
        MSP msp;
        uint8_t size = msp.getTotalPacketSize(pkt);
        if (size > MSP_MAX_FRAME) break;
        if (burstLen >= BURST_MAX) flushBurst();   // very long burst: send what we have
        BurstPkt &bp = burst[burstLen];
        if (!msp.convertToByteArray(pkt, bp.data)) break;
        bp.len = size;
        burstLen++;
        burstLastMs = millis();
        break;
    }
    }
}

// ── Arduino entry points ──────────────────────────────────────────────────────

void setup()
{
    Serial.begin(115200);
    // RX バッファを拡張（既定 256B）。ESP-NOW 再初期化などで loop() が
    // 一時的に止まっても、XIAO からの OSD バースト（1 ラップ 300B 超）を
    // 取りこぼさないようにする。XIAO 側と同じ対策。
    BRIDGE_SERIAL.setRxBufferSize(HOST_RX_BUF);
    BRIDGE_SERIAL.setTxBufferSize(HOST_TX_BUF);
    BRIDGE_SERIAL.begin(UART_BAUD, SERIAL_8N1, UART_RX_PIN, UART_TX_PIN);
    Serial.printf("[boot] ESP-NOW bridge (UART RX=GPIO%d TX=GPIO%d)\n", UART_RX_PIN, UART_TX_PIN);

    // WiFi in STA mode but NOT connected to any AP — ESP-NOW only
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    esp_read_mac(ownMac, ESP_MAC_WIFI_STA);
#if CONFIG_SOC_WIFI_SUPPORT_5G || CONFIG_IDF_TARGET_ESP32C5
    // Dual-band chips (ESP32-C5): 2.4 GHz only, as the backpacks.
    esp_wifi_set_band_mode(WIFI_BAND_MODE_2G_ONLY);
#endif
    esp_wifi_set_max_tx_power(84);  // 84 * 0.25 = 21 dBm (max for ESP32)
    esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
    Serial.printf("[wifi] channel fixed to %d\n", ESPNOW_CHANNEL);

    reinitEspNow();
    Serial.println("[boot] ready");
}

void loop()
{
    // UART → ESP-NOW: read MSP bytes from the host, parse, collect bursts
    while (BRIDGE_SERIAL.available())
    {
        uint8_t b = BRIDGE_SERIAL.read();
        if (mspFromS3.processReceivedByte(b))
        {
            mspPacket_t *pkt = mspFromS3.getReceivedPacket();
            handlePacketFromS3(pkt);
            mspFromS3.markPacketReceived();
            serviceHost();
        }
        if (mspFromS3.errors() != hostErrors)
        {
            // Bytes are missing (the buffer overflowed, a bad wire), maybe
            // the next pilot's SET_SEND_UID among them: what follows could
            // be for other goggles. What came before the gap goes out, the
            // rest waits until the host names a pilot again.
            hostErrors = mspFromS3.errors();
            flushBurst();
            memset(sendAddress, 0, sizeof sendAddress);
        }
    }

    serviceHost();

    // A host that never sends the closing SET_SEND_UID: the burst ends when
    // the UART goes quiet.
    if (burstLen && millis() - burstLastMs >= BURST_IDLE_MS) flushBurst();
}
