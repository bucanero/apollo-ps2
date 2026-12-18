/*
 * UDPFS client for the EE over lwIP sockets (see udpfs_client.h)
 *
 * Port of net_udpfs_client.c of the UDPFS Assault IOP module (Okeanos, AFL 2.0),
 * itself based on the UDPFS/UDPRDMA protocol of Neutrino (ps2max32, AFL 3.0).
 *
 * What changes from the IOP client: there is no SMAP FIFO, no receive handler
 * running in another thread and no Ethernet/IP/UDP framing of our own. lwIP
 * does all of that; a request is "send a datagram, then read datagrams until
 * the reply is complete". The protocol logic is the same, and so are the
 * fallbacks that were found necessary on real hardware and servers:
 *  - DISCOVERY/INFORM is needed even with a fixed server IP: the server's data
 *    socket has a random port, told only by the INFORM (its source port);
 *  - the first request of a session may have to be retried as seq 1 (the Go
 *    server takes a second "seq 0" for a duplicate);
 *  - NACK with the expected seq after an unanswered attempt, so the server
 *    resends the lost reply from its buffer;
 *  - resynchronization of the sequence numbers after a NACK from the server;
 *  - a DISCOVERY probe after two unanswered attempts (server restarted: new
 *    data port, new session).
 *
 * UDPRDMA header (little endian, no byte order conversion):
 *   base (2 bytes):  type:4 | seq_nr:12
 *   data (4 bytes):  seq_nr_ack:12 | flags:2 | hdr_word_count:4 | data_byte_count:14
 * followed by the app header (hdr_word_count * 4 bytes) and the data.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/time.h>

#ifdef UDPFS_HOST
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#define N_SOCKET     socket
#define N_BIND       bind
#define N_CLOSE      close
#define N_SENDTO     sendto
#define N_RECVFROM   recvfrom
#define N_SELECT     select
#define N_SETSOCKOPT setsockopt
#else
#include <kernel.h>
#include <ps2ip.h>
#define N_SOCKET     lwip_socket
#define N_BIND       lwip_bind
#define N_CLOSE      lwip_close
#define N_SENDTO     lwip_sendto
#define N_RECVFROM   lwip_recvfrom
#define N_SELECT     lwip_select
#define N_SETSOCKOPT lwip_setsockopt
#endif

#include "udpfs_client.h"

#ifdef UDPFS_LOG
#define DBG(...) printf("UDPFS: " __VA_ARGS__)
#else
#define DBG(...) do { } while (0)
#endif

/* ---------------------------------------------------------------- constants */

#define UDPRDMA_TYPE_DISCOVERY 0
#define UDPRDMA_TYPE_INFORM    1
#define UDPRDMA_TYPE_DATA      2

#define UDPRDMA_FLAG_ACK 0x1
#define UDPRDMA_FLAG_FIN 0x2

#define UDPRDMA_SVC_UDPFS 0xF5F5

/* Largest UDPRDMA payload of one packet. */
#define UDPFS_MAX_PAYLOAD 1408
#define HDR_LEN           6            /* base + data header */

#define UDPFS_MSG_OPEN_REQ      0x10
#define UDPFS_MSG_OPEN_REPLY    0x11
#define UDPFS_MSG_CLOSE_REQ     0x12
#define UDPFS_MSG_CLOSE_REPLY   0x13
#define UDPFS_MSG_WRITE_REQ     0x16
#define UDPFS_MSG_WRITE_DATA    0x17
#define UDPFS_MSG_WRITE_DONE    0x18
#define UDPFS_MSG_LSEEK_REQ     0x1A
#define UDPFS_MSG_LSEEK_REPLY   0x1B
#define UDPFS_MSG_DREAD_REQ     0x1C
#define UDPFS_MSG_DREAD_REPLY   0x1D
#define UDPFS_MSG_GETSTAT_REQ   0x1E
#define UDPFS_MSG_GETSTAT_REPLY 0x1F
#define UDPFS_MSG_MKDIR_REQ     0x20
#define UDPFS_MSG_REMOVE_REQ    0x22
#define UDPFS_MSG_RMDIR_REQ     0x24
#define UDPFS_MSG_RESULT_REPLY  0x26
#define UDPFS_MSG_BREAD_REQ     0x28

/* Timeouts of the FIRST attempt in ms; they double at every attempt (x1, x2,
 * x4, x8). The IOP client uses 15/100/100 ms: through NETMAN and lwIP on the
 * EE a round trip is slower, so these start higher. */
#ifndef UDPFS_TMO_FAST_MS
#define UDPFS_TMO_FAST_MS   50      /* CLOSE */
#endif
#ifndef UDPFS_TMO_META_MS
#define UDPFS_TMO_META_MS   250     /* OPEN, GETSTAT, LSEEK, DREAD, path ops, last write chunk */
#endif
#ifndef UDPFS_TMO_BREAD_MS
#define UDPFS_TMO_BREAD_MS  200     /* BREAD: inactivity */
#endif
#ifndef UDPFS_TMO_CHUNK_MS
#define UDPFS_TMO_CHUNK_MS  100     /* write chunk confirmed by a pure ACK */
#endif

