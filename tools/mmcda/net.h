/*
 * net.h - online play: our own network code in place of DirectPlay (see ONLINE_DESIGN.md).
 *
 * The game's shared menus stay: their messages go through net_send / net_recv (0x429230 / 0x429280),
 * now over UDP with numbering and repeats. The race is lockstep as in the original (only buttons are sent,
 * every machine works out the whole race), but a button counts a few steps after it was pressed, so the
 * trip over the network is hidden instead of stopping the game:
 *
 *   each step s a machine samples its buttons for step s + delay and sends them to the host;
 *   the host joins everybody's into one set per step and sends that back; a step runs once its set is in.
 *
 * Every packet repeats all that the other side has not confirmed, so a lost packet costs nothing. The host
 * decides when a silent player is out: from the step it says, on every machine alike, the computer drives.
 * Every 16 steps the machines compare a fingerprint of the race.
 *
 * Nothing from the network is trusted: sizes, senders and every number the game uses as an index are checked.
 *
 * mmcda.ini [online] name, port (UDP, 19980), address (last one typed), router (1 = ask it to open the port).
 * Tests: MMCDA_NETBIND=<own address>, MMCDA_NETLAG=<ms>,<jitter ms>,<loss %>, MMCDA_NETTEST=host | join:<address>.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <wincrypt.h>
#define COBJMACROS
#include <natupnp.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "advapi32.lib")

#define NET_MAGIC 0x314E4D4Du           /* "MMN1" */
#define NET_PORT  19980
#define NET_PEERS 3
#define NET_CARS  4                     /* cars in an online race (Single Race can do 6) */
#define NET_RING  256                   /* steps kept */
#define NET_MAXMSG 0x260

/* the game's own variables */
#define N_ONLINE  G_I32(0x0054AEC4)
#define N_ISHOST  G_I32(0x0054AEC0)
#define N_CLIENTS G_I32(0x0054AED4)
#define N_MYNUM   G_I32(0x0054AED8)
#define N_MYID    G_I32(0x0054AD90)
#define N_SENDER  G_I32(0x0054AD94)
#define N_READY   G_I32(0x0054AECC)
#define N_STATE   G_I32(0x00454C20)
#define N_INRACE  G_I32(0x00549350)
#define N_HUMANS  G_I32(0x0043F214)
#define N_TYPE    G_I32(0x0043F36C)
#define N_MENU    G_I32(0x0043F1EC)     /* 1 in the menus, 0 in a race */
#define N_PAUSE   G_I32(0x00549344)
#define N_PAGE    G_I32(0x005072F4)
#define N_RECORDS G_I32(0x005072CC)     /* lap records the host still waits for */
#define N_DEV(i)  (((volatile int *)0x0043F21C)[i])
#define N_KEYS(i) (((volatile unsigned *)0x00631A00)[i])
#define N_TAB(i, k) (((volatile int *)0x0054AAE0)[(i) * 3 + (k)])   /* machine i: id, state, players - 1 */
#define N_TRACK   G_I32(0x0043F388 + max(0, min(5, N_TYPE)) * 4)

enum { NP_QUERY = 1, NP_INFO, NP_JOIN, NP_ACCEPT, NP_REFUSE, NP_PING, NP_PONG, NP_DATA, NP_ACK, NP_INPUT, NP_SETS, NP_BYE };
enum { NET_OFF, NET_BROWSE, NET_JOINING, NET_CLIENT, NET_HOST };

#pragma pack(push, 1)
struct net_hdr { DWORD magic; BYTE type; DWORD token; };
struct net_info { char ver[24], name[16]; BYTE humans, type, track, open, cars; };
struct net_in { WORD keys; signed char steer; BYTE accel, brake, flags; };   /* flags: 1 analog steering, 2 analog throttle, 4 pressed while paused */
struct net_set { BYTE cpu, flags; struct net_in in[4]; };                    /* cpu: players the computer drives from here; flags: 1 out of step */
struct net_ext { DWORD race; BYTE delay, speed, lean, track, cars, extra[2], seed; DWORD crc; };   /* added to the host's "go" (message 11) */
struct net_sets_hdr { DWORD race, ack, first; BYTE n; };
struct net_input_hdr { DWORD race, ack, first, hash_step, hash; BYTE n; };
#pragma pack(pop)

struct net_msg { int len, id; BYTE b[NET_MAXMSG]; };
struct net_peer {
    int used, id, gone, inrace, replied, cars;
    struct sockaddr_in a;
    DWORD token, nonce;
    char name[16];
    double heard, pinged, rtt, jit, sent;
    WORD out_next, out_una, in_next;                 /* numbered messages */
    struct { int len; BYTE b[NET_MAXMSG]; } q[32];
    DWORD have, ack;                                 /* host: its buttons are in up to here; sets it has. client: own buttons the host has */
    DWORD hash_step, hash; int hash_new;
    struct net_in in[NET_RING][4];
};

static struct {
    int mode, port, bound, stop, up;                 /* port: the setting; bound: what it became */
    SOCKET s;
    HANDLE thread;
    CRITICAL_SECTION cs;
    struct net_peer p[NET_PEERS];                    /* a client has one: the host */
    struct net_msg inq[64]; int in_r, in_w;          /* for the game */
    int nextid;
    volatile int open;                               /* host: new players may come in */
    char target[64], error[80];                      /* joining */
    double join_t0, join_sent;
    DWORD race;                                      /* the race */
    int racing, delay, speed, lean, alone, desync, told, ready;
    DWORD step, have, next;                          /* next: sets are known up to here */
    int owner[4];                                    /* 0 this machine; host: 1.. peer; -1 nobody here */
    int slot, mynum;                                 /* this machine's first player */
    struct net_in own[NET_RING][4];
    struct net_set set[NET_RING];
    DWORD hash[NET_RING];
    struct net_in now[4]; int now_on;                /* what car.h reads */
    int cpu;
    double wait_t0, waited, esc_t0;
    int waits;
    volatile int lost;
} g_net;

static struct { struct net_info i; struct sockaddr_in a; double t; } g_net_found[8];
static char g_net_name[16] = "Player", g_net_addr[64], g_net_note[96], g_net_wan[64];
static int g_net_router;
static double g_net_note_t;
static unsigned g_net_rnd;
static int g_lag_ms, g_lag_jit, g_lag_loss;
static struct lagpkt { double due; int len; struct sockaddr_in a; BYTE b[1400]; } *g_lagq;
enum { LAGQ = 1024 };

static double net_ms(void)                           /* real time, also when a test speeds the game's clock up */
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / f.QuadPart;
}

static void net_notice(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); _vsnprintf(g_net_note, sizeof g_net_note - 1, fmt, ap); va_end(ap);
    g_net_note_t = net_ms();
    log_msg("net: %s", g_net_note);
}

static DWORD net_random(void)
{
    static HCRYPTPROV h;
    DWORD v = 0;
    if (!h) CryptAcquireContextA(&h, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT);
    if (!h || !CryptGenRandom(h, 4, (BYTE *)&v)) v = (DWORD)__rdtsc() * 2654435761u;
    return v ? v : 1;
}

static void net_clean_name(char *d, const char *s, int n)
{
    int i, k = 0;
    for (i = 0; i < n - 1 && s[i]; i++) if (s[i] >= 32 && s[i] < 127) d[k++] = s[i];
    while (k && d[k - 1] == ' ') k--;
    d[k] = 0;
    if (!k) strcpy(d, "Player");
}

