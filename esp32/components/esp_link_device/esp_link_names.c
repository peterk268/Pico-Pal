/*
 * esp_link_names.c - mDNS + DNS responders for the File Transfer page.
 * See esp_link_names.h for why there are two and what each one is for.
 *
 * Deliberately not the espressif/mdns component: that is a managed download,
 * a task with its own stack and a socket per interface, to answer one A record
 * on a network that exists for a few minutes. This is two UDP callbacks.
 */

#include <string.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"   /* needs esp_netif.h first */
#include "lwip/igmp.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcpip_priv.h"
#include "lwip/udp.h"

#include "esp_link_names.h"
#include "esp_link_proto.h"

static const char *TAG = "esp_link_names";

#define DNS_PORT   53
#define MDNS_PORT  5353
/* Bytes of a query we look at. Both callbacks run on the tcpip thread, whose
 * stack is CONFIG_LWIP_TCPIP_TASK_STACK_SIZE (3 KB) with lwIP's own input path
 * already on it, so the buffers stay small. A query for our name is ~30-60
 * bytes; a longer mDNS packet whose questions run past this is just ignored. */
#define MSG_MAX    320

#define T_A        1
#define T_NSEC     47
#define T_AAAA     28
#define T_ANY      255
#define C_IN       1
#define C_FLUSH    0x8000           /* mDNS cache-flush bit on a record class  */

#define TTL_DNS    60
#define TTL_MDNS   120
#define TTL_LEGACY 10               /* RFC 6762 6.7: legacy unicast replies    */

/* Which of our names a query asked for. */
enum { NAME_OTHER = 0, NAME_BARE = 1, NAME_LOCAL = 2 };

static struct udp_pcb *s_dns;
static struct udp_pcb *s_mdns;
static struct netif   *s_netif;     /* the AP's lwIP netif, valid while up     */
static ip4_addr_t      s_ip;        /* what we answer with                     */
static ip4_addr_t      s_mdns_grp;

/* ---------------------------------------------------------------- wire bits */

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline void     wr16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xFF; }

/* Read the name at *off (following compression pointers) and say whether it is
 * one of ours; *off ends up just past the name as written in place. Returns -1
 * for a malformed name -- the caller drops the packet. Names too long to be
 * ours are still walked to the end, they just cannot match. */