#define UDPFS_RETRY_COUNT       4
#define UDPFS_FAIL_STREAK_MAX   3
#define UDPFS_DISC_RETRY_MS     5000    /* server never found: do not retry sooner */
#define UDPFS_REDISC_RETRY_MS   2000    /* known server that stopped answering */
#define UDPFS_PROBE_MS          450
#define UDPFS_BREAD_ACK_WINDOW  6       /* the server keeps at most 8 packets in flight */
#define UDPFS_MAX_SECTOR_READ   128     /* 512-byte sectors per BREAD_REQ (64 KB) */
#define UDPFS_MAX_WRITE_GROUP   32768
#define UDPFS_WR_FIRST_DATA     (UDPFS_MAX_PAYLOAD - 20)   /* WRITE_REQ 12 + chunk header 8 */
#define UDPFS_WR_NEXT_DATA      (UDPFS_MAX_PAYLOAD - 8)

/* ---------------------------------------------------------------- state */

static int      g_sock = -1;
static uint16_t g_local_port = UDPFS_PORT;
static uint16_t g_disc_port  = UDPFS_PORT;

static uint32_t g_server_ip = 0;        /* host order */
static int      g_server_fixed = 0;
static uint16_t g_data_port = 0;        /* from the INFORM; 0 = no session */

static int g_disc_waiting = 0;
static int g_discovered = 0;
static int g_disc_backoff = 0;
static uint32_t g_disc_retry_at = 0;
static int g_rediscover = 0;

static int      g_waiting_seq = -1;     /* seq of the pending request; -1 = none */
static int      g_reply_seq = -1;       /* seq_nr_ack of the last completed reply */
static int      g_nack_seq = -1;        /* client seq the server says it expects */
static int      g_ack_seq = -1;         /* seq_nr_ack of the last pure ACK (write chunks) */
static int      g_wait_ack = 0;         /* 1 = the request completes with a pure ACK */
static uint16_t g_rx_srv_seq = 0;       /* server seq of the reply, for our ACK */
static uint16_t g_srv_next_seq = 0;     /* next server seq expected (for a NACK) */
static uint16_t g_tx_seq = 0;           /* our outgoing seq counter */
static int      g_session_confirmed = 0;
static int      g_probing = 0;          /* sending the first, harmless request of a session */
static int      g_fail_streak = 0;

static uint8_t  g_rx_apphdr[40];
static uint32_t g_rx_apphdr_len;
static uint8_t  g_rx_data[4096];
static uint32_t g_rx_data_len;

/* multi-packet reply (BREAD) */
static uint8_t *g_bread_dst = NULL;
static uint32_t g_bread_size = 0;
static uint32_t g_bread_got = 0;
static int      g_bread_first = 0;
static uint16_t g_bread_next = 0;
static uint8_t  g_bread_win = 0;
static uint8_t  g_bread_nacked = 0;
static uint8_t  g_bread_dupcnt = 0;

static uint8_t  g_rxbuf[HDR_LEN + UDPFS_MAX_PAYLOAD + 64];
static uint8_t  g_txbuf[HDR_LEN + UDPFS_MAX_PAYLOAD + 4];

/* ---------------------------------------------------------------- helpers */

static uint32_t now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (uint32_t)tv.tv_sec * 1000u + (uint32_t)(tv.tv_usec / 1000);
}

uint32_t udpfs_client_ticks_ms(void)
{
    return now_ms();
}

static void put16(uint8_t *b, uint16_t v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *b, uint32_t v) { put16(b, (uint16_t)v); put16(b + 2, (uint16_t)(v >> 16)); }
static uint16_t get16(const uint8_t *b) { return (uint16_t)(b[0] | (b[1] << 8)); }
static uint32_t get32(const uint8_t *b) { return (uint32_t)get16(b) | ((uint32_t)get16(b + 2) << 16); }

static void put_hdr(uint8_t *b, int type, uint16_t seq, uint16_t ack, int flags, int hwc, int dbc)
{
    put16(b, (uint16_t)((type & 0xF) | ((seq & 0xFFF) << 4)));
    put32(b + 2, (uint32_t)(ack & 0xFFF) | ((uint32_t)(flags & 3) << 12) |
                 ((uint32_t)(hwc & 0xF) << 14) | ((uint32_t)(dbc & 0x3FFF) << 18));
}

/* Requests are serialized. */
#ifndef UDPFS_HOST
static int g_sema = -1;
static void lock_init(void)
{
    ee_sema_t s;

    if (g_sema >= 0)
        return;
    s.init_count = 1;
    s.max_count = 1;
    s.option = 0;
    g_sema = CreateSema(&s);
}
static int lock(void)
{
    if (g_sema < 0 || g_sock < 0)
        return -1;
    WaitSema(g_sema);
    return 0;
}
static void unlock(void) { SignalSema(g_sema); }
#else
static void lock_init(void) { }
static int lock(void) { return (g_sock < 0) ? -1 : 0; }
static void unlock(void) { }
#endif

static int sock_send(const void *buf, int len, uint32_t ip, uint16_t port)
{
    struct sockaddr_in to;

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(ip);
    return N_SENDTO(g_sock, buf, len, 0, (struct sockaddr *)&to, sizeof(to));
}

static void send_server(const void *buf, int len)
{
    sock_send(buf, len, g_server_ip, g_data_port);
}

/* One datagram, or 0 on timeout. */
static int recv_dgram(uint8_t *buf, int cap, uint32_t *ip, uint16_t *port, uint32_t timeout_ms)
{
    fd_set rf;
    struct timeval tv;
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    int n;

    FD_ZERO(&rf);
    FD_SET(g_sock, &rf);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    if (N_SELECT(g_sock + 1, &rf, NULL, NULL, &tv) <= 0)
        return 0;

    memset(&from, 0, sizeof(from));
    n = N_RECVFROM(g_sock, buf, cap, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0)
        return 0;
    *ip = ntohl(from.sin_addr.s_addr);
    *port = ntohs(from.sin_port);
    return n;
}