/* ---- packets ------------------------------------------------------------------------------ */
static void net_raw(const struct sockaddr_in *a, const void *b, int n)
{
    if (g_lag_ms || g_lag_jit || g_lag_loss) {       /* test: a bad connection */
        static unsigned seed;
        int i;
        if (!seed) { seed = GetCurrentProcessId() * 7919u | 1; srand(seed); g_lagq = (struct lagpkt *)calloc(LAGQ, sizeof *g_lagq); }
        if (rand() % 100 < g_lag_loss || !g_lagq) return;
        for (i = 0; i < LAGQ; i++) if (!g_lagq[i].len) {
            g_lagq[i].due = net_ms() + g_lag_ms + (g_lag_jit ? rand() % g_lag_jit : 0);
            g_lagq[i].a = *a; memcpy(g_lagq[i].b, b, n); g_lagq[i].len = n;
            return;
        }
        return;
    }
    sendto(g_net.s, (const char *)b, n, 0, (const struct sockaddr *)a, sizeof *a);
}

static void net_out(const struct sockaddr_in *a, int type, DWORD token, const void *body, int n)
{
    BYTE b[1400];
    struct net_hdr *h = (struct net_hdr *)b;
    if (n < 0 || n > (int)(sizeof b - sizeof *h)) return;
    h->magic = NET_MAGIC; h->type = (BYTE)type; h->token = token;
    if (n) memcpy(b + sizeof *h, body, n);
    net_raw(a, b, n + (int)sizeof *h);
}

static void net_send_data(struct net_peer *p)        /* every message not confirmed yet */
{
    WORD k;
    for (k = p->out_una; k != p->out_next; k++) {
        BYTE b[NET_MAXMSG + 4];
        int i = k & 31;
        *(WORD *)b = k; *(WORD *)(b + 2) = p->in_next;
        memcpy(b + 4, p->q[i].b, p->q[i].len);
        net_out(&p->a, NP_DATA, p->token, b, p->q[i].len + 4);
    }
    p->sent = net_ms();
}

static void net_queue(struct net_peer *p, const void *m, int n)
{
    int i = p->out_next & 31;
    if (!p->used || p->gone || n > NET_MAXMSG) return;
    if ((WORD)(p->out_next - p->out_una) >= 32) { log_msg("net: %s does not confirm messages", p->name); return; }
    memcpy(p->q[i].b, m, n); p->q[i].len = n;
    p->out_next++;
    net_send_data(p);
}

static void net_to_game(int id, const void *m, int n)
{
    struct net_msg *q = &g_net.inq[g_net.in_w & 63];
    if (g_net.in_w - g_net.in_r >= 64 || n > NET_MAXMSG) return;
    q->id = id; q->len = n; memcpy(q->b, m, n);
    g_net.in_w++;
}

/* host: the sets this peer has not confirmed */
static void net_send_sets(struct net_peer *p)
{
    BYTE out[1300];
    struct net_sets_hdr *h = (struct net_sets_hdr *)out;
    struct net_set *s = (struct net_set *)(h + 1);
    DWORD k;
    int n = 0;
    if (!p->inrace || p->gone) return;
    for (k = p->ack; k < g_net.next && n < 40; k++) s[n++] = g_net.set[k % NET_RING];
    h->race = g_net.race; h->ack = p->have; h->first = p->ack; h->n = (BYTE)n;
    net_out(&p->a, NP_SETS, p->token, out, (int)(sizeof *h + n * sizeof *s));
    p->sent = net_ms();
}

/* client: this machine's buttons the host has not confirmed */
static void net_send_input(void)
{
    struct net_peer *p = &g_net.p[0];
    BYTE out[1300];
    struct net_input_hdr *h = (struct net_input_hdr *)out;
    BYTE *d = (BYTE *)(h + 1);
    DWORD k;
    int n = 0;
    if (!p->used || p->gone) return;
    for (k = p->ack; k < g_net.have && n < 40; k++, n++) memcpy(d + n * 4 * sizeof(struct net_in), g_net.own[k % NET_RING], 4 * sizeof(struct net_in));
    h->race = g_net.race; h->ack = g_net.next; h->first = p->ack; h->hash_step = p->hash_step; h->hash = p->hash; h->n = (BYTE)n;
    net_out(&p->a, NP_INPUT, p->token, out, (int)(sizeof *h + n * 4 * sizeof(struct net_in)));
    p->sent = net_ms();
}

/* host: a set for every step whose buttons are all in, sent on at once; 1 if there was one */
static int net_build(void)
{
    int i, k, any = 0;
    static const struct net_in none = { 0x4000, 0, 0, 0, 0 };
    if (g_net.mode != NET_HOST || !g_net.ready) return 0;
    while (g_net.next < g_net.have) {
        struct net_set *s = &g_net.set[g_net.next % NET_RING];
        for (k = 0; k < NET_PEERS; k++) if (g_net.p[k].used && g_net.p[k].inrace && !g_net.p[k].gone && g_net.p[k].have <= g_net.next) break;
        if (k < NET_PEERS) break;
        s->cpu = 0; s->flags = (BYTE)(g_net.desync != 0);
        for (i = 0; i < 4; i++) {
            int o = g_net.owner[i];
            s->in[i] = none;
            if (o == 0) s->in[i] = g_net.own[g_net.next % NET_RING][i];
            else if (o > 0) {
                struct net_peer *p = &g_net.p[o - 1];
                if (p->used && p->inrace && !p->gone) s->in[i] = p->in[g_net.next % NET_RING][i];
                else s->cpu |= 1 << i;
            }
        }
        g_net.next++; any = 1;
    }
    if (any) for (k = 0; k < NET_PEERS; k++) if (g_net.p[k].used) net_send_sets(&g_net.p[k]);
    return any;
}

/* the other side is gone (lock held) */
static void net_drop(struct net_peer *p, const char *why)
{
    int m[5] = { 14, 0, 0, 0, 0 };
    if (!p->used || p->gone) return;
    net_out(&p->a, NP_BYE, p->token, NULL, 0);
    p->gone = 1;
    if (g_net.mode == NET_HOST) {
        net_notice("%s %s", p->name, why);
        net_to_game(p->id, m, 20);                   /* "player leaves", handled in the menus */
        net_build();
    } else {
        net_notice("%s %s", p->name, why);
        g_net.lost = 1;
    }
}

static void net_fill_info(struct net_info *i)
{
    memset(i, 0, sizeof *i);
    strncpy(i->ver, MM_VERSION, sizeof i->ver - 1); strncpy(i->name, g_net_name, sizeof i->name - 1);
    i->humans = (BYTE)N_HUMANS; i->type = (BYTE)N_TYPE; i->open = (BYTE)(g_net.open != 0);
    i->track = (BYTE)N_TRACK; i->cars = (BYTE)g_six_cars;
}

static int net_same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{ return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port; }

static void net_refuse(const struct sockaddr_in *a, DWORD nonce, const char *why)
{
    char m[48];
    memset(m, 0, sizeof m); strncpy(m, why, sizeof m - 1);
    net_out(a, NP_REFUSE, nonce, m, sizeof m);
}

