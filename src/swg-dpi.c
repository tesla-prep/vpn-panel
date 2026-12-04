#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netfilter.h>
#include <libnetfilter_queue/libnetfilter_queue.h>
#include <ndpi/ndpi_api.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#define FLOW_SLOTS 8192
#define PROBE_PACKETS 16
#define PROBE_BYTES 4096
#define PENDING_PACKETS 8
#define PENDING_TOTAL 512
#define PENDING_MS 400
#define FLOW_IDLE_MS 10000

enum verdict { PENDING, ALLOW, UNKNOWN, TORRENT, PROBED, INVALID };

struct packet {
    uint32_t src, dst, seq;
    uint16_t sport, dport, size, offset;
    uint8_t proto, flags;
};

struct queued {
    uint32_t id, mark;
};

struct flow {
    struct packet key;
    struct ndpi_flow_struct *dpi;
    uint64_t seen, deadline;
    unsigned packets, prefix_size, held;
    uint32_t seq;
    enum verdict classified;
    struct queued pending[PENDING_PACKETS];
    unsigned char prefix[PROBE_BYTES];
};

struct engine {
    struct ndpi_detection_module_struct *dpi;
    struct nfq_q_handle *queue;
    struct flow *slots[FLOW_SLOTS];
    uint32_t allow_mark, torrent_mark, unknown_mark, probed_mark;
    unsigned held;
    int strict;
};

static const char bt_handshake[] = "\x13" "BitTorrent protocol";

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint16_t u16(const unsigned char *p)
{
    return (uint16_t)p[0] << 8 | p[1];
}

static uint32_t u32(const unsigned char *p)
{
    return (uint32_t)u16(p) << 16 | u16(p + 2);
}

static int parse_ipv4(const unsigned char *data, size_t length, struct packet *p)
{
    if (length < 20 || data[0] >> 4 != 4 || (u16(data + 6) & 0x3fff))
        return 0;
    size_t ihl = (data[0] & 15) * 4;
    size_t total = u16(data + 2);
    if (ihl < 20 || total > length || ihl + 8 > total)
        return 0;
    const unsigned char *transport = data + ihl;
    size_t header = 8;
    p->proto = data[9];
    if (p->proto == IPPROTO_TCP) {
        if (ihl + 20 > total)
            return 0;
        header = (transport[12] >> 4) * 4;
        if (header < 20 || ihl + header > total)
            return 0;
        p->flags = transport[13];
        p->seq = u32(transport + 4) + !!(p->flags & 2);
    } else if (p->proto != IPPROTO_UDP || u16(transport + 4) != total - ihl) {
        return 0;
    }
    p->src = u32(data + 12);
    p->dst = u32(data + 16);
    p->sport = u16(transport);
    p->dport = u16(transport + 2);
    p->size = total;
    p->offset = ihl + header;
    return 1;
}

static uint32_t result_mark(const struct engine *e, enum verdict verdict)
{
    if (verdict == TORRENT)
        return e->torrent_mark;
    if (verdict == UNKNOWN || verdict == INVALID)
        return e->unknown_mark;
    if (verdict == PROBED)
        return e->probed_mark;
    return verdict == ALLOW ? e->allow_mark : 0;
}

static void release(struct engine *e, struct flow *f, enum verdict verdict)
{
    uint32_t mark = result_mark(e, verdict);
    for (unsigned i = 0; i < f->held; ++i)
        nfq_set_verdict2(e->queue, f->pending[i].id, NF_ACCEPT, f->pending[i].mark | mark, 0, NULL);
    e->held -= f->held;
    f->held = 0;
}

static void retire(struct engine *e, struct flow *f)
{
    release(e, f, UNKNOWN);
    if (f->dpi)
        ndpi_free_flow(f->dpi);
    free(f);
}

static void expire(struct engine *e, uint64_t now)
{
    for (unsigned i = 0; i < FLOW_SLOTS; ++i) {
        struct flow *f = e->slots[i];
        if (!f)
            continue;
        if (now - f->seen >= FLOW_IDLE_MS) {
            retire(e, f);
            e->slots[i] = NULL;
        } else if (f->held && now >= f->deadline) {
            release(e, f, UNKNOWN);
        }
    }
}