/* ACK (is_ack=1: seq_nr_ack = last server seq received) or NACK (is_ack=0:
 * seq_nr_ack = expected server seq). Does not consume an outgoing seq. */
static void send_ctl(uint16_t srv_seq, int is_ack)
{
    uint8_t p[HDR_LEN];

    put_hdr(p, UDPRDMA_TYPE_DATA, g_tx_seq, srv_seq, is_ack ? UDPRDMA_FLAG_ACK : 0, 0, 0);
    send_server(p, HDR_LEN);
}

static void bread_reset(void)
{
    g_bread_got = 0;
    g_bread_first = 0;
    g_bread_win = 0;
    g_bread_nacked = 0;
    g_bread_dupcnt = 0;
}

/* ---------------------------------------------------------------- receive */

/* One packet of a multi-packet reply (BREAD): the first has the RESULT_REPLY
 * app header, the others only data. Only the packet with the expected seq is
 * accepted: one further ahead (lost packet) gets ONE NACK, one further back
 * (retransmission) gets a cumulative ACK now and then. */
static void rx_bread(const uint8_t *pl, int avail, uint16_t seq, uint32_t dh, int seq_ack)
{
    uint32_t hdr_bytes = ((dh >> 14) & 0xF) * 4;
    uint32_t n = dh >> 18;
    uint32_t remaining;

    if (hdr_bytes > (uint32_t)avail)
        return;
    if (n > (uint32_t)avail - hdr_bytes)
        n = (uint32_t)avail - hdr_bytes;

    if (!g_bread_first) {
        if (hdr_bytes < 8) {
            /* the first packet of the reply did not arrive */
            if (!g_bread_nacked) {
                g_bread_nacked = 1;
                send_ctl(g_srv_next_seq, 0);
            }
            return;
        }
    } else {
        uint16_t diff = (uint16_t)((seq - g_bread_next) & 0xFFF);

        if (diff != 0) {
            if (diff < 2048) {
                if (!g_bread_nacked) {
                    g_bread_nacked = 1;
                    send_ctl(g_bread_next, 0);
                }
            } else if ((g_bread_dupcnt++ & 3) == 0) {
                /* the server is retransmitting because it did not see our
                 * window ACK: a cumulative ACK of the last received advances it */
                send_ctl((uint16_t)((g_bread_next - 1) & 0xFFF), 1);
            }
            return;
        }
    }

    if (hdr_bytes && !g_bread_first) {
        g_rx_apphdr_len = hdr_bytes > sizeof(g_rx_apphdr) ? sizeof(g_rx_apphdr) : hdr_bytes;
        memcpy(g_rx_apphdr, pl, g_rx_apphdr_len);
    }

    remaining = g_bread_size - g_bread_got;
    if (n > remaining)
        n = remaining;
    memcpy(g_bread_dst + g_bread_got, pl + hdr_bytes, n);

    g_bread_got += n;
    g_bread_next = (uint16_t)((seq + 1) & 0xFFF);
    g_bread_first = 1;
    g_bread_nacked = 0;
    g_bread_dupcnt = 0;

    if (((dh >> 12) & UDPRDMA_FLAG_FIN) || g_bread_got >= g_bread_size) {
        g_rx_srv_seq = seq;
        g_reply_seq = seq_ack;
        return;
    }

    if (++g_bread_win >= UDPFS_BREAD_ACK_WINDOW) {
        g_bread_win = 0;
        send_ctl(seq, 1);
    }
}

/* Discards everything that is not the expected reply: empty ACK/NACKs,
 * retransmissions of replies already received, packets whose seq_nr_ack
 * differs from the pending request, packets not from the data port. */
static void handle_packet(const uint8_t *p, int n, uint32_t ip, uint16_t port)
{
    uint16_t base, seq;
    uint32_t dh, hwc, dbc;
    int type, flags, seq_ack, avail;
    const uint8_t *pl;

    if (n < 2)
        return;
    base = get16(p);
    type = base & 0xF;
    seq = (uint16_t)(base >> 4);

    if (type == UDPRDMA_TYPE_INFORM) {
        /* The data port is the SOURCE port of the INFORM (the payload only has
         * service_id + reserved). Accepted while discovering (the first one),
         * or while there is no session at all (a late INFORM). */
        if (g_disc_waiting ? g_discovered : (g_data_port != 0))
            return;
        if (n < HDR_LEN || get16(p + 2) != UDPRDMA_SVC_UDPFS || port == 0)
            return;
        if (g_server_fixed && ip != g_server_ip)
            return;                         /* not the configured server */
        if (!g_server_fixed) {
            if (ip == 0)
                return;
            g_server_ip = ip;
        }
        g_data_port = port;
        g_discovered = 1;
        return;
    }

    if (type != UDPRDMA_TYPE_DATA || n < HDR_LEN)
        return;
    if (g_data_port == 0 || ip != g_server_ip || port != g_data_port)
        return;                             /* only from the server's endpoint */

    dh = get32(p + 2);
    seq_ack = (int)(dh & 0xFFF);
    flags = (int)((dh >> 12) & 3);
    hwc = (dh >> 14) & 0xF;
    dbc = dh >> 18;
    pl = p + HDR_LEN;
    avail = n - HDR_LEN;

    /* Pure ACK/NACK from the server (no payload) */
    if (hwc == 0 && dbc == 0) {
        if (g_waiting_seq >= 0 && g_data_port != 0 && port == g_data_port) {
            if (flags & UDPRDMA_FLAG_ACK)
                g_ack_seq = seq_ack;
            else
                g_nack_seq = seq_ack;       /* resynchronization is up to the waiter */
        }
        return;
    }

    /* The reply to a request carries the client's seq in seq_nr_ack. */
    if (g_waiting_seq < 0 || seq_ack != g_waiting_seq)
        return;
    if (g_reply_seq == seq_ack)
        return;                             /* retransmission of a completed reply */
    if (g_data_port == 0 || port != g_data_port)
        return;

    if (g_bread_dst != NULL) {
        rx_bread(pl, avail, seq, dh, seq_ack);
        return;
    }

    /* every other request: a single-packet reply (FIN) */
    if (!(flags & UDPRDMA_FLAG_FIN))
        return;
    if (hwc * 4 > (uint32_t)avail)
        return;
    if (dbc > (uint32_t)avail - hwc * 4)
        dbc = (uint32_t)avail - hwc * 4;

    g_rx_apphdr_len = hwc * 4;
    if (g_rx_apphdr_len > sizeof(g_rx_apphdr))
        g_rx_apphdr_len = sizeof(g_rx_apphdr);
    memcpy(g_rx_apphdr, pl, g_rx_apphdr_len);

    g_rx_data_len = dbc > sizeof(g_rx_data) ? (uint32_t)sizeof(g_rx_data) : dbc;
    memcpy(g_rx_data, pl + hwc * 4, g_rx_data_len);

    g_rx_srv_seq = seq;
    g_reply_seq = seq_ack;
}