static void net_packet(BYTE *b, int n, const struct sockaddr_in *from)
{
    struct net_hdr *h = (struct net_hdr *)b;
    struct net_peer *p = NULL;
    BYTE *d = b + sizeof *h;
    int i, dn = n - (int)sizeof *h;
    double now = net_ms();
    if (dn < 0 || h->magic != NET_MAGIC) return;

    if (h->type == NP_QUERY) {                       /* as big as the answer, so nobody can use us to flood others */
        struct net_info me;
        if (g_net.mode != NET_HOST || dn < (int)sizeof me) return;
        net_fill_info(&me);
        net_out(from, NP_INFO, h->token, &me, sizeof me);
        return;
    }
    if (h->type == NP_INFO) {
        struct net_info *in = (struct net_info *)d;
        int spare = -1;
        if (dn != (int)sizeof *in || g_net.mode != NET_BROWSE) return;
        in->ver[sizeof in->ver - 1] = 0; in->name[sizeof in->name - 1] = 0;
        for (i = 0; i < 8; i++) {
            if (g_net_found[i].t && net_same_addr(&g_net_found[i].a, from)) break;
            if (!g_net_found[i].t && spare < 0) spare = i;
        }
        if (i == 8 && (i = spare) < 0) return;
        g_net_found[i].i = *in; net_clean_name(g_net_found[i].i.name, in->name, 16);
        g_net_found[i].a = *from; g_net_found[i].t = now;
        return;
    }
    if (h->type == NP_JOIN) {
        struct net_info *in = (struct net_info *)d;
        int spare = -1;
        if (dn != (int)sizeof *in || g_net.mode != NET_HOST) return;
        in->ver[sizeof in->ver - 1] = 0; in->name[sizeof in->name - 1] = 0;
        for (i = 0; i < NET_PEERS; i++) {
            if (g_net.p[i].used && net_same_addr(&g_net.p[i].a, from) && g_net.p[i].nonce == h->token) {   /* our answer was lost */
                if (!g_net.p[i].gone) net_out(from, NP_ACCEPT, h->token, &g_net.p[i].token, 4);
                return;
            }
            if (!g_net.p[i].used && spare < 0) spare = i;
        }
        if (strcmp(in->ver, MM_VERSION)) { net_refuse(from, h->token, "The host has another version"); return; }
        if (spare < 0 || N_HUMANS >= 4) { net_refuse(from, h->token, "That game is full"); return; }
        if (!g_net.open) { net_refuse(from, h->token, "A race is on: try again later"); return; }
        p = &g_net.p[spare];
        memset(p, 0, sizeof *p);
        p->used = 1; p->id = 0x100 + ++g_net.nextid; p->a = *from; p->nonce = h->token; p->token = net_random();
        p->heard = now; p->rtt = 50; p->cars = in->cars;
        net_clean_name(p->name, in->name, 16);
        net_out(from, NP_ACCEPT, h->token, &p->token, 4);
        net_notice("%s has joined", p->name);
        return;
    }
    if (h->type == NP_ACCEPT || h->type == NP_REFUSE) {
        p = &g_net.p[0];
        if (g_net.mode != NET_JOINING || !p->used || h->token != p->nonce || !net_same_addr(&p->a, from)) return;
        if (h->type == NP_REFUSE) {
            if (dn < 1) return;
            d[dn - 1] = 0; net_clean_name(g_net.error, (char *)d, 64);
            g_net.mode = NET_BROWSE; p->used = 0;
        } else if (dn == 4) {
            p->token = *(DWORD *)d; p->id = 1; p->heard = now; p->rtt = 50; strcpy(p->name, "The host");
            g_net.mode = NET_CLIENT;
        }
        return;
    }
    /* the rest only from people we know */
    for (i = 0; i < NET_PEERS && !p; i++)
        if (g_net.p[i].used && g_net.p[i].token == h->token && net_same_addr(&g_net.p[i].a, from)) p = &g_net.p[i];
    if (!p || p->gone || (g_net.mode != NET_HOST && g_net.mode != NET_CLIENT)) return;
    p->heard = now;
    switch (h->type) {
    case NP_PING: if (dn == 8) net_out(from, NP_PONG, p->token, d, 8); break;
    case NP_PONG:
        if (dn == 8) {
            double r = now - *(double *)d;
            if (r >= 0 && r < 5000) { p->jit += (fabs(r - p->rtt) - p->jit) * 0.2; p->rtt += (r - p->rtt) * 0.2; }
        }
        break;
    case NP_BYE: net_drop(p, "has left"); break;
    case NP_ACK: case NP_DATA: {
        WORD seq, ack, a[2];
        if (dn < 4) break;
        seq = *(WORD *)d; ack = *(WORD *)(d + 2);
        if ((WORD)(ack - p->out_una) <= (WORD)(p->out_next - p->out_una)) p->out_una = ack;
        if (h->type == NP_ACK || dn - 4 < 4 || dn - 4 > NET_MAXMSG) break;
        if (seq == p->in_next && g_net.in_w - g_net.in_r < 48) { p->in_next++; net_to_game(p->id, d + 4, dn - 4); }
        a[0] = 0; a[1] = p->in_next; net_out(from, NP_ACK, p->token, a, 4);
        break; }
    case NP_INPUT: {
        struct net_input_hdr *q = (struct net_input_hdr *)d;
        if (g_net.mode != NET_HOST || dn < (int)sizeof *q || !p->inrace || q->race != g_net.race ||
            dn != (int)(sizeof *q + q->n * 4 * sizeof(struct net_in))) break;
        if (q->ack > p->ack && q->ack <= g_net.next) p->ack = q->ack;
        for (i = 0; i < q->n; i++) {
            DWORD k = q->first + i;
            if (k != p->have || k >= g_net.next + NET_RING / 2) continue;
            memcpy(p->in[k % NET_RING], d + sizeof *q + i * 4 * sizeof(struct net_in), 4 * sizeof(struct net_in));
            p->have++;
        }
        if (q->hash_step > p->hash_step) { p->hash_step = q->hash_step; p->hash = q->hash; p->hash_new = 1; }
        if (!net_build() && q->n && now - p->sent > 5) net_send_sets(p);     /* it repeats itself: confirm */
        break; }
    case NP_SETS: {
        struct net_sets_hdr *q = (struct net_sets_hdr *)d;
        if (g_net.mode != NET_CLIENT || dn < (int)sizeof *q || q->race != g_net.race || dn != (int)(sizeof *q + q->n * sizeof(struct net_set))) break;
        if (q->ack > p->ack && q->ack <= g_net.have) p->ack = q->ack;
        for (i = 0; i < q->n; i++) {
            DWORD k = q->first + i;
            if (k != g_net.next || k >= g_net.step + NET_RING / 2) continue;
            memcpy(&g_net.set[k % NET_RING], d + sizeof *q + i * sizeof(struct net_set), sizeof(struct net_set));
            g_net.next++;
        }
        if (!g_net.ready && q->n) net_send_input();                          /* the race is over here: just confirm */
        break; }
    }
}