static int read_name(const uint8_t *m, size_t len, size_t *off)
{
    char   name[sizeof(ESP_LINK_AP_HOSTNAME) + sizeof(".local")];
    size_t o = 0, p = *off, end = 0;
    bool   jumped = false, fits = true;
    int    hops = 0;

    for (;;) {
        if (p >= len) return -1;
        const uint8_t l = m[p];
        if ((l & 0xC0) == 0xC0) {
            if (p + 1 >= len || ++hops > 16) return -1;     /* loops end here */
            if (!jumped) { end = p + 2; jumped = true; }
            p = (size_t)(l & 0x3F) << 8 | m[p + 1];
            continue;
        }
        if (l & 0xC0) return -1;                            /* reserved forms */
        if (l == 0) { if (!jumped) end = p + 1; break; }
        if (p + 1 + l > len) return -1;
        if (o + (o ? 1 : 0) + l >= sizeof(name)) {
            fits = false;
        } else if (fits) {
            if (o) name[o++] = '.';
            for (uint8_t i = 0; i < l; i++) {
                char c = (char)m[p + 1 + i];
                name[o++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
            }
        }
        p += 1 + l;
    }
    *off = end;
    if (!fits) return NAME_OTHER;
    name[o] = '\0';
    if (strcmp(name, ESP_LINK_AP_HOSTNAME) == 0)          return NAME_BARE;
    if (strcmp(name, ESP_LINK_AP_HOSTNAME ".local") == 0) return NAME_LOCAL;
    return NAME_OTHER;
}

/* Our full name, "\7picopal\5local\0", written at out. Returns its length. */
static size_t put_full_name(uint8_t *out)
{
    const size_t hl = sizeof(ESP_LINK_AP_HOSTNAME) - 1;
    out[0] = (uint8_t)hl;
    memcpy(out + 1, ESP_LINK_AP_HOSTNAME, hl);
    memcpy(out + 1 + hl, "\5local", 7);                   /* incl. the root 0 */
    return 1 + hl + 7;
}

/* One resource record. Its owner name is either spelled out (`literal`, for the
 * first record of a question-less mDNS answer) or a pointer to offset 12, where
 * a reply always carries our name -- in the echoed question, or in that first
 * record. type A -> our address; type NSEC -> "only A exists here" (RFC 6762
 * 6.1), so a client asking for AAAA gets a definite no, not a timeout. */
static size_t put_rr(uint8_t *out, bool literal, uint16_t type,
                     uint16_t cls, uint32_t ttl)
{
    uint8_t *p = out;
    if (literal) p += put_full_name(p);
    else       { wr16(p, 0xC00C); p += 2; }
    wr16(p, type);                   p += 2;
    wr16(p, cls);                    p += 2;
    wr16(p, ttl >> 16);              p += 2;
    wr16(p, ttl & 0xFFFF);           p += 2;
    if (type == T_A) {
        wr16(p, 4);                  p += 2;
        memcpy(p, &s_ip.addr, 4);    p += 4;               /* network order  */
    } else {                                               /* T_NSEC         */
        wr16(p, 5);                  p += 2;
        wr16(p, 0xC00C);             p += 2;               /* next name: us  */
        *p++ = 0;                                          /* window 0       */
        *p++ = 1;                                          /* bitmap length  */
        *p++ = 0x40;                                       /* type 1 (A)     */
    }
    return (size_t)(p - out);
}

static void send_buf(struct udp_pcb *pcb, const uint8_t *buf, size_t len,
                     const ip_addr_t *to, uint16_t port)
{
    if (!s_netif) return;
    struct pbuf *q = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    if (!q) return;
    memcpy(q->payload, buf, len);
    udp_sendto_if(pcb, q, to, port, s_netif);
    pbuf_free(q);
}

/* ---------------------------------------------------------------- DNS (:53) */

static void on_dns(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                   const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    uint8_t m[MSG_MAX];
    const size_t len = pbuf_copy_partial(p, m, sizeof(m), 0);
    pbuf_free(p);

    if (len < 12) return;
    const uint16_t flags = rd16(m + 2);
    if ((flags & 0x8000) || ((flags >> 11) & 0xF) != 0) return;  /* not a query */
    if (rd16(m + 4) != 1) return;                                /* one question */

    size_t off = 12;
    const int which = read_name(m, len, &off);
    if (which < 0 || off + 4 > len) return;
    const uint16_t qtype  = rd16(m + off);
    const uint16_t qclass = rd16(m + off + 2);
    off += 4;

    /* Reply = the query's header + question, rewritten IN PLACE (no second
     * buffer on this stack), then at most one answer. The client's EDNS OPT
     * (additional section) is cut off, so ar = 0. */
    if (off + 16 > sizeof(m)) return;
    uint8_t *r = m;
    uint16_t an = 0, rcode = 0;
    size_t   n = off;
    if (which == NAME_OTHER) {
        rcode = 3;                                               /* NXDOMAIN */
    } else if (qclass == C_IN && (qtype == T_A || qtype == T_ANY)) {
        n += put_rr(r + n, false, T_A, C_IN, TTL_DNS);
        an = 1;
    }   /* else ours but not A (AAAA, ...): NOERROR, no answer = "no such type" */
    wr16(r + 2, 0x8400 | (flags & 0x0100) | rcode);              /* QR AA (RD) */
    wr16(r + 6, an);
    wr16(r + 8, 0);
    wr16(r + 10, 0);
    send_buf(pcb, r, n, addr, port);
}

/* -------------------------------------------------------------- mDNS (:5353) */

static void on_mdns(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                    const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    uint8_t m[MSG_MAX];
    const size_t len = pbuf_copy_partial(p, m, sizeof(m), 0);
    pbuf_free(p);

    if (len < 12) return;
    const uint16_t flags = rd16(m + 2);
    if ((flags & 0x8000) || ((flags >> 11) & 0xF) != 0) return;  /* responses: ignore */

    uint16_t qd = rd16(m + 4);
    if (qd > 16) qd = 16;
    bool   want_a = false, want_nsec = false;
    size_t off = 12;
    for (uint16_t i = 0; i < qd; i++) {
        const int which = read_name(m, len, &off);
        if (which < 0 || off + 4 > len) return;
        const uint16_t qtype  = rd16(m + off);
        const uint16_t qclass = rd16(m + off + 2) & 0x7FFF;      /* strip QU */
        off += 4;
        if (which != NAME_LOCAL || (qclass != C_IN && qclass != T_ANY)) continue;
        if (qtype == T_A || qtype == T_ANY) want_a = true;
        if (qtype == T_AAAA)                want_nsec = true;
    }
    if (!want_a && !want_nsec) return;

    /* A query from a port other than 5353 is a "legacy" one-shot resolver
     * (RFC 6762 6.7): unicast back, echo the ID and question, short TTL, no
     * cache-flush bit. Everything else gets the normal multicast answer with
     * no question section, so its first record spells the name out. */
    const bool     legacy = (port != MDNS_PORT);
    const uint16_t cls    = legacy ? C_IN : (C_FLUSH | C_IN);
    const uint32_t ttl    = legacy ? TTL_LEGACY : TTL_MDNS;
    uint8_t  r[128];
    size_t   w = 12;
    uint16_t an = 0;
    memset(r, 0, 12);
    if (legacy) {
        memcpy(r, m, 2);                                         /* ID */
        w += put_full_name(r + w);
        wr16(r + w, want_a ? T_A : T_AAAA);  w += 2;
        wr16(r + w, C_IN);                   w += 2;
        wr16(r + 4, 1);                                          /* qd */
    }
    if (want_a)    { w += put_rr(r + w, !legacy && an == 0, T_A,    cls, ttl); an++; }
    if (want_nsec) { w += put_rr(r + w, !legacy && an == 0, T_NSEC, cls, ttl); an++; }
    wr16(r + 2, 0x8400);                                         /* QR AA */
    wr16(r + 6, an);

    if (legacy) {
        send_buf(pcb, r, w, addr, port);
    } else {
        ip_addr_t grp;
        ip_addr_copy_from_ip4(grp, s_mdns_grp);
        send_buf(pcb, r, w, &grp, MDNS_PORT);
    }
}

/* ------------------------------------------------------------- lifecycle */

struct names_call {
    struct tcpip_api_call_data base;   /* must be first */
    bool start;
};

static void close_all(void)
{
    if (s_mdns) {
        if (s_netif) igmp_leavegroup_netif(s_netif, &s_mdns_grp);
        udp_remove(s_mdns);
        s_mdns = NULL;
    }
    if (s_dns) { udp_remove(s_dns); s_dns = NULL; }
    s_netif = NULL;
}

static err_t names_tcpip(struct tcpip_api_call_data *d)
{
    struct names_call *c = (struct names_call *)d;
    if (!c->start) { close_all(); return ERR_OK; }
    if (s_dns || s_mdns) return ERR_OK;

    IP4_ADDR(&s_mdns_grp, 224, 0, 0, 251);
    s_ip = *netif_ip4_addr(s_netif);

    s_dns = udp_new_ip_type(IPADDR_TYPE_V4);
    if (!s_dns || udp_bind(s_dns, IP4_ADDR_ANY, DNS_PORT) != ERR_OK) {
        ESP_LOGW(TAG, "dns :53 bind failed");
        if (s_dns) { udp_remove(s_dns); s_dns = NULL; }
    } else {
        udp_recv(s_dns, on_dns, NULL);
    }

    s_mdns = udp_new_ip_type(IPADDR_TYPE_V4);
    if (!s_mdns || udp_bind(s_mdns, IP4_ADDR_ANY, MDNS_PORT) != ERR_OK
                || igmp_joingroup_netif(s_netif, &s_mdns_grp) != ERR_OK) {
        ESP_LOGW(TAG, "mdns :5353 setup failed");
        if (s_mdns) { udp_remove(s_mdns); s_mdns = NULL; }
    } else {
        s_mdns->ttl = 255;                       /* RFC 6762 11: IP TTL 255 */
#if LWIP_MULTICAST_TX_OPTIONS
        udp_set_multicast_ttl(s_mdns, 255);
#endif
        udp_recv(s_mdns, on_mdns, NULL);
    }
    if (!s_dns && !s_mdns) s_netif = NULL;
    return ERR_OK;
}

void esp_link_names_start(esp_netif_t *ap_netif)
{
    if (!ap_netif) return;
    struct netif *nif = esp_netif_get_netif_impl(ap_netif);
    if (!nif) { ESP_LOGW(TAG, "no lwIP netif yet"); return; }
    s_netif = nif;
    struct names_call c = { .start = true };
    tcpip_api_call(names_tcpip, &c.base);
    ESP_LOGI(TAG, "http://%s.local -> " IPSTR, ESP_LINK_AP_HOSTNAME, IP2STR(&s_ip));
}

void esp_link_names_stop(void)
{
    struct names_call c = { .start = false };
    tcpip_api_call(names_tcpip, &c.base);
}