/* Reads and handles one datagram; 0 on timeout. */
static int pump(uint32_t timeout_ms)
{
    uint32_t ip;
    uint16_t port;
    int n = recv_dgram(g_rxbuf, sizeof(g_rxbuf), &ip, &port, timeout_ms);

    if (n <= 0)
        return 0;
    handle_packet(g_rxbuf, n, ip, port);
    return 1;
}

/* Datagrams that arrived between two requests belong to nobody. */
static void drain(void)
{
    int guard = 64;

    g_waiting_seq = -1;
    while (guard-- > 0 && pump(0))
        ;
}

/* ---------------------------------------------------------------- discovery */

static int discover(uint32_t timeout_ms)
{
    static const uint8_t w_boot[] = {1, 1, 2, 4, 6, 6};
    static const uint8_t w_even[] = {1, 1, 1};
    int boot = (timeout_ms >= 3000);
    const uint8_t *w = boot ? w_boot : w_even;
    int ntries = boot ? (int)sizeof(w_boot) : (int)sizeof(w_even);
    uint32_t wsum = boot ? 20 : 3;
    uint8_t pkt[HDR_LEN];
    int tries;

    if (g_sock < 0)
        return -1;

    g_discovered = 0;
    g_disc_waiting = 1;

    for (tries = 0; tries < ntries && !g_discovered; tries++) {
        uint32_t per_try = timeout_ms / wsum * w[tries];
        uint32_t end;

        if (per_try < 50)
            per_try = 50;

        put_hdr(pkt, UDPRDMA_TYPE_DISCOVERY, 0, 0, 0, 0, 0);
        put16(pkt + 2, UDPRDMA_SVC_UDPFS);          /* service_id */
        put16(pkt + 4, 0);                          /* reserved */
        /* fixed IP: DISCOVERY directed at the server; otherwise broadcast */
        sock_send(pkt, HDR_LEN, g_server_fixed ? g_server_ip : 0xFFFFFFFFu, g_disc_port);

        end = now_ms() + per_try;
        while (!g_discovered) {
            int32_t left = (int32_t)(end - now_ms());

            if (left <= 0)
                break;
            pump((uint32_t)left);
        }
    }

    g_disc_waiting = 0;
    DBG("discovery %s (server %u.%u.%u.%u port %u)\n", g_discovered ? "ok" : "failed",
        (unsigned)(g_server_ip >> 24), (unsigned)((g_server_ip >> 16) & 255),
        (unsigned)((g_server_ip >> 8) & 255), (unsigned)(g_server_ip & 255), (unsigned)g_data_port);
    return g_discovered ? 0 : -1;
}

static void new_session(void)
{
    g_session_confirmed = 0;
    g_srv_next_seq = 0;
    g_tx_seq = 0;
    g_fail_streak = 0;
    bread_reset();
}

void udpfs_client_set_server_ip(uint32_t ip)
{
    g_server_ip = ip;
    g_server_fixed = (ip != 0);
}

#ifdef UDPFS_HOST
void udpfs_client_test_ports(uint16_t local_port, uint16_t disc_port)
{
    g_local_port = local_port;
    g_disc_port = disc_port;
}
#endif