/* ask who is hosting, on every network this machine is on */
static void net_query(void)
{
    static BYTE buf[32768];
    struct net_info pad;
    struct sockaddr_in a;
    IP_ADAPTER_ADDRESSES *aa = (IP_ADAPTER_ADDRESSES *)buf;
    ULONG n = sizeof buf;
    char own[64];
    int k;
    memset(&pad, 0, sizeof pad); memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    if (GetEnvironmentVariableA("MMCDA_NETBIND", own, sizeof own)) {      /* a test on one machine */
        a.sin_addr.s_addr = inet_addr(own);
        for (k = 0; k < 4; k++) { a.sin_port = htons((WORD)(g_net.port + k)); net_out(&a, NP_QUERY, 1, &pad, sizeof pad); }
        return;
    }
    a.sin_addr.s_addr = INADDR_BROADCAST;
    for (k = 0; k < 4; k++) { a.sin_port = htons((WORD)(g_net.port + k)); net_out(&a, NP_QUERY, 1, &pad, sizeof pad); }
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &n)) return;
    for (; aa; aa = aa->Next) {
        IP_ADAPTER_UNICAST_ADDRESS *u;
        if (aa->OperStatus != IfOperStatusUp || aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (u = aa->FirstUnicastAddress; u; u = u->Next) {
            int bits = u->OnLinkPrefixLength;
            if (u->Address.lpSockaddr->sa_family != AF_INET || bits < 8 || bits > 30) continue;
            a.sin_addr.s_addr = ((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr | htonl(0xFFFFFFFFu >> bits);
            for (k = 0; k < 4; k++) { a.sin_port = htons((WORD)(g_net.port + k)); net_out(&a, NP_QUERY, 1, &pad, sizeof pad); }
        }
    }
}

static int net_resolve(const char *s, struct sockaddr_in *a)
{
    char h[64], *c;
    struct addrinfo hint, *r = NULL;
    int port = NET_PORT;
    strncpy(h, s, sizeof h - 1); h[sizeof h - 1] = 0;
    if ((c = strchr(h, ':'))) { *c = 0; port = atoi(c + 1); }
    if (port < 1 || port > 65535 || !h[0]) return 0;
    memset(&hint, 0, sizeof hint); hint.ai_family = AF_INET; hint.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(h, NULL, &hint, &r) || !r) return 0;
    *a = *(struct sockaddr_in *)r->ai_addr; a->sin_port = htons((WORD)port);
    freeaddrinfo(r);
    return 1;
}

static DWORD WINAPI net_thread(LPVOID arg)
{
    double asked = 0;
    (void)arg;
    while (!g_net.stop) {
        fd_set f;
        struct timeval tv = { 0, 0 };
        double now;
        int i, k, resolve = 0;
        char target[64];
        tv.tv_usec = g_net.racing ? 1000 : 8000;
        FD_ZERO(&f); FD_SET(g_net.s, &f);
        if (select(0, &f, NULL, NULL, &tv) > 0)
            for (k = 0; k < 64; k++) {
                BYTE b[1500];
                struct sockaddr_in a; int al = sizeof a;
                int n = recvfrom(g_net.s, (char *)b, sizeof b, 0, (struct sockaddr *)&a, &al);
                if (n == SOCKET_ERROR && (WSAGetLastError() == WSAECONNRESET || WSAGetLastError() == WSAEMSGSIZE)) continue;
                if (n <= 0) break;
                EnterCriticalSection(&g_net.cs); net_packet(b, n, &a); LeaveCriticalSection(&g_net.cs);
            }
        EnterCriticalSection(&g_net.cs);
        now = net_ms();
        if (g_lagq) for (i = 0; i < LAGQ; i++) if (g_lagq[i].len && g_lagq[i].due <= now) {
            sendto(g_net.s, (char *)g_lagq[i].b, g_lagq[i].len, 0, (struct sockaddr *)&g_lagq[i].a, sizeof g_lagq[i].a);
            g_lagq[i].len = 0;
        }
        if (g_net.mode == NET_BROWSE) {
            if (now - asked > 1000) { asked = now; net_query(); }
            for (i = 0; i < 8; i++) if (g_net_found[i].t && now - g_net_found[i].t > 4000) g_net_found[i].t = 0;
        }
        if (g_net.mode == NET_JOINING) {
            struct net_peer *p = &g_net.p[0];
            if (!p->used) { resolve = 1; strcpy(target, g_net.target); }
            else if (now - g_net.join_t0 > 8000) {
                strcpy(g_net.error, "No answer from that address"); p->used = 0; g_net.mode = NET_BROWSE;
            } else if (now - g_net.join_sent > 300) {
                struct net_info me;
                net_fill_info(&me); g_net.join_sent = now;
                net_out(&p->a, NP_JOIN, p->nonce, &me, sizeof me);
            }
        }
        if (g_net.mode == NET_HOST || g_net.mode == NET_CLIENT)
            for (i = 0; i < NET_PEERS; i++) {
                struct net_peer *p = &g_net.p[i];
                if (!p->used || p->gone) continue;
                if (now - p->heard > 8000) { net_drop(p, "does not answer any more"); continue; }
                if (now - p->pinged > 400) { p->pinged = now; net_out(&p->a, NP_PING, p->token, &now, 8); }
                if (p->out_una != p->out_next && now - p->sent > max(40.0, p->rtt)) net_send_data(p);
                if (g_net.ready && now - p->sent > 12) {
                    if (g_net.mode == NET_CLIENT) { if (p->ack < g_net.have) net_send_input(); }
                    else if (p->inrace && p->ack < g_net.next) net_send_sets(p);
                }
            }
        LeaveCriticalSection(&g_net.cs);
        if (resolve) {                               /* may take seconds: not under the lock */
            struct sockaddr_in a;
            int ok = net_resolve(target, &a);
            EnterCriticalSection(&g_net.cs);
            if (g_net.mode == NET_JOINING && !g_net.p[0].used) {
                if (!ok) { strcpy(g_net.error, "That address was not found"); g_net.mode = NET_BROWSE; }
                else {
                    memset(&g_net.p[0], 0, sizeof g_net.p[0]);
                    g_net.p[0].used = 1; g_net.p[0].a = a; g_net.p[0].nonce = net_random();
                    g_net.join_t0 = net_ms(); g_net.join_sent = 0;
                }
            }
            LeaveCriticalSection(&g_net.cs);
        }
    }
    return 0;
}

/* ---- the router (UPnP), only when the player switched it on ------------------------------- */
static void net_router_do(int open, int port)
{
    static const GUID clsid = { 0xAE1E00AA, 0x3FD5, 0x403C, { 0x8A, 0x27, 0x2B, 0xBD, 0xC3, 0x0C, 0xD0, 0xE1 } };
    static const GUID iid = { 0xB171C812, 0xCC76, 0x485A, { 0x94, 0xD8, 0xB6, 0xB3, 0xA2, 0x79, 0x4E, 0x99 } };
    IUPnPNAT *nat = NULL;
    IStaticPortMappingCollection *col = NULL;
    IStaticPortMapping *map = NULL;
    BSTR udp = SysAllocString(L"UDP"), what = SysAllocString(L"Motor Mash: ReMashed");
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (open) strcpy(g_net_wan, "Asking the router...");
    if (SUCCEEDED(CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &iid, (void **)&nat)) && nat &&
        SUCCEEDED(IUPnPNAT_get_StaticPortMappingCollection(nat, &col)) && col) {
        if (!open) IStaticPortMappingCollection_Remove(col, port, udp);
        else {
            SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);          /* our address on the way out; nothing is sent */
            struct sockaddr_in a; int al = sizeof a;
            WCHAR me[32];
            BSTR lan, wan = NULL;
            memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(53); a.sin_addr.s_addr = inet_addr("192.0.2.1");
            connect(s, (struct sockaddr *)&a, sizeof a); getsockname(s, (struct sockaddr *)&a, &al); closesocket(s);
            MultiByteToWideChar(CP_ACP, 0, inet_ntoa(a.sin_addr), -1, me, 32);
            lan = SysAllocString(me);
            if (SUCCEEDED(IStaticPortMappingCollection_Add(col, port, udp, port, lan, VARIANT_TRUE, what, &map)) && map) {
                IStaticPortMapping_get_ExternalIPAddress(map, &wan);
                snprintf(g_net_wan, sizeof g_net_wan, "Internet: %ls:%d", wan ? wan : L"?", port);
                if (wan) SysFreeString(wan);
                IStaticPortMapping_Release(map);
                g_net.up = port;
            } else strcpy(g_net_wan, "Router refused: open the port by hand");
            SysFreeString(lan);
        }
    } else if (open) strcpy(g_net_wan, "No UPnP router: open the port by hand");
    if (col) IStaticPortMappingCollection_Release(col);
    if (nat) IUPnPNAT_Release(nat);
    SysFreeString(udp); SysFreeString(what);
    CoUninitialize();
    log_msg("net: router %s", open ? (g_net.up ? "opened the port" : "did not open the port") : "asked to close the port");
}
static DWORD WINAPI net_router_open(LPVOID port) { net_router_do(1, (int)(INT_PTR)port); return 0; }
static DWORD WINAPI net_router_close(LPVOID port) { net_router_do(0, (int)(INT_PTR)port); return 0; }