static struct flow **flow_slot(struct engine *e, const struct packet *p, uint64_t now)
{
    uint32_t hash = p->src * 0x45d9f3bU ^ p->dst * 0x27d4eb2dU ^
                    ((uint32_t)p->sport << 16 | p->dport) * 0x9e3779b1U ^ p->proto;
    hash ^= hash >> 16;
    struct flow **slot = &e->slots[hash % FLOW_SLOTS];
    struct flow *f = *slot;
    if (f && (f->key.src != p->src || f->key.dst != p->dst || f->key.sport != p->sport ||
              f->key.dport != p->dport || f->key.proto != p->proto ||
              (p->flags & 2) || now - f->seen >= FLOW_IDLE_MS)) {
        retire(e, f);
        *slot = NULL;
    }
    return slot;
}

static int bittorrent_udp(const unsigned char *data, size_t size)
{
    static const unsigned char tracker_id[] = {0, 0, 4, 0x17, 0x27, 0x10, 0x19, 0x80};
    if (size == 16 && !memcmp(data, tracker_id, sizeof(tracker_id)) && !u32(data + 8))
        return 1;
    if (size > 31 && data[size - 1] == 'e' &&
        (!memcmp(data, "d1:ad2:id20:", 11) || !memcmp(data, "d1:rd2:id20:", 11)))
        return 1;
    if (size == 20 && data[0] == 0x41 && !data[1] && !u32(data + 8) &&
        u16(data + 16) == 1 && !u16(data + 18))
        return 1;
    return size >= 20 + sizeof(bt_handshake) - 1 && (data[0] & 15) == 1 && !data[1] &&
           !memcmp(data + 20, bt_handshake, sizeof(bt_handshake) - 1);
}

static int query_has(const unsigned char *query, size_t size, const char *name)
{
    size_t nlen = strlen(name);
    for (size_t i = 0; i + nlen < size; ++i)
        if ((query[i] == '?' || query[i] == '&') && !memcmp(query + i + 1, name, nlen))
            return 1;
    return 0;
}

static enum verdict http_request(const unsigned char *data, size_t size)
{
    static const char *methods[] = {"GET ", "POST ", "PUT ", "PATCH ", "HEAD ", "DELETE ",
                                    "OPTIONS ", "TRACE ", "CONNECT "};
    for (size_t i = 0; i < sizeof(methods) / sizeof(*methods); ++i) {
        size_t method_len = strlen(methods[i]);
        if (memcmp(data, methods[i], size < method_len ? size : method_len))
            continue;
        if (size <= method_len)
            return PENDING;
        const unsigned char *target = data + method_len;
        const unsigned char *end = memchr(target, ' ', size - method_len);
        if (!end)
            return PENDING;
        size_t path_len = end - target;
        size_t remaining = data + size - end;
        if (remaining < 11)
            return PENDING;
        if (!path_len || memcmp(end, " HTTP/1.", 8) ||
            (end[8] != '0' && end[8] != '1') || end[9] != '\r' || end[10] != '\n')
            return UNKNOWN;
        if (query_has(target, path_len, "info_hash=") &&
            (query_has(target, path_len, "peer_id=") || memmem(target, path_len, "scrape", 6) ||
             memmem(target, path_len, "webseed", 7)))
            return TORRENT;
        return ALLOW;
    }
    if (size >= 24 && !memcmp(data, "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", 24))
        return ALLOW;
    return UNKNOWN;
}

static int tls_client_hello(const unsigned char *data, size_t size)
{
    if (size < 44 || data[0] != 22 || data[1] != 3 || data[2] > 4 || data[5] != 1 || data[9] != 3)
        return 0;
    size_t record = u16(data + 3);
    size_t hello = (size_t)data[6] << 16 | u16(data + 7);
    size_t session_id = data[43];
    if (record > 16384 || hello < 41 || hello + 4 > record || size < 5 + record ||
        session_id > 32 || size < 47 + session_id)
        return 0;
    size_t cipher_len_offset = 44 + session_id;
    size_t cipher_len = u16(data + cipher_len_offset);
    size_t compression_offset = cipher_len_offset + 2 + cipher_len;
    if (cipher_len < 2 || cipher_len % 2 || compression_offset >= size ||
        compression_offset - 9 >= hello || compression_offset - 5 >= record)
        return 0;
    size_t compression_len = data[compression_offset];
    return compression_len && compression_offset + 1 + compression_len <= size &&
           compression_offset + compression_len - 9 < hello &&
           memchr(data + compression_offset + 1, 0, compression_len) != NULL;
}