int udpfs_client_init(void)
{
    struct sockaddr_in a;
    int one = 1;

    if (g_sock >= 0)
        udpfs_client_shutdown();

    lock_init();

    g_sock = N_SOCKET(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0)
        return -1;

    N_SETSOCKOPT(g_sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
#ifdef UDPFS_HOST
    N_SETSOCKOPT(g_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(g_local_port);
    a.sin_addr.s_addr = htonl(0);
    if (N_BIND(g_sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
        N_CLOSE(g_sock);
        g_sock = -1;
        return -1;
    }

    g_data_port = 0;
    new_session();
    g_tx_seq = 0;
    g_disc_backoff = 0;
    g_rediscover = 0;

    if (discover(3000) != 0) {
        g_disc_backoff = 1;
        g_disc_retry_at = now_ms() + UDPFS_DISC_RETRY_MS;
        return -1;
    }
    return 0;
}

void udpfs_client_shutdown(void)
{
    if (g_sock >= 0)
        N_CLOSE(g_sock);
    g_sock = -1;
    g_data_port = 0;
}

int udpfs_client_is_ready(void)
{
    return g_sock >= 0 && g_data_port != 0;
}

uint32_t udpfs_client_server_ip(void)
{
    return g_server_ip;
}

/* ---------------------------------------------------------------- request */

#define WAIT_TIMEOUT 0
#define WAIT_REPLY   1
#define WAIT_RESYNC  2

/* Waits for the reply to request 'seq', or for a NACK saying the server
 * expects a different seq. A BREAD timeout is one of inactivity. */
static int wait_reply(int seq, uint32_t timeout_ms)
{
    uint32_t last_got = g_bread_got;
    uint32_t end = now_ms() + timeout_ms;

    for (;;) {
        int32_t left;

        if ((g_wait_ack ? g_ack_seq : g_reply_seq) == seq)
            return WAIT_REPLY;
        if (g_nack_seq >= 0 && g_nack_seq != seq)
            return WAIT_RESYNC;

        if (g_bread_dst != NULL && g_bread_got != last_got) {
            last_got = g_bread_got;
            end = now_ms() + timeout_ms;
        }

        left = (int32_t)(end - now_ms());
        if (left <= 0)
            break;
        pump((uint32_t)left);
    }
    return ((g_wait_ack ? g_ack_seq : g_reply_seq) == seq) ? WAIT_REPLY : WAIT_TIMEOUT;
}

/* Sends 'payload' as a DATA packet with FIN and waits for the reply (left in
 * g_rx_*, or in the BREAD destination). 'timeout_ms' is the timeout of the
 * first attempt. Returns 0 if the reply arrived, -1 otherwise. */
static int send_and_wait(const void *payload, uint16_t payload_len, uint32_t timeout_ms)
{
    uint16_t this_seq;
    int total, padded;
    int attempt, max_attempts, got = 0, resynced = 0, probed = 0;

    if (g_sock < 0 || payload_len > UDPFS_MAX_PAYLOAD)
        return -1;

    /* Lazy discovery: the server was not there before, or stopped answering. */
    if (g_data_port == 0) {
        if (g_disc_backoff && (int32_t)(now_ms() - g_disc_retry_at) < 0)
            return -1;
        if (discover(1000) != 0 || g_data_port == 0) {
            g_disc_backoff = 1;
            g_disc_retry_at = now_ms() + (g_rediscover ? UDPFS_REDISC_RETRY_MS : UDPFS_DISC_RETRY_MS);
            return -1;
        }
        g_disc_backoff = 0;
        g_rediscover = 0;
        new_session();
    }

    /* A new session starts with a harmless request (GETSTAT "/"). The server may
     * take our first seq 0 for a duplicate of an old session's, so that request
     * can be sent twice (as seq 0, then seq 1): this way it can never be one that
     * changes anything on the server (OPEN, WRITE...). */
    if (!g_session_confirmed && !g_probing) {
        static const uint8_t probe[6] = { UDPFS_MSG_GETSTAT_REQ, 0, 0, 0, '/', 0 };
        uint8_t *saved_dst = g_bread_dst;
        int saved_wait = g_wait_ack, pr;

        g_bread_dst = NULL;
        g_wait_ack = 0;
        g_probing = 1;
        pr = send_and_wait(probe, sizeof(probe), UDPFS_TMO_META_MS);
        g_probing = 0;
        g_bread_dst = saved_dst;
        g_wait_ack = saved_wait;
        if (pr != 0)
            return -1;
    }

    drain();

    this_seq = g_tx_seq;
    g_tx_seq = (uint16_t)((g_tx_seq + 1) & 0xFFF);

    memset(g_txbuf, 0, sizeof(g_txbuf));
    put_hdr(g_txbuf, UDPRDMA_TYPE_DATA, this_seq, 0, UDPRDMA_FLAG_FIN, 0, payload_len);
    memcpy(g_txbuf + HDR_LEN, payload, payload_len);
    total = HDR_LEN + payload_len;
    padded = (total + 3) & ~3;

    /* With the server not answering for a while, one attempt per request keeps
     * the cost of a failure bounded. */
    max_attempts = (g_fail_streak >= UDPFS_FAIL_STREAK_MAX) ? 1 : UDPFS_RETRY_COUNT;

    g_reply_seq = -1;
    g_ack_seq = -1;
    g_nack_seq = -1;
    g_waiting_seq = this_seq;

    for (attempt = 0; attempt < max_attempts; attempt++) {
        int r;

        /* Server restart probe: two attempts without an answer may mean a new
         * data port. A short DISCOVERY: same port = only packet loss, carry
         * on; different port = new session (seq 0), start over. */
        if (attempt == 2 && !probed && g_data_port != 0) {
            uint16_t old_port = g_data_port;

            probed = 1;
            if (discover(UDPFS_PROBE_MS) == 0 && g_data_port != old_port) {
                DBG("server restarted (port %u -> %u), new session\n", (unsigned)old_port, (unsigned)g_data_port);
                new_session();
                g_waiting_seq = -1;
                return send_and_wait(payload, payload_len, timeout_ms);     /* probes the new session first */
            }
        }

        /* First request of a session without any answer: the server may have
         * already seen ONE packet with seq 0 of a previous session and takes
         * our new seq 0 for a duplicate. Retry as seq 1, which it accepts in
         * that case (the requests are idempotent). */
        if (attempt == 1 && this_seq == 0 && g_probing && !g_session_confirmed && !resynced) {
            this_seq = 1;
            g_tx_seq = 2;
            put_hdr(g_txbuf, UDPRDMA_TYPE_DATA, this_seq, 0, UDPRDMA_FLAG_FIN, 0, payload_len);
            g_reply_seq = -1;
            g_ack_seq = -1;
            g_waiting_seq = this_seq;
        }

        /* After an unanswered attempt, a NACK with the expected server seq: if
         * it was the REPLY that got lost, the server resends it right away. */
        if (attempt > 0)
            send_ctl((g_bread_dst != NULL && g_bread_first) ? g_bread_next : g_srv_next_seq, 0);

        send_server(g_txbuf, padded);

        r = wait_reply(this_seq, timeout_ms << attempt);
        if (r == WAIT_REPLY) {
            got = 1;
            break;
        }

        if (r == WAIT_RESYNC) {
            int expected = g_nack_seq;

            g_nack_seq = -1;
            if (!resynced) {
                /* The server never received one or more previous requests
                 * (cable unplugged: their seq was consumed anyway) and expects
                 * a lower seq: resume from it and resend right away (this does
                 * not consume an attempt). */
                this_seq = (uint16_t)expected;
                g_tx_seq = (uint16_t)((this_seq + 1) & 0xFFF);
                put_hdr(g_txbuf, UDPRDMA_TYPE_DATA, this_seq, 0, UDPRDMA_FLAG_FIN, 0, payload_len);
                bread_reset();
                g_reply_seq = -1;
                g_ack_seq = -1;
                g_waiting_seq = this_seq;
                resynced = 1;
                attempt--;
            }
        }
    }

    g_waiting_seq = -1;

    if (!got && (g_wait_ack ? g_ack_seq : g_reply_seq) == (int)this_seq)
        got = 1;                            /* arrived at the last moment */

    if (!got) {
        if (g_fail_streak < 1000)
            g_fail_streak++;
        /* Two requests in a row without an answer: the server may have been
         * restarted or moved. Forget the port: the next request redoes the
         * discovery. */
        if (g_fail_streak >= 2 && g_data_port != 0) {
            g_data_port = 0;
            g_disc_backoff = 0;
            g_rediscover = 1;
        }
        DBG("request seq %d failed\n", (int)this_seq);
        return -1;
    }
    g_fail_streak = 0;
    g_session_confirmed = 1;

    if (g_wait_ack)
        return 0;           /* a pure ACK carries no server seq to acknowledge */

    /* The server numbers its own packets independently. */
    g_srv_next_seq = (uint16_t)((g_rx_srv_seq + 1) & 0xFFF);

    /* Final ACK for the received reply (seq_nr_ack = the SERVER's seq). */
    send_ctl(g_rx_srv_seq, 1);
    return 0;
}

/* ---------------------------------------------------------------- operations */

/* Public wrappers serialize through lock(); the *_nl versions share static
 * buffers (g_tx*, g_rx_*). */

static int open_ex_nl(const char *path, int flags, int is_dir, udpfs_stat_t *st)
{
    static uint8_t buf[8 + UDPFS_MAX_PATH];
    size_t pl = strlen(path);
    const uint8_t *r;
    int32_t handle;

    if (pl >= UDPFS_MAX_PATH)
        return UDPFS_E_NET;

    memset(buf, 0, 8);
    buf[0] = UDPFS_MSG_OPEN_REQ;
    buf[1] = is_dir ? 1 : 0;
    put16(buf + 2, (uint16_t)flags);
    put32(buf + 4, 0);
    memcpy(buf + 8, path, pl + 1);

    if (send_and_wait(buf, (uint16_t)(8 + pl + 1), UDPFS_TMO_META_MS) != 0)
        return UDPFS_E_NET;

    /* OPEN_REPLY (36 bytes): as app header, or as data */
    if (g_rx_apphdr_len >= 36)
        r = g_rx_apphdr;
    else if (g_rx_data_len >= 36)
        r = g_rx_data;
    else
        return UDPFS_E_NET;

    if (r[0] != UDPFS_MSG_OPEN_REPLY)
        return UDPFS_E_NET;
    handle = (int32_t)get32(r + 4);
    if (handle < 0)
        return handle;                      /* -errno from the server */

    if (st) {
        memset(st, 0, sizeof(*st));
        st->mode = get32(r + 8);
        st->size = get32(r + 12);
        st->hisize = get32(r + 16);
        memcpy(st->ctime, r + 20, 8);
        memcpy(st->mtime, r + 28, 8);
    }
    return handle;
}

static int bread_nl(int handle, uint32_t sector, uint32_t count, void *buffer)
{
    uint8_t *dst = (uint8_t *)buffer;
    uint32_t total = 0;

    while (count > 0) {
        uint32_t chunk = count > UDPFS_MAX_SECTOR_READ ? UDPFS_MAX_SECTOR_READ : count;
        uint32_t bytes = chunk * 512;
        uint8_t req[16];
        uint32_t n;
        int r;

        memset(req, 0, sizeof(req));
        req[0] = UDPFS_MSG_BREAD_REQ;
        put16(req + 2, (uint16_t)chunk);
        put32(req + 4, (uint32_t)handle);
        put32(req + 8, sector);
        put32(req + 12, 0);

        bread_reset();
        g_bread_size = bytes;
        g_bread_dst = dst;

        r = send_and_wait(req, sizeof(req), UDPFS_TMO_BREAD_MS);

        g_bread_dst = NULL;
        if (r != 0)
            return total > 0 ? (int)total : -1;

        if (g_rx_apphdr_len < 8)
            return total > 0 ? (int)total : -1;
        if (g_rx_apphdr[0] != UDPFS_MSG_RESULT_REPLY || (int32_t)get32(g_rx_apphdr + 4) < 0)
            return total > 0 ? (int)total : -2;     /* error from the server (e.g. invalid handle) */

        n = get32(g_rx_apphdr + 4);
        if (n > g_bread_got)
            n = g_bread_got;
        total += n;
        if (n < bytes)
            break;                                  /* end of file */

        dst += bytes;
        sector += chunk;
        count -= chunk;
    }
    return (int)total;
}

static int close_nl(int handle)
{
    uint8_t req[8];

    memset(req, 0, sizeof(req));
    req[0] = UDPFS_MSG_CLOSE_REQ;
    put32(req + 4, (uint32_t)handle);

    /* UDPFS_E_NET, not -1: -1 is a valid -errno from the server (-EPERM) */
    if (send_and_wait(req, sizeof(req), UDPFS_TMO_FAST_MS) != 0)
        return UDPFS_E_NET;
    if (g_rx_data_len < 8 || g_rx_data[0] != UDPFS_MSG_CLOSE_REPLY)
        return UDPFS_E_NET;
    return ((int32_t)get32(g_rx_data + 4) < 0) ? (int32_t)get32(g_rx_data + 4) : 0;
}

static int getstat_nl(const char *path, udpfs_stat_t *st)
{
    static uint8_t buf[4 + UDPFS_MAX_PATH];
    size_t pl = strlen(path);
    const uint8_t *r;

    if (pl >= UDPFS_MAX_PATH)
        return UDPFS_E_NET;

    memset(buf, 0, 4);
    buf[0] = UDPFS_MSG_GETSTAT_REQ;
    memcpy(buf + 4, path, pl + 1);

    if (send_and_wait(buf, (uint16_t)(4 + pl + 1), UDPFS_TMO_META_MS) != 0)
        return UDPFS_E_NET;

    /* GETSTAT_REPLY, 48 bytes, as data: result @4, mode @8, attr @12, size @16,
     * hisize @20, ctime @24, atime @32, mtime @40 */
    if (g_rx_data_len < 48 || g_rx_data[0] != UDPFS_MSG_GETSTAT_REPLY)
        return UDPFS_E_NET;
    r = g_rx_data;
    if ((int32_t)get32(r + 4) < 0)
        return (int32_t)get32(r + 4);

    memset(st, 0, sizeof(*st));
    st->mode = get32(r + 8);
    st->attr = get32(r + 12);
    st->size = get32(r + 16);
    st->hisize = get32(r + 20);
    memcpy(st->ctime, r + 24, 8);
    memcpy(st->atime, r + 32, 8);
    memcpy(st->mtime, r + 40, 8);
    return 0;
}

static int dread_nl(int handle, char *name, int name_size, udpfs_stat_t *st)
{
    uint8_t req[8];
    const uint8_t *r;
    int32_t result;
    uint32_t name_len;

    memset(req, 0, sizeof(req));
    req[0] = UDPFS_MSG_DREAD_REQ;
    put32(req + 4, (uint32_t)handle);

    if (send_and_wait(req, sizeof(req), UDPFS_TMO_META_MS) != 0)
        return UDPFS_E_NET;
    if (g_rx_data_len < 48 || g_rx_data[0] != UDPFS_MSG_DREAD_REPLY)
        return UDPFS_E_NET;

    r = g_rx_data;
    result = (int32_t)get32(r + 4);
    if (result <= 0)
        return result;

    name_len = get16(r + 2);
    if (48 + name_len > g_rx_data_len || (int)name_len >= name_size)
        return UDPFS_E_NET;
    memcpy(name, r + 48, name_len);
    name[name_len] = 0;

    memset(st, 0, sizeof(*st));
    st->mode = get32(r + 8);
    st->attr = get32(r + 12);
    st->size = get32(r + 16);
    st->hisize = get32(r + 20);
    memcpy(st->ctime, r + 24, 8);
    memcpy(st->atime, r + 32, 8);
    memcpy(st->mtime, r + 40, 8);
    return 1;
}

static int lseek_nl(int handle, int64_t offset, int whence, uint64_t *pos)
{
    uint8_t req[16];
    uint32_t lo, hi;

    memset(req, 0, sizeof(req));
    req[0] = UDPFS_MSG_LSEEK_REQ;
    req[1] = (uint8_t)whence;
    put32(req + 4, (uint32_t)handle);
    put32(req + 8, (uint32_t)(uint64_t)offset);
    put32(req + 12, (uint32_t)((uint64_t)offset >> 32));

    if (send_and_wait(req, sizeof(req), UDPFS_TMO_META_MS) != 0)
        return UDPFS_E_NET;
    if (g_rx_data_len < 12 || g_rx_data[0] != UDPFS_MSG_LSEEK_REPLY)
        return UDPFS_E_NET;

    lo = get32(g_rx_data + 4);
    hi = get32(g_rx_data + 8);
    if (hi == 0xFFFFFFFFu)
        return -1;                          /* the server sends position -1 */
    if (pos)
        *pos = ((uint64_t)hi << 32) | lo;
    return 0;
}

/* One WRITE (WRITE_REQ with the first chunk inline, then WRITE_DATA chunks) of
 * at most UDPFS_MAX_WRITE_GROUP bytes, at the server cursor. Every chunk but the
 * last is confirmed by a pure ACK, the last by WRITE_DONE (the server buffers
 * the chunks and writes once complete). */
static int write_group_nl(int handle, const uint8_t *data, uint32_t size)
{
    static uint8_t buf[UDPFS_MAX_PAYLOAD];
    uint32_t first = size < UDPFS_WR_FIRST_DATA ? size : UDPFS_WR_FIRST_DATA;
    uint32_t rest = size - first;
    uint32_t nchunks = 1 + (rest + UDPFS_WR_NEXT_DATA - 1) / UDPFS_WR_NEXT_DATA;
    uint32_t i, off = 0;
    int r;

    for (i = 0; i < nchunks; i++) {
        uint32_t n = (i == 0) ? first : ((size - off) < UDPFS_WR_NEXT_DATA ? (size - off) : UDPFS_WR_NEXT_DATA);
        int last = (i == nchunks - 1);
        uint32_t len;

        if (i == 0) {
            memset(buf, 0, 20);
            buf[0] = UDPFS_MSG_WRITE_REQ;
            put32(buf + 4, (uint32_t)handle);
            put32(buf + 8, size);
            buf[12] = UDPFS_MSG_WRITE_DATA;
            put16(buf + 14, (uint16_t)i);
            put16(buf + 16, (uint16_t)n);
            put16(buf + 18, (uint16_t)nchunks);
            memcpy(buf + 20, data + off, n);
            len = 20 + n;
        } else {
            memset(buf, 0, 8);
            buf[0] = UDPFS_MSG_WRITE_DATA;
            put16(buf + 2, (uint16_t)i);
            put16(buf + 4, (uint16_t)n);
            put16(buf + 6, (uint16_t)nchunks);
            memcpy(buf + 8, data + off, n);
            len = 8 + n;
        }

        g_wait_ack = !last;
        r = send_and_wait(buf, (uint16_t)len, last ? UDPFS_TMO_META_MS : UDPFS_TMO_CHUNK_MS);
        g_wait_ack = 0;
        if (r != 0)
            return UDPFS_E_NET;
        off += n;
    }

    if (g_rx_data_len < 8 || g_rx_data[0] != UDPFS_MSG_WRITE_DONE)
        return UDPFS_E_NET;
    return (int32_t)get32(g_rx_data + 4);
}

static int write_nl(int handle, const void *data, uint32_t size)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t done = 0;

    while (done < size) {
        uint32_t g = size - done;
        int r;

        if (g > UDPFS_MAX_WRITE_GROUP)
            g = UDPFS_MAX_WRITE_GROUP;
        r = write_group_nl(handle, p + done, g);
        if (r < 0)
            return done > 0 ? (int)done : r;
        done += (uint32_t)r;
        if ((uint32_t)r < g)
            break;
    }
    return (int)done;
}

static int pathop_nl(uint8_t type, const char *path)
{
    static uint8_t buf[4 + UDPFS_MAX_PATH];
    size_t pl = strlen(path);

    if (pl >= UDPFS_MAX_PATH)
        return UDPFS_E_NET;
    memset(buf, 0, 4);
    buf[0] = type;
    memcpy(buf + 4, path, pl + 1);

    if (send_and_wait(buf, (uint16_t)(4 + pl + 1), UDPFS_TMO_META_MS) != 0)
        return UDPFS_E_NET;
    if (g_rx_data_len < 8 || g_rx_data[0] != UDPFS_MSG_RESULT_REPLY)
        return UDPFS_E_NET;
    return (int32_t)get32(g_rx_data + 4);
}

/* ---------------------------------------------------------------- public */

#define WRAP(ret_t, fail, call)         \
    ret_t res;                          \
    if (lock() != 0)                    \
        return (fail);                  \
    res = (call);                       \
    unlock();                           \
    return res

int udpfs_client_getstat(const char *path, udpfs_stat_t *st)
{
    WRAP(int, UDPFS_E_NET, getstat_nl(path, st));
}

int udpfs_client_open_ex(const char *path, int flags, int is_dir, udpfs_stat_t *st)
{
    WRAP(int, UDPFS_E_NET, open_ex_nl(path, flags, is_dir, st));
}

int udpfs_client_bread(int handle, uint32_t sector, uint32_t count, void *buffer)
{
    WRAP(int, -1, bread_nl(handle, sector, count, buffer));
}

int udpfs_client_dread(int handle, char *name, int name_size, udpfs_stat_t *st)
{
    WRAP(int, UDPFS_E_NET, dread_nl(handle, name, name_size, st));
}

int udpfs_client_lseek(int handle, int64_t offset, int whence, uint64_t *pos)
{
    WRAP(int, UDPFS_E_NET, lseek_nl(handle, offset, whence, pos));
}

int udpfs_client_write(int handle, const void *data, uint32_t size)
{
    WRAP(int, UDPFS_E_NET, write_nl(handle, data, size));
}

int udpfs_client_mkdir(const char *path)
{
    WRAP(int, UDPFS_E_NET, pathop_nl(UDPFS_MSG_MKDIR_REQ, path));
}

int udpfs_client_remove(const char *path)
{
    WRAP(int, UDPFS_E_NET, pathop_nl(UDPFS_MSG_REMOVE_REQ, path));
}

int udpfs_client_rmdir(const char *path)
{
    WRAP(int, UDPFS_E_NET, pathop_nl(UDPFS_MSG_RMDIR_REQ, path));
}

int udpfs_client_close(int handle)
{
    WRAP(int, UDPFS_E_NET, close_nl(handle));
}