/* ---- opening and closing ------------------------------------------------------------------- */
static void net_close(void)
{
    int i, k;
    HANDLE t;
    if (g_net.mode == NET_OFF) return;
    if (g_net.thread) { g_net.stop = 1; WaitForSingleObject(g_net.thread, 12000); CloseHandle(g_net.thread); g_net.thread = NULL; }
    for (k = 0; k < 3; k++)
        for (i = 0; i < NET_PEERS; i++)
            if (g_net.p[i].used && !g_net.p[i].gone && g_net.p[i].token) {
                struct net_hdr h;
                h.magic = NET_MAGIC; h.type = NP_BYE; h.token = g_net.p[i].token;
                sendto(g_net.s, (char *)&h, sizeof h, 0, (struct sockaddr *)&g_net.p[i].a, sizeof g_net.p[i].a);
            }
    closesocket(g_net.s);
    if (g_net.up && (t = CreateThread(NULL, 0, net_router_close, (LPVOID)(INT_PTR)g_net.up, 0, NULL))) { WaitForSingleObject(t, 3000); CloseHandle(t); }
    g_net.up = 0;
    g_net.mode = NET_OFF; g_net.ready = g_net.racing = g_net.open = g_net.now_on = 0;
    memset(g_net.p, 0, sizeof g_net.p);
    g_net_wan[0] = 0;
    log_msg("net: closed");
}

static int net_open(int mode)                        /* NET_BROWSE or NET_HOST */
{
    static int started;
    struct sockaddr_in a;
    char own[64];
    int k, on = 1;
    u_long nb = 1;
    WSADATA w;
    net_close();
    if (!started) { if (WSAStartup(MAKEWORD(2, 2), &w)) return 0; InitializeCriticalSection(&g_net.cs); started = 1; }
    g_net.s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_net.s == INVALID_SOCKET) return 0;
    setsockopt(g_net.s, SOL_SOCKET, SO_BROADCAST, (char *)&on, sizeof on);
    ioctlsocket(g_net.s, FIONBIO, &nb);
    memset(&a, 0, sizeof a); a.sin_family = AF_INET;
    if (GetEnvironmentVariableA("MMCDA_NETBIND", own, sizeof own)) a.sin_addr.s_addr = inet_addr(own);
    for (k = 0; k < 4; k++) {                        /* another copy here may have the port: a few more are tried, and looked at */
        g_net.bound = mode == NET_HOST ? g_net.port + k : 0;
        a.sin_port = htons((WORD)g_net.bound);
        if (!bind(g_net.s, (struct sockaddr *)&a, sizeof a)) break;
    }
    if (k == 4) { log_msg("net: no port to bind (%d)", WSAGetLastError()); closesocket(g_net.s); return 0; }
    g_net.in_r = g_net.in_w = 0; g_net.race = 0; g_net.lost = g_net.stop = 0; g_net.error[0] = 0;
    g_net.ready = g_net.racing = g_net.alone = 0;
    memset(g_net_found, 0, sizeof g_net_found);
    g_net.mode = mode;
    g_net.thread = CreateThread(NULL, 0, net_thread, NULL, 0, NULL);
    SetThreadPriority(g_net.thread, THREAD_PRIORITY_ABOVE_NORMAL);
    if (mode == NET_HOST) {
        log_msg("net: hosting on UDP port %d", g_net.bound);
        if (g_net_router && !GetEnvironmentVariableA("MMCDA_NETBIND", NULL, 0)) {
            HANDLE t = CreateThread(NULL, 0, net_router_open, (LPVOID)(INT_PTR)g_net.bound, 0, NULL);
            if (t) CloseHandle(t);
        }
    }
    return 1;
}

static void net_join(const char *addr)
{
    EnterCriticalSection(&g_net.cs);
    g_net.error[0] = 0; g_net.p[0].used = 0;
    strncpy(g_net.target, addr, sizeof g_net.target - 1);
    g_net.mode = NET_JOINING;
    LeaveCriticalSection(&g_net.cs);
}

/* the game's side of it: what its Connect window (0x4296F0) did once connected */
static void net_enter(int host)
{
    N_ISHOST = host;
    N_MYID = 1;
    N_HUMANS = 1;
    ((void (__cdecl *)(void))0x00429140)();          /* player table, online on */
    N_STATE = 1; N_READY = 2; N_INRACE = 0;
}

/* ---- the game's send and receive ------------------------------------------------------------ */
static int net_num_of(int id) { int i; for (i = 1; i < 4; i++) if (N_TAB(i, 1) && N_TAB(i, 0) == id) return i; return 0; }
static struct net_peer *net_peer_id(int id) { int i; for (i = 0; i < NET_PEERS; i++) if (g_net.p[i].used && g_net.p[i].id == id) return &g_net.p[i]; return NULL; }