static enum verdict inspect(struct engine *e, struct flow *f, const struct packet *p,
                            const unsigned char *data, uint64_t now)
{
    const unsigned char *payload = data + p->offset;
    size_t size = p->size - p->offset;
    enum verdict http = UNKNOWN;
    if (p->proto == IPPROTO_UDP && bittorrent_udp(payload, size))
        return TORRENT;
    if (p->proto == IPPROTO_TCP) {
        uint32_t offset = p->seq - f->seq;
        if (offset <= f->prefix_size && offset < PROBE_BYTES) {
            size_t copy = size < PROBE_BYTES - offset ? size : PROBE_BYTES - offset;
            size_t overlap = f->prefix_size - offset;
            if (memcmp(f->prefix + offset, payload, overlap < copy ? overlap : copy))
                return INVALID;
            memcpy(f->prefix + offset, payload, copy);
            if (offset + copy > f->prefix_size)
                f->prefix_size = offset + copy;
        }
        if (f->prefix_size >= sizeof(bt_handshake) - 1 &&
            !memcmp(f->prefix, bt_handshake, sizeof(bt_handshake) - 1))
            return TORRENT;
        http = http_request(f->prefix, f->prefix_size);
        if (http == TORRENT)
            return TORRENT;
    }
    ndpi_protocol proto = ndpi_detection_process_packet(e->dpi, f->dpi, data, p->size, now);
    if (proto.app_protocol == NDPI_PROTOCOL_BITTORRENT || proto.master_protocol == NDPI_PROTOCOL_BITTORRENT)
        return TORRENT;
    if (http == ALLOW || (p->proto == IPPROTO_TCP && tls_client_hello(f->prefix, f->prefix_size)))
        return ALLOW;
    if (http != PENDING && f->dpi->confidence == NDPI_CONFIDENCE_DPI &&
        (proto.app_protocol != NDPI_PROTOCOL_UNKNOWN || proto.master_protocol != NDPI_PROTOCOL_UNKNOWN))
        return ALLOW;
    return UNKNOWN;
}