static DWORD net_track_crc(int t)                    /* the map both machines must have alike */
{
    char path[MAX_PATH];
    const char *name = t >= 0 && t < 96 ? ((const char **)0x0043F040)[t] : NULL;
    HANDLE f;
    DWORD h = 2166136261u, n, i;
    BYTE b[4096];
    if (!name) return 0;
    snprintf(path, sizeof path, "%sTrack\\%s.map", g_dir, name);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { log_msg("net: no map file for %s", name); return 0; }
    while (ReadFile(f, b, sizeof b, &n, NULL) && n) for (i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    CloseHandle(f);
    return h;
}

static void net_race_reset(DWORD race, int delay)    /* lock held; both sides, before the first packet of a race */
{
    int i, k;
    g_net.race = race; g_net.delay = delay;
    g_net.step = g_net.next = g_net.have = 0; g_net.alone = g_net.desync = g_net.told = g_net.cpu = 0;
    g_net.waits = 0; g_net.waited = g_net.wait_t0 = g_net.esc_t0 = 0;
    for (i = 0; i < NET_PEERS; i++) {
        struct net_peer *p = &g_net.p[i];
        p->have = p->ack = p->hash_step = 0; p->hash_new = 0; p->inrace = p->used && !p->gone;
    }
    for (k = 0; k < NET_RING; k++) for (i = 0; i < 4; i++) { memset(&g_net.own[k][i], 0, sizeof(struct net_in)); g_net.own[k][i].keys = 0x4000; }
    for (i = 0; i < 4; i++) {
        int v = N_DEV(i);
        g_net.owner[i] = -1;
        if (v > 0 && v < 8) g_net.owner[i] = 0;
        else if (v > 8 && N_ISHOST) {
            struct net_peer *p = net_peer_id(N_TAB(v & 7, 0));
            if (p) g_net.owner[i] = 1 + (int)(p - g_net.p);
        }
    }
    g_net.ready = 1;
}

static int __cdecl net_send(const void *m, int n, int to)
{
    int i, type = *(const int *)m;
    BYTE b[NET_MAXMSG];
    if (n < 4 || n > NET_MAXMSG - (int)sizeof(struct net_ext) || (g_net.mode != NET_HOST && g_net.mode != NET_CLIENT)) return 1;
    EnterCriticalSection(&g_net.cs);
    memcpy(b, m, n);
    if (g_net.mode == NET_HOST && type == 9) for (i = 0; i < NET_PEERS; i++) g_net.p[i].replied = 0;
    if (g_net.mode == NET_HOST && type == 11) {      /* go: the race's terms */
        struct net_ext *e = (struct net_ext *)(b + n);
        double worst = 0, tick = 1000.0 / k_speed_ticks[max(1, min(3, g_game_speed))];
        for (i = 0; i < NET_PEERS; i++) if (g_net.p[i].used && !g_net.p[i].gone) worst = max(worst, g_net.p[i].rtt + 2 * g_net.p[i].jit);
        e->race = g_net.race + 1;
        e->delay = (BYTE)max(2, min(10, (int)ceil((worst + 6) / tick) + 1));
        e->speed = (BYTE)max(1, min(3, g_game_speed)); e->lean = (BYTE)g_car_lean;
        e->track = (BYTE)N_TRACK; e->crc = net_track_crc(e->track);
        g_six_net.cars = min(NET_CARS, g_six_cars);          /* (if everybody's game can) */
        for (i = 0; i < NET_PEERS; i++) if (g_net.p[i].used && !g_net.p[i].gone) g_six_net.cars = min(g_six_net.cars, g_net.p[i].cars);
        e->cars = (BYTE)max(4, g_six_net.cars); e->seed = (BYTE)(net_random() % 12);
        for (i = 0; i < 2; i++) { e->extra[i] = (BYTE)g_extra[i]; g_six_net.extra[i] = e->extra[i]; }
        g_six_net.cars = e->cars; g_six_net.seed = e->seed;
        g_net.speed = e->speed; g_net.lean = e->lean;
        net_race_reset(e->race, e->delay);
        n += sizeof *e;
        log_msg("net: race %lu, worst round trip %.0f ms, delay %d steps", e->race, worst, e->delay);
    }
    for (i = 0; i < NET_PEERS; i++)
        if (g_net.p[i].used && (!to || g_net.mode == NET_CLIENT || g_net.p[i].id == to)) net_queue(&g_net.p[i], b, n);
    LeaveCriticalSection(&g_net.cs);
    return 1;
}

static int net_in_range(const int *b, int from, int to, int lo, int hi)   /* bytes from..to of a block */
{ int i; for (i = from / 4; i < to / 4; i++) if (b[i] < lo || b[i] > hi) return 0; return 1; }

/* may the game see this message? Numbers it uses as indexes are checked, or replaced by what we know. */
static int net_check(int id, int *m, int n)
{
    int i, num;
    if (n < 0x11) return 0;
    if (g_net.mode == NET_HOST) {
        num = net_num_of(id);
        if (m[0] == 1) return n == 0x14 && N_STATE == 2 && N_HUMANS < 4 && !num;
        if (!num) return 0;
        switch (m[0]) {
        case 3: return 1;
        case 5: case 6:                              /* more / fewer players on that machine: [2] before, [3] after */
            for (m[2] = i = 0; i < 4; i++) if (N_DEV(i) > 8 && (N_DEV(i) & 7) == num) m[2]++;
            m[1] = num;
            return n == 0x14 && m[3] >= 1 && m[3] <= 4 && (m[0] == 5 ? m[3] > m[2] : m[3] < m[2]);
        case 7:                                      /* player [1] takes character [2], named [3] [4] */
            if (n != 0x14 || m[1] < 0 || m[1] > 3 || m[2] < 0 || m[2] > 11 || N_DEV(m[1]) <= 8 || (N_DEV(m[1]) & 7) != num) return 0;
            for (i = 12; i < 20; i++) { signed char *c = (signed char *)m + i; if (*c && *c < 32) *c = '.'; }
            return 1;
        case 8: case 14: case 15: m[1] = num; return n == 0x14;
        case 10: {
            struct net_peer *p = net_peer_id(id);
            if (n != 0x11 || N_RECORDS <= 0 || !p || p->replied) return 0;
            p->replied = 1;
            return 1; }
        }
        return 0;
    }
    switch (m[0]) {
    case 2: return n == 0x14 && N_STATE == 2 && m[1] >= 1 && m[1] <= 3;
    case 4:                                          /* the whole settings block */
        if (n != 0x218 || N_STATE < 3 ||
            m[0x24 / 4] < 1 || m[0x24 / 4] > 4 || m[0x28 / 4] < 0 || m[0x28 / 4] > 4 ||
            !net_in_range(m, 0x2C, 0x3C, 0, 0x1F) || !net_in_range(m, 0x3C, 0xAC, 0, 11) || !net_in_range(m, 0xAC, 0x10C, 0, 100000) ||
            m[0x17C / 4] < 0 || m[0x17C / 4] > 5 || !net_in_range(m, 0x180, 0x198, 0, 64) ||
            !net_in_range(m, 0x198, 0x1B0, 0, 95) || !net_in_range(m, 0x1B0, 0x1C8, 0, 64) || !net_in_range(m, 0x1C8, 0x218, -1, 4096)) return 0;
        for (i = 0; i < 12; i++) {
            signed char *c = (signed char *)m + 0x10C + i * 9; int k;
            c[8] = 0;
            for (k = 0; k < 8 && c[k]; k++) if (c[k] < 32) c[k] = '.';
        }
        return 1;
    case 9: return n == 0x14 && N_STATE == 4;
    case 12: return n == 0x14;
    case 11: {
        struct net_ext *e = (struct net_ext *)((BYTE *)m + 0x11);
        if (n != 0x11 + (int)sizeof *e || N_STATE != 5 || e->delay < 1 || e->delay > 20 || e->speed < 1 || e->speed > 3 || e->lean > 100 || e->track > 95 ||
            e->cars < 4 || e->cars > g_six_cars || e->extra[0] > 15 || e->extra[1] > 15 || e->seed > 11) return 0;
        if (net_track_crc(e->track) != e->crc) {
            net_notice("The host's track is not the same here");
            g_net.lost = 1;
            return 0;
        }
        g_six_net.cars = e->cars; g_six_net.seed = e->seed; g_six_net.extra[0] = e->extra[0]; g_six_net.extra[1] = e->extra[1];
        g_net.speed = e->speed; g_net.lean = e->lean;
        net_race_reset(e->race, e->delay);
        return 1; }
    }
    return 0;
}

static int g_net_left;                               /* a "player leaves" is being handled */
static int __cdecl net_recv(int wait)
{
    int got = 0;
    (void)wait;                                      /* only the original's race and goodbye waited */
    if (g_net.mode != NET_HOST && g_net.mode != NET_CLIENT) return 0;
    EnterCriticalSection(&g_net.cs);
    while (!got && g_net.in_r != g_net.in_w) {
        struct net_msg *q = &g_net.inq[g_net.in_r & 63];
        g_net.in_r++;
        if (q->len <= 0x240 && net_check(q->id, (int *)q->b, q->len)) {
            memcpy((void *)0x0054AB10, q->b, q->len);
            N_SENDER = q->id;
            got = 1;
            if (*(int *)q->b == 14) g_net_left = q->id;
        } else if (*(int *)q->b == 14) {             /* left before the game knew them */
            struct net_peer *p = net_peer_id(q->id);
            if (p && p->gone) p->used = 0;
        } else log_msg("net: message %d (%d bytes, state %d) left out", *(int *)q->b, q->len, N_STATE);
    }
    LeaveCriticalSection(&g_net.cs);
    return got;
}

static int __cdecl net_game_close(void) { net_close(); return 1; }      /* 0x428F70 */
static int __cdecl net_yes(void) { return 1; }                          /* 0x4294A0: stand-in players kept others out */
static int __cdecl net_no(void) { return 0; }                           /* 0x428E10: start from a DirectPlay lobby */

/* ---- the race --------------------------------------------------------------------------------- */
static int net_local_slot(void) { return g_net.racing ? g_net.slot : 0; }
static int net_speed(void) { return g_net.racing ? g_net.speed : g_game_speed; }
static int net_lean(void) { return g_net.racing ? g_net.lean : g_car_lean; }

/* the next step can't run yet */
static int net_waiting(void) { return g_net.racing && !g_net.alone && g_net.step >= g_net.next; }

/* the analog amounts that count in this step for a player; 0 = offline, use the controller */
static int net_analog(int slot, struct car_analog *a)
{
    if (!g_net.racing) return 0;
    memset(a, 0, sizeof *a);
    if (slot >= 0 && slot < 4 && g_net.now_on && !(g_net.cpu & (1 << slot))) {
        const struct net_in *in = &g_net.now[slot];
        if (!(in->flags & 4)) {
            a->steer_on = in->flags & 1; a->throttle_on = in->flags & 2;
            a->steer = in->steer / 127.0f; a->accel = in->accel / 255.0f; a->brake = in->brake / 255.0f;
        }
    }
    return 1;
}

static void net_race_begin(void)
{
    int i;
    EnterCriticalSection(&g_net.cs);
    g_net.slot = 0;
    for (i = 3; i >= 0; i--) if (g_net.owner[i] == 0) g_net.slot = i;
    g_net.mynum = N_MYNUM;
    N_MYNUM = g_net.slot;                            /* the race uses it as "my car" (camera, lap counter) */
    g_net.have = g_net.delay;                        /* nobody presses anything in the first steps */
    g_net.racing = 1;
    if (g_net.mode == NET_HOST) net_build(); else net_send_input();
    LeaveCriticalSection(&g_net.cs);
    car_turn_reset();
    log_msg("net: race %lu begins, player %d here", g_net.race, g_net.slot + 1);
}

static void net_race_end(void)
{
    EnterCriticalSection(&g_net.cs);
    g_net.racing = 0; g_net.now_on = 0;
    N_MYNUM = g_net.mynum;
    if (g_net.mode == NET_CLIENT) g_net.ready = 0;   /* the host goes on until the others have the last steps */
    LeaveCriticalSection(&g_net.cs);
    log_msg("net: race over after %lu steps, waited %d times, %.0f ms in all%s", g_net.step, g_net.waits, g_net.waited, g_net.desync ? ", OUT OF STEP" : "");
}

/* called while waiting: give up on somebody who answers but never gets there */
static void net_wait_check(double waited)
{
    int k;
    double limit = g_net.step <= (DWORD)g_net.delay + 1 ? 60000 : 20000;        /* loading may take a while */
    if (waited < limit) return;
    EnterCriticalSection(&g_net.cs);
    for (k = 0; k < NET_PEERS; k++)
        if (g_net.p[k].used && !g_net.p[k].gone && (g_net.mode == NET_CLIENT || (g_net.p[k].inrace && g_net.p[k].have <= g_net.next)))
            net_drop(&g_net.p[k], "is stuck");
    LeaveCriticalSection(&g_net.cs);
}

/* test (MMCDA_NETBOT=<seed>): somebody who drives like a person, only worse */
static void net_bot(struct net_in *me)
{
    static int seed = -1, left, keys, steer, accel;
    char v[16];
    if (seed < 0) { seed = GetEnvironmentVariableA("MMCDA_NETBOT", v, sizeof v) ? atoi(v) : 0; g_net_rnd = seed * 7919u + 1; }
    if (!seed) return;
#define BOT_RND(n) ((g_net_rnd = g_net_rnd * 1103515245u + 12345u, (int)((g_net_rnd >> 16) & 0x7FFF)) % (n))
    if (left-- <= 0) {
        left = 3 + BOT_RND(25);
        keys = BOT_RND(10) ? 0x40 : BOT_RND(2) ? 0x80 : 0;
        steer = BOT_RND(255) - 127; accel = 90 + BOT_RND(166);
        if (abs(steer) > 30) keys |= steer > 0 ? 0x2000 : 0x8000;
        if (BOT_RND(4) == 0) keys |= 0x1001;
    }
    me->keys = (WORD)(keys | (keys & 0x1000 ? 0 : 0x4000)); me->steer = (signed char)steer; me->accel = me->brake = (BYTE)accel;
    me->flags = seed & 1 ? 3 : 0;                    /* odd: a controller, even: a keyboard */
}

static void net_sample(struct net_in *me, int paused)   /* lock held */
{
    int i;
    for (i = 0; i < 4; i++) {
        memset(&me[i], 0, sizeof me[i]); me[i].keys = 0x4000;
        if (g_net.owner[i] != 0) continue;
        if (paused) { me[i].keys = i == g_net.slot ? (WORD)N_KEYS(0) : 0; me[i].flags = 4; continue; }
        me[i].keys = (WORD)N_KEYS(i);
        net_bot(&me[i]);
        if (i == g_net.slot) me[i].keys |= (WORD)(N_KEYS(0) & 0x200);        /* Esc, whatever the device */
        if (N_DEV(i) == 4) {                         /* the controller's analog amounts */
            if (g_an_steer_on) { me[i].flags |= 1; me[i].steer = (signed char)(max(-1.0f, min(1.0f, g_an_steer)) * 127); }
            if (g_an_throttle_on) {
                me[i].flags |= 2;
                me[i].accel = (BYTE)(max(0.0f, min(1.0f, g_an_accel)) * 255); me[i].brake = (BYTE)(max(0.0f, min(1.0f, g_an_brake)) * 255);
            }
        }
    }
}

static void net_compare(DWORD s)                     /* host, lock held: are they all in the same race? */
{
    int k;
    for (k = 0; k < NET_PEERS; k++) {
        struct net_peer *p = &g_net.p[k];
        if (!p->used || !p->inrace || !p->hash_new || p->hash_step > s) continue;
        p->hash_new = 0;
        if (p->hash_step + NET_RING > s && p->hash != g_net.hash[p->hash_step % NET_RING] && !g_net.desync) {
            log_msg("net: OUT OF STEP with %s at step %lu (%08lX, here %08lX)", p->name, p->hash_step, p->hash, g_net.hash[p->hash_step % NET_RING]);
            g_net.desync = 1;
        }
    }
}

static void net_exchange(void)
{
    DWORD s = g_net.step;
    struct net_set set;
    int i, paused = N_PAUSE != 0;
    g_net.hash[s % NET_RING] = testaid_hash();
    ((void (__cdecl *)(void))0x00412D90)();          /* this machine's buttons */

    EnterCriticalSection(&g_net.cs);
    net_sample(g_net.own[(s + g_net.delay) % NET_RING], paused);
    g_net.have = s + g_net.delay + 1;
    if (g_net.mode == NET_HOST) { net_compare(s); net_build(); }
    else if (!g_net.alone) {
        if (!(s & 15)) { g_net.p[0].hash_step = s; g_net.p[0].hash = g_net.hash[s % NET_RING]; }
        net_send_input();
    }
    if (paused && g_net.mode == NET_CLIENT && !g_net.alone) {                 /* holding Esc leaves the others' race */
        if (!(N_KEYS(0) & 0x200)) g_net.esc_t0 = 0;
        else if (!g_net.esc_t0) g_net.esc_t0 = net_ms();
        else if (net_ms() - g_net.esc_t0 > 1500) { net_drop(&g_net.p[0], "goes on without you"); g_net.next = s; }
    }
    LeaveCriticalSection(&g_net.cs);

    /* normally the limiter has waited already (net_hold), with the picture kept alive */
    if (net_waiting()) {
        double t0 = net_ms();
        MSG msg;
        while (net_waiting() && !g_net.lost) { PeekMessageA(&msg, NULL, 0, 0, PM_NOREMOVE); net_wait_check(net_ms() - t0); Sleep(1); }
    }
    EnterCriticalSection(&g_net.cs);
    if (g_net.lost && g_net.next <= s) g_net.alone = 1;
    if (!g_net.alone) set = g_net.set[s % NET_RING];
    else {                                           /* the host is gone: this race goes on here alone */
        memset(&set, 0, sizeof set);
        for (i = 0; i < 4; i++) {
            set.in[i] = g_net.own[s % NET_RING][i];
            if (i < N_HUMANS && g_net.owner[i] != 0) set.cpu |= 1 << i;
        }
        g_net.next = s + 1;
    }
    g_net.step = s + 1;
    LeaveCriticalSection(&g_net.cs);

    if ((set.flags & 1) && !g_net.told) { g_net.told = g_net.desync = 1; net_notice("The computers disagree: results may differ"); }
    for (i = 0; i < 4; i++) if (((set.cpu & ~g_net.cpu) & (1 << i)) && !g_net.alone) net_notice("Player %d has left: the computer drives", i + 1);
    g_net.cpu |= set.cpu;
    if (s > 0)                                       /* at step 0 the cars are not there yet */
        for (i = 0; i < CAR_COUNT && i < 4; i++)
            if (CAR_SLOT(i) >= 0 && CAR_SLOT(i) < 4 && (g_net.cpu & (1 << CAR_SLOT(i)))) CAR_I(CAR_REC(i), 0x3E8) = 1;

    if (paused) {   /* the first player works the pause menu; the others can only go on from it */
        unsigned v = set.in[0].flags & 4 ? set.in[0].keys : 0;
        for (i = 1; i < 4; i++)
            if ((set.in[i].flags & 4) && (g_net.alone || ((set.in[i].keys & 0x1001) && G_I32(0x00507B78) == 0))) v |= g_net.alone ? set.in[i].keys : 0x1000;
        N_KEYS(0) = v;
        for (i = 1; i < 4; i++) N_KEYS(i) = 0x4000;
    } else {
        unsigned stop = 0;
        for (i = 0; i < 4; i++) {
            unsigned v = (set.in[i].flags & 4) || (g_net.cpu & (1 << i)) ? 0x4000 : set.in[i].keys;
            stop |= v & 0x200;
            N_KEYS(i) = v;
        }
        N_KEYS(0) |= stop;
    }
    memcpy(g_net.now, set.in, sizeof g_net.now);
    g_net.now_on = !paused;
}

/* from the limiter (interp.h): true while the next step has to wait */
static int net_hold(void)
{
    double now;
    if (!g_net.racing) return 0;
    now = net_ms();
    if (!net_waiting() || g_net.lost) {
        if (g_net.wait_t0) { g_net.waits++; g_net.waited += now - g_net.wait_t0; g_net.wait_t0 = 0; }
        return 0;
    }
    if (!g_net.wait_t0) g_net.wait_t0 = now;
    net_wait_check(now - g_net.wait_t0);
    return 1;
}

/* ---- every frame (0x4126A0) ------------------------------------------------------------------- */
typedef void (__cdecl *PFN_NV)(void);
static PFN_NV g_netstep_orig;

static void net_leave(void)                          /* back to playing offline (menus) */
{
    ((PFN_NV)0x0040EE00)();                          /* closes, reloads the own settings */
    N_STATE = 1; N_INRACE = 0; N_RECORDS = 0;
    N_TYPE = ((int (__cdecl *)(int))0x00411870)(N_TYPE);
    N_PAGE = 2;
    g_net.lost = g_net.alone = 0;
}

static void __cdecl net_step(void)
{
    if (!N_ONLINE) { g_netstep_orig(); return; }
    if (N_STATE == 0) {
        g_net.open = 0;
        if (!N_INRACE) {
            if (N_MENU) {                            /* on the way into the race */
                if (g_net.lost) { net_leave(); g_netstep_orig(); return; }
                N_KEYS(0) = 0;
                return;
            }
            N_INRACE = 1;
            net_race_begin();
        } else if (N_MENU) {                         /* the race is over */
            net_race_end();
            if (g_net.lost || g_net.alone) net_leave();
            g_netstep_orig();
            return;
        }
        net_exchange();
        return;
    }
    if (g_net.lost) { net_leave(); g_netstep_orig(); return; }
    g_net_left = 0;
    g_netstep_orig();
    if (g_net_left) {                                /* things the original did not think of when somebody leaves */
        struct net_peer *p = net_peer_id(g_net_left);
        int i, ready = 1;
        for (i = 0; i < 4; i++) if (N_DEV(i) >= 0x10) ready = 0;
        if (N_READY) N_READY = N_CLIENTS <= 0 ? 0 : ready ? 3 : 2;
        if (p && N_RECORDS > 0 && !p->replied && --N_RECORDS == 0) N_STATE = 0;
        if (p) p->used = 0;
        g_net_left = 0;
    }
    g_net.open = g_net.mode == NET_HOST && N_STATE == 2 && N_MENU && N_PAGE != 0x16;
}