static int on_packet(struct nfq_q_handle *queue, struct nfgenmsg *msg, struct nfq_data *nfa, void *ctx)
{
    (void)msg;
    struct engine *e = ctx;
    struct nfqnl_msg_packet_hdr *hdr = nfq_get_msg_packet_hdr(nfa);
    if (!hdr)
        return 0;
    uint32_t id = ntohl(hdr->packet_id);
    uint32_t mark = nfq_get_nfmark(nfa);
    unsigned char *data = NULL;
    int length = nfq_get_payload(nfa, &data);
    struct packet p = {0};
    if (length < 0 || !parse_ipv4(data, length, &p))
        return nfq_set_verdict2(queue, id, NF_ACCEPT, mark | e->unknown_mark, 0, NULL);
    uint64_t now = now_ms();
    struct flow **slot = flow_slot(e, &p, now);
    if (p.proto == IPPROTO_TCP && p.size == p.offset)
        return nfq_set_verdict2(queue, id, NF_ACCEPT, mark, 0, NULL);
    int restricted = e->strict || p.dport < 1024;
    struct flow *f = *slot;
    if (!f) {
        f = calloc(1, sizeof(*f));
        if (f)
            f->dpi = ndpi_flow_malloc(SIZEOF_FLOW_STRUCT);
        if (!f || !f->dpi) {
            free(f);
            return nfq_set_verdict2(queue, id, NF_ACCEPT, mark | e->unknown_mark, 0, NULL);
        }
        memset(f->dpi, 0, SIZEOF_FLOW_STRUCT);
        f->key = p;
        f->seq = p.seq;
        *slot = f;
    }
    f->seen = now;
    if (f->classified)
        return nfq_set_verdict2(queue, id, NF_ACCEPT, mark | result_mark(e, f->classified), 0, NULL);
    f->packets++;
    enum verdict decision = inspect(e, f, &p, data, now);
    int bt_prefix = p.proto == IPPROTO_TCP && f->prefix_size && f->prefix_size < sizeof(bt_handshake) - 1 &&
                    !memcmp(f->prefix, bt_handshake, f->prefix_size);
    if (decision == UNKNOWN && !restricted && !bt_prefix) {
        if (f->packets < PROBE_PACKETS) {
            release(e, f, PENDING);
            return nfq_set_verdict2(queue, id, NF_ACCEPT, mark, 0, NULL);
        }
        decision = PROBED;
    }
    // Hold the initial TCP segments only while they can still identify the protocol.
    if (decision == UNKNOWN && p.proto == IPPROTO_TCP && f->held < PENDING_PACKETS &&
        e->held < PENDING_TOTAL && f->prefix_size < PROBE_BYTES && (!f->deadline || now < f->deadline)) {
        if (!f->deadline)
            f->deadline = now + PENDING_MS;
        f->pending[f->held++] = (struct queued){id, mark};
        e->held++;
        return 0;
    }
    release(e, f, decision);
    if (decision != UNKNOWN) {
        // Packets may already be queued while the kernel records the first verdict.
        f->classified = decision;
        ndpi_free_flow(f->dpi);
        f->dpi = NULL;
    }
    return nfq_set_verdict2(queue, id, NF_ACCEPT, mark | result_mark(e, decision), 0, NULL);
}

int main(int argc, char **argv)
{
    if (argc != 7 || (strcmp(argv[2], "standard") && strcmp(argv[2], "strict")))
        return 2;
    struct engine e = {.strict = !strcmp(argv[2], "strict"),
                       .allow_mark = strtoul(argv[3], NULL, 0),
                       .torrent_mark = strtoul(argv[4], NULL, 0),
                       .unknown_mark = strtoul(argv[5], NULL, 0),
                       .probed_mark = strtoul(argv[6], NULL, 0)};
    e.dpi = ndpi_init_detection_module(ndpi_no_prefs);
    if (!e.dpi)
        return 1;
    NDPI_PROTOCOL_BITMASK protocols;
    NDPI_BITMASK_SET_ALL(protocols);
    ndpi_set_protocol_detection_bitmask2(e.dpi, &protocols);
    ndpi_finalize_initialization(e.dpi);
    struct nfq_handle *handle = nfq_open();
    if (!handle || nfq_bind_pf(handle, AF_INET) < 0)
        return 1;
    e.queue = nfq_create_queue(handle, strtoul(argv[1], NULL, 0), on_packet, &e);
    if (!e.queue || nfq_set_mode(e.queue, NFQNL_COPY_PACKET, 65531) < 0 ||
        nfq_set_queue_maxlen(e.queue, 2048) < 0)
        return 1;
    struct pollfd fd = {.fd = nfq_fd(handle), .events = POLLIN};
    int recv_buffer = 4 * 1024 * 1024;
    setsockopt(fd.fd, SOL_SOCKET, SO_RCVBUF, &recv_buffer, sizeof(recv_buffer));
    puts("ready");
    fflush(stdout);
    unsigned char buf[131072] __attribute__((aligned));
    uint64_t next_expiry = 0;
    for (;;) {
        int ready = poll(&fd, 1, 25);
        if (ready > 0) {
            ssize_t len = recv(fd.fd, buf, sizeof(buf), 0);
            if (len > 0)
                nfq_handle_packet(handle, (char *)buf, len);
            else if (!len || (errno != ENOBUFS && errno != EINTR))
                return 1;
        } else if (ready < 0 && errno != EINTR) {
            return 1;
        }
        uint64_t now = now_ms();
        if (now >= next_expiry) {
            expire(&e, now);
            next_expiry = now + 25;
        }
    }
}
