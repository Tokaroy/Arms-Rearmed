// Local play between PCs: ARMS's Local mode (the Switch's local wireless, nn::ldn) over the PCs' own network, and the
// sockets the game's netcode uses (bsd) as the host's.
//
// ldn: a lobby is the host's: other PCs find it with a UDP request to port LAN_PORT (a broadcast on this network,
// and / or sent to the addresses in the settings' lan_peer), answered with the lobby's network info, and join it
// over TCP on the same port. The host keeps the node list and sends every change (players in and out, the game's
// advertise data) to the PCs that joined. Each PC's address on the network is its "local wireless" address, so the
// game's netcode talks to the others straight through bsd, as over the consoles' own network. Settings (Settings
// lan_*): lan_play auto / direct / off, lan_peer (the other PC's address), lan_address (this PC's: needed only with
// several networks - a VPN - and for two copies on one PC, which then bind their own loopback address: tests).
//
// bsd: the game's sockets are host sockets (IPv4 TCP / UDP), non-blocking underneath; a blocking call waits for its
// socket in slices. On the guest side addresses (sockaddr with its length byte), option numbers and message flags
// are FreeBSD's; errno values and fcntl's O_NONBLOCK (0x800) are Linux's.
//
// The wire formats here are this project's own (both sides run ARMS Rearmed), not a console's.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <netdb.h>
#endif
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#undef IN  // (Windows' empty annotations: ipc.h's payload macros)
#undef OUT

#include "../hle.h"
#include "../ipc.h"
#include "../settings.h"
#include "../ui/menu.h"

#define LAN_PORT 41452  // the lobby port (UDP: finding lobbies; TCP: joining one)
#define ARMS_LCID 0x01009B500007C000ll  // (the game's local communication id: its title id)

// ------------------------------------------------------------------ host sockets
#ifdef _WIN32
typedef SOCKET hsock;
#define HS_BAD INVALID_SOCKET
typedef WSAPOLLFD hpollfd;
static int hs_err(void) { return WSAGetLastError(); }
static void hs_close(hsock s) { closesocket(s); }
static int hs_poll(hpollfd *f, unsigned n, int ms) { return WSAPoll(f, n, ms); }
#define HS_WOULDBLOCK(e) ((e) == WSAEWOULDBLOCK)
#define HS_POLL_IN POLLRDNORM
#define HS_POLL_OUT POLLWRNORM
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
typedef int hsock;
#define HS_BAD (-1)
typedef struct pollfd hpollfd;
static int hs_err(void) { return errno; }
static void hs_close(hsock s) { close(s); }
static int hs_poll(hpollfd *f, unsigned n, int ms) { return poll(f, n, ms); }
#define HS_WOULDBLOCK(e) ((e) == EAGAIN || (e) == EWOULDBLOCK)
#define HS_POLL_IN POLLIN
#define HS_POLL_OUT POLLOUT
#endif

static void net_startup(void) {
#ifdef _WIN32
    static atomic_int done;
    if (!atomic_exchange(&done, 1)) {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
    }
#endif
}
static void hs_nonblock(hsock s) {
#ifdef _WIN32
    u_long one = 1;
    ioctlsocket(s, FIONBIO, &one);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}
// A new non-blocking host socket (UDP: a refused datagram doesn't fail the next receive - Windows' ICMP reset)
static hsock hs_socket(int type, int proto) {
    net_startup();
    hsock s = socket(AF_INET, type, proto);
    if (s == HS_BAD) return s;
    hs_nonblock(s);
#ifdef _WIN32
    if (type == SOCK_DGRAM) {
        BOOL off = FALSE;
        DWORD n = 0;
        WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &n, NULL, NULL);
    }
#endif
    return s;
}
// Waits until s is readable (write: writable). 1 ready, 0 timed out, -1 error
static int hs_wait(hsock s, bool write, int ms) {
    hpollfd p = {.fd = s, .events = (short)(write ? HS_POLL_OUT : HS_POLL_IN)};
    int r = hs_poll(&p, 1, ms);
    return r < 0 ? -1 : r > 0;
}
static struct sockaddr_in sin_of(uint32_t ip, uint16_t port) {  // (ip, port: host order)
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    a.sin_port = htons(port);
    return a;
}
static void ip_str(uint32_t ip, char *out, size_t n) {
    snprintf(out, n, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}
static uint32_t ip_parse(const char *s) {  // (host order; 0: not an address)
    unsigned a, b, c, d;
    char tail;
    if (!s || sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return 0;
    return a << 24 | b << 16 | c << 8 | d;
}

// The guest's errno for a host socket error: Linux's numbers (what nn::socket and the game's netcode use - Pia's
// receive maps 11 to "nothing yet" and anything it doesn't know to a fatal error)
static uint32_t bsd_errno(int e) {
#ifdef _WIN32
#define E(host, g) case host: return g;
    switch (e) {
    E(WSAEWOULDBLOCK, 11) E(WSAEINPROGRESS, 115) E(WSAEALREADY, 114) E(WSAENOTSOCK, 88) E(WSAEDESTADDRREQ, 89)
    E(WSAEMSGSIZE, 90) E(WSAEPROTOTYPE, 91) E(WSAENOPROTOOPT, 92) E(WSAEPROTONOSUPPORT, 93) E(WSAEOPNOTSUPP, 95)
    E(WSAEAFNOSUPPORT, 97) E(WSAEADDRINUSE, 98) E(WSAEADDRNOTAVAIL, 99) E(WSAENETDOWN, 100) E(WSAENETUNREACH, 101)
    E(WSAENETRESET, 102) E(WSAECONNABORTED, 103) E(WSAECONNRESET, 104) E(WSAENOBUFS, 105) E(WSAEISCONN, 106)
    E(WSAENOTCONN, 107) E(WSAESHUTDOWN, 108) E(WSAETIMEDOUT, 110) E(WSAECONNREFUSED, 111) E(WSAEHOSTDOWN, 112)
    E(WSAEHOSTUNREACH, 113) E(WSAEINVAL, 22) E(WSAEBADF, 9) E(WSAEINTR, 4) E(WSAEACCES, 13) E(WSAEFAULT, 14)
    E(WSAEMFILE, 24)
    }
#else
#define E(host, g) case host: return g;
    switch (e) {
    E(EAGAIN, 11) E(EINPROGRESS, 115) E(EALREADY, 114) E(ENOTSOCK, 88) E(EDESTADDRREQ, 89) E(EMSGSIZE, 90)
    E(EPROTOTYPE, 91) E(ENOPROTOOPT, 92) E(EPROTONOSUPPORT, 93) E(EOPNOTSUPP, 95) E(EAFNOSUPPORT, 97)
    E(EADDRINUSE, 98) E(EADDRNOTAVAIL, 99) E(ENETDOWN, 100) E(ENETUNREACH, 101) E(ENETRESET, 102)
    E(ECONNABORTED, 103) E(ECONNRESET, 104) E(ENOBUFS, 105) E(EISCONN, 106) E(ENOTCONN, 107) E(ESHUTDOWN, 108)
    E(ETIMEDOUT, 110) E(ECONNREFUSED, 111) E(EHOSTDOWN, 112) E(EHOSTUNREACH, 113) E(EINVAL, 22) E(EBADF, 9)
    E(EINTR, 4) E(EACCES, 13) E(EFAULT, 14) E(EMFILE, 24) E(EPIPE, 32)
    }
#endif
#undef E
    return 22;
}
enum { B_EBADF = 9, B_EINVAL = 22, B_EAGAIN = 11, B_EINPROGRESS = 115, B_EAFNOSUPPORT = 97, B_EOPNOTSUPP = 95,
       B_ETIMEDOUT = 110, B_ENOENT = 2, B_EMFILE = 24 };

// ------------------------------------------------------------------ this PC on the network
static struct {
    uint32_t self_ip, mask;  // this PC's local play address and its network's mask (host order)
    uint32_t bind_ip;        // lan_address given: the game's sockets bound to it (else 0: bound as the game asks)
} N;

static int peers_of(uint32_t *out, int max) {  // the addresses in lan_peer
    char buf[sizeof g_settings.lan_peer];
    strlcpy(buf, g_settings.lan_peer, sizeof buf);
    int n = 0;
    for (char *t = strtok(buf, " ,;"); t && n < max; t = strtok(NULL, " ,;"))
        if (ip_parse(t)) out[n++] = ip_parse(t);
    return n;
}
// The address this PC's packets to dst leave from (0: no route)
static uint32_t route_from(uint32_t dst) {
    hsock s = hs_socket(SOCK_DGRAM, IPPROTO_UDP);
    if (s == HS_BAD) return 0;
    struct sockaddr_in a = sin_of(dst, 9), me;
    socklen_t l = sizeof me;
    uint32_t r = 0;
    if (connect(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&me, &l) == 0)
        r = ntohl(me.sin_addr.s_addr);
    hs_close(s);
    return r;
}
static void lan_address_refresh(void) {
    net_startup();
    N.bind_ip = ip_parse(g_settings.lan_address);
    const char *t = getenv("LARECOMP_LAN_ADDRESS");  // (test: two copies on one PC, 127.0.0.2 / 127.0.0.3)
    if (t && ip_parse(t)) N.bind_ip = ip_parse(t);
    uint32_t peer[4];
    int np = peers_of(peer, 4);
    N.self_ip = N.bind_ip;
    if (!N.self_ip && np) N.self_ip = route_from(peer[0]);  // (the way to the other PC)
    if (!N.self_ip) N.self_ip = route_from(0x0AFEFEFE);     // (the default route's; no packet is sent)
    if (!N.self_ip) {  // (no default route: this computer's first address that isn't loopback)
        char host[256];
        struct addrinfo hints = {.ai_family = AF_INET}, *res = NULL;
        if (!gethostname(host, sizeof host) && !getaddrinfo(host, NULL, &hints, &res))
            for (struct addrinfo *i = res; i && !N.self_ip; i = i->ai_next) {
                uint32_t a = ntohl(((struct sockaddr_in *)i->ai_addr)->sin_addr.s_addr);
                if (a >> 24 != 127) N.self_ip = a;
            }
        if (res) freeaddrinfo(res);
    }
    if (!N.self_ip) N.self_ip = 0x7F000001;
    N.mask = 0xFFFFFF00;  // (a /24: what most home networks are; only used to spot the game's broadcasts)
}

// (the menu's LAN Play page) this PC's address for local play, as the settings make it now
const char *lan_self_address(void) {
    static char buf[32];
    extern int lan_state(void);
    if (lan_state() == 0) lan_address_refresh();  // (in local play: the address in use, unchanged)
    if (N.self_ip >> 24 == 127 && !N.bind_ip) return "no network found";
    ip_str(N.self_ip, buf, sizeof buf);
    return buf;
}

// ------------------------------------------------------------------ ldn: the lobby
#define LDN_RESULT(desc) (203u | ((uint32_t)(desc) << 9))
enum { R_DISABLED = 22, R_BAD_STATE = 32, R_CONNECT_FAILED = 64, R_CONNECT_TIMEOUT = 66, R_REJECTED = 67,
       R_VERSION_LOW = 113, R_VERSION_HIGH = 114, R_TOO_MANY = 144 };
enum { ST_NONE = 0, ST_INITIALIZED, ST_AP, ST_AP_CREATED, ST_STATION, ST_STATION_CONNECTED, ST_ERROR };
enum { DR_NONE = 0, DR_BY_USER, DR_BY_SYSTEM, DR_DESTROYED_BY_USER, DR_DESTROYED_BY_SYSTEM, DR_REJECTED, DR_SIGNAL_LOST };
// NetworkInfo (0x480) offsets
enum { NI_SIZE = 0x480, NI_LCID = 0x00, NI_SCENE = 0x0A, NI_SESSION = 0x10, NI_BSSID = 0x20, NI_SSID = 0x26,
       NI_CHANNEL = 0x48, NI_LINK = 0x4A, NI_NETTYPE = 0x4B, NI_RANDOM = 0x50, NI_SECMODE = 0x60, NI_POLICY = 0x62,
       NI_VERSION = 0x63, NI_MAXNODES = 0x66, NI_NODES_N = 0x67, NI_NODES = 0x68, NI_ADV_SIZE = 0x26A, NI_ADV = 0x26C };
// NodeInfo (0x40) offsets
enum { NO_SIZE = 0x40, NO_IP = 0x00, NO_MAC = 0x04, NO_ID = 0x0A, NO_CONNECTED = 0x0B, NO_NAME = 0x0C, NO_VERSION = 0x2E };
// Messages: TCP (a header and its payload) and UDP (finding lobbies)
enum { MSG_MAGIC = 0x4C4D5241 /* "ARML" */, SCAN_ASK = 0x53524141 /* "AARS" */, SCAN_ANSWER = 0x52524141 /* "AARR" */,
       PROTO = 1 };
enum { M_JOIN = 1, M_INFO = 2, M_BYE = 3, M_REJECT = 4 };
typedef struct { uint32_t magic, type, len; } MsgHdr;
// JOIN: name (0x21), version s16 at 0x22, ip at 0x24, mac at 0x28: 0x30. REJECT: a result description (u32)

typedef struct {
    hsock s;
    uint8_t buf[2048];
    uint32_t n;
    uint32_t ip;  // (its address)
    bool joined;
} Peer;

static struct {
    pthread_mutex_t mu;
    int state, reason;
    uint8_t info[NI_SIZE];
    uint8_t netcfg[0x20], secparam[0x20];
    uint8_t updates[8];  // NodeLatestUpdate.state_change per node, until read
    KEvent *ev[8];
    int nev;
    // the host: its finding socket, its joining socket, the PCs (node 1..7 = sta[1..7]; until joined, any free one)
    hsock udp, lsn;
    Peer sta[8];
    // a station: its connection to the host
    Peer host;
    pthread_t thread;
    atomic_bool run;
    bool thread_on;
} L = {.mu = PTHREAD_MUTEX_INITIALIZER, .udp = HS_BAD, .lsn = HS_BAD};

static void ldn_slots_init(void) {  // (every socket slot empty - 0 is a socket on Windows)
    static bool done;
    if (done) return;
    done = true;
    for (int i = 0; i < 8; i++) L.sta[i].s = HS_BAD;
    L.host.s = HS_BAD;
}
int lan_state(void) { return L.state; }
static void ldn_signal(void) {  // (the game's state change events; L.mu held)
    pthread_mutex_lock(&g_klock);
    for (int i = 0; i < L.nev; i++) kernel_signal((KObject *)L.ev[i]);
    pthread_mutex_unlock(&g_klock);
}
static uint8_t *node(int i) { return L.info + NI_NODES + i * NO_SIZE; }
static uint32_t node_ip(const uint8_t *info, int i) { uint32_t v; memcpy(&v, info + NI_NODES + i * NO_SIZE + NO_IP, 4); return v; }
static void mac_of(uint32_t ip, uint8_t mac[6]) { mac[0] = 0x02, mac[1] = 0x00, mac[2] = ip >> 24, mac[3] = ip >> 16, mac[4] = ip >> 8, mac[5] = ip; }
static void random_bytes(uint8_t *p, int n) {
    static uint64_t x;
    if (!x) x = plat_now_ns() ^ ((uint64_t)time(NULL) << 20) ^ (uint64_t)(uintptr_t)&x;
    for (int i = 0; i < n; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        p[i] = (uint8_t)(x >> 24);
    }
}

static bool send_all(hsock s, const void *p, uint32_t n) {  // (non-blocking socket: waits up to 2 s in all)
    const char *c = p;
    uint64_t end = plat_now_ns() + 2000000000ull;
    while (n) {
        int r = send(s, c, (int)n, 0);
        if (r > 0) { c += r, n -= (uint32_t)r; continue; }
        if (r < 0 && !HS_WOULDBLOCK(hs_err())) return false;
        if (plat_now_ns() > end || hs_wait(s, true, 100) < 0) return false;
    }
    return true;
}
static bool msg_send(hsock s, uint32_t type, const void *p, uint32_t n) {
    MsgHdr h = {MSG_MAGIC, type, n};
    return send_all(s, &h, sizeof h) && (!n || send_all(s, p, n));
}
// Reads what's there into the peer's buffer: -1 closed / broken, else 0
static int peer_read(Peer *p) {
    for (;;) {
        if (p->n >= sizeof p->buf) return -1;  // (a message too big: not ours)
        int r = recv(p->s, (char *)p->buf + p->n, (int)(sizeof p->buf - p->n), 0);
        if (r > 0) { p->n += (uint32_t)r; continue; }
        if (r == 0) return -1;
        return HS_WOULDBLOCK(hs_err()) ? 0 : -1;
    }
}
// The next whole message in the peer's buffer (copied out; false: none yet; *bad: not one of ours)
static bool peer_next(Peer *p, MsgHdr *h, uint8_t *out, uint32_t cap, bool *bad) {
    *bad = false;
    if (p->n < sizeof *h) return false;
    memcpy(h, p->buf, sizeof *h);
    if (h->magic != MSG_MAGIC || h->len > cap) { *bad = true; return false; }
    if (p->n < sizeof *h + h->len) return false;
    memcpy(out, p->buf + sizeof *h, h->len);
    memmove(p->buf, p->buf + sizeof *h + h->len, p->n - sizeof *h - h->len);
    p->n -= (uint32_t)sizeof *h + h->len;
    return true;
}
static void peer_close(Peer *p) {
    if (p->s != HS_BAD) hs_close(p->s);
    memset(p, 0, sizeof *p);
    p->s = HS_BAD;
}

// ---- the host
static void host_send_info(void) {  // (the node list or the advertise data changed: to every PC in the lobby)
    for (int i = 1; i < 8; i++)
        if (L.sta[i].s != HS_BAD && L.sta[i].joined && !msg_send(L.sta[i].s, M_INFO, L.info, NI_SIZE))
            LOG("[lan] couldn't send the lobby to node %d\n", i);
}
static void host_drop(int i, bool tell) {  // (a PC leaves: its node goes, the others hear)
    Peer *p = &L.sta[i];
    if (p->joined) {
        char a[32];
        ip_str(p->ip, a, sizeof a);
        LOG("[lan] node %d (%s, %s) left the lobby\n", i, (const char *)node(i) + NO_NAME, a);
        memset(node(i), 0, NO_SIZE);
        L.info[NI_NODES_N]--;
        L.updates[i] |= 2;  // (Disconnect)
    }
    bool joined = p->joined;
    peer_close(p);
    if (joined && tell) {
        host_send_info();
        ldn_signal();
    }
}
static void host_join(int i, const uint8_t *j) {
    Peer *p = &L.sta[i];
    int16_t ver, own;
    uint32_t ip;
    memcpy(&ver, j + 0x22, 2), memcpy(&ip, j + 0x24, 4), memcpy(&own, node(0) + NO_VERSION, 2);
    uint32_t why = 0;
    if (L.info[NI_POLICY] == 1) why = R_REJECTED;
    else if (L.info[NI_NODES_N] >= (uint8_t)L.info[NI_MAXNODES]) why = R_TOO_MANY;
    else if (ver != own) why = ver < own ? R_VERSION_LOW : R_VERSION_HIGH;
    char a[32];
    ip_str(ip, a, sizeof a);
    if (why) {
        LOG("[lan] %s (%s) turned away: result %u (version %d, ours %d)\n", (const char *)j, a, why, ver, own);
        msg_send(p->s, M_REJECT, &why, 4);
        peer_close(p);
        return;
    }
    uint8_t *n = node(i);
    memset(n, 0, NO_SIZE);
    memcpy(n + NO_IP, &ip, 4);
    memcpy(n + NO_MAC, j + 0x28, 6);
    n[NO_ID] = (uint8_t)i, n[NO_CONNECTED] = 1;
    memcpy(n + NO_NAME, j, 0x20);
    memcpy(n + NO_VERSION, &ver, 2);
    L.info[NI_NODES_N]++;
    L.updates[i] |= 1;  // (Connect)
    p->joined = true, p->ip = ip;
    LOG("[lan] node %d: %s (%s) joined the lobby (%d of %d)\n", i, (const char *)j, a, L.info[NI_NODES_N], L.info[NI_MAXNODES]);
    char msg[160];
    snprintf(msg, sizeof msg, "Local play: %.32s joined from %s.", (const char *)j, a);
    menu_notice(msg, 4);
    host_send_info();
    ldn_signal();
}
static void host_udp(void) {  // (requests for lobbies: answered with ours)
    for (;;) {
        uint8_t b[64];
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int r = recvfrom(L.udp, (char *)b, sizeof b, 0, (struct sockaddr *)&from, &fl);
        if (r < 0) return;
        uint32_t magic, proto;
        int64_t lcid, own;
        if (r < 16) continue;
        memcpy(&magic, b, 4), memcpy(&proto, b + 4, 4), memcpy(&lcid, b + 8, 8), memcpy(&own, L.info + NI_LCID, 8);
        if (magic != SCAN_ASK || proto != PROTO || L.state != ST_AP_CREATED || (lcid && lcid != own)) continue;
        uint8_t a[8 + NI_SIZE];
        uint32_t m = SCAN_ANSWER, pr = PROTO;
        memcpy(a, &m, 4), memcpy(a + 4, &pr, 4), memcpy(a + 8, L.info, NI_SIZE);
        sendto(L.udp, (const char *)a, sizeof a, 0, (struct sockaddr *)&from, fl);
    }
}
static void host_close(bool tell) {  // (the lobby closes: the PCs in it hear it)
    for (int i = 1; i < 8; i++) {
        if (L.sta[i].s == HS_BAD) continue;
        if (tell && L.sta[i].joined) msg_send(L.sta[i].s, M_BYE, NULL, 0);
        peer_close(&L.sta[i]);
    }
    if (L.udp != HS_BAD) hs_close(L.udp), L.udp = HS_BAD;
    if (L.lsn != HS_BAD) hs_close(L.lsn), L.lsn = HS_BAD;
}

// ---- a station
static void station_lost(int reason) {  // (L.mu held)
    peer_close(&L.host);
    if (L.state == ST_STATION_CONNECTED) {
        L.state = ST_STATION, L.reason = reason;
        memset(L.info, 0, NI_SIZE);
        LOG("[lan] out of the lobby: %s\n", reason == DR_DESTROYED_BY_USER ? "the host closed it" : reason == DR_REJECTED ? "turned away" : "connection lost");
        if (reason == DR_SIGNAL_LOST) menu_notice("Local play: the connection to the lobby was lost.", 5);
        ldn_signal();
    }
}

// The lobby's thread: the host's sockets, or the station's connection
static void *ldn_thread(void *arg) {
    (void)arg;
    while (atomic_load(&L.run)) {
        hpollfd f[10];
        int who[10], n = 0;
        pthread_mutex_lock(&L.mu);
        if (L.udp != HS_BAD) f[n] = (hpollfd){.fd = L.udp, .events = HS_POLL_IN}, who[n++] = -1;
        if (L.lsn != HS_BAD) f[n] = (hpollfd){.fd = L.lsn, .events = HS_POLL_IN}, who[n++] = -2;
        for (int i = 1; i < 8; i++)
            if (L.sta[i].s != HS_BAD) f[n] = (hpollfd){.fd = L.sta[i].s, .events = HS_POLL_IN}, who[n++] = i;
        if (L.host.s != HS_BAD) f[n] = (hpollfd){.fd = L.host.s, .events = HS_POLL_IN}, who[n++] = -3;
        pthread_mutex_unlock(&L.mu);
        if (!n) {
            struct timespec ts = {0, 50000000};
            nanosleep(&ts, NULL);
            continue;
        }
        if (hs_poll(f, (unsigned)n, 50) <= 0) continue;
        pthread_mutex_lock(&L.mu);
        for (int k = 0; k < n; k++) {
            if (!f[k].revents) continue;
            if (who[k] == -1 && L.udp == f[k].fd) host_udp();
            else if (who[k] == -2 && L.lsn == f[k].fd) {
                struct sockaddr_in from;
                socklen_t fl = sizeof from;
                hsock c = accept(L.lsn, (struct sockaddr *)&from, &fl);
                if (c == HS_BAD) continue;
                int slot = 0;
                for (int i = 1; i < 8 && !slot; i++) if (L.sta[i].s == HS_BAD) slot = i;
                if (!slot) { hs_close(c); continue; }
                hs_nonblock(c);
                int one = 1;
                setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
                memset(&L.sta[slot], 0, sizeof L.sta[slot]);
                L.sta[slot].s = c, L.sta[slot].ip = ntohl(from.sin_addr.s_addr);
            } else if (who[k] >= 1 && L.sta[who[k]].s == f[k].fd) {
                int i = who[k];
                if (peer_read(&L.sta[i]) < 0) { host_drop(i, true); continue; }
                MsgHdr h;
                uint8_t m[0x40];
                bool bad;
                while (L.sta[i].s != HS_BAD && peer_next(&L.sta[i], &h, m, sizeof m, &bad))
                    if (h.type == M_JOIN && !L.sta[i].joined && h.len >= 0x30) host_join(i, m);
                if (bad) host_drop(i, true);
            } else if (who[k] == -3 && L.host.s == f[k].fd) {
                int closed = peer_read(&L.host);
                MsgHdr h;
                static uint8_t m[NI_SIZE];
                bool bad;
                while (L.host.s != HS_BAD && peer_next(&L.host, &h, m, sizeof m, &bad)) {
                    if (h.type == M_INFO && h.len == NI_SIZE) {
                        // (which nodes came and went: for GetNetworkInfoLatestUpdate)
                        for (int i = 0; i < 8; i++) {
                            uint8_t was = L.info[NI_NODES + i * NO_SIZE + NO_CONNECTED], is = m[NI_NODES + i * NO_SIZE + NO_CONNECTED];
                            if (was != is) L.updates[i] |= is ? 1 : 2;
                        }
                        memcpy(L.info, m, NI_SIZE);
                        ldn_signal();
                    } else if (h.type == M_BYE) station_lost(DR_DESTROYED_BY_USER);
                    else if (h.type == M_REJECT) station_lost(DR_REJECTED);
                }
                if (L.host.s != HS_BAD && (closed < 0 || bad)) station_lost(DR_SIGNAL_LOST);
            }
        }
        pthread_mutex_unlock(&L.mu);
    }
    return NULL;
}
static void thread_start(void) {
    if (L.thread_on) return;
    atomic_store(&L.run, true);
    L.thread_on = pthread_create(&L.thread, NULL, ldn_thread, NULL) == 0;
}
static void thread_stop(void) {  // (L.mu not held)
    if (!L.thread_on) return;
    atomic_store(&L.run, false);
    pthread_join(L.thread, NULL);
    L.thread_on = false;
}

// ---- finding lobbies (on the game's thread: Scan waits for the answers, as the console's scan does)
static bool filter_ok(const uint8_t *f, const uint8_t *info) {
    uint32_t flags;
    memcpy(&flags, f + 0x5C, 4);
    if ((flags & 1) && memcmp(f + NI_LCID, info + NI_LCID, 8)) return false;
    if ((flags & 2) && memcmp(f + NI_SESSION, info + NI_SESSION, 16)) return false;
    if ((flags & 0x20) && memcmp(f + NI_SCENE, info + NI_SCENE, 2)) return false;
    if ((flags & 0x10) && (f[0x2A] != info[NI_SSID] || memcmp(f + 0x2B, info + NI_SSID + 1, f[0x2A]))) return false;
    return true;
}
static int ldn_scan(const uint8_t *filter, uint8_t *out, int cap) {
    hsock s = hs_socket(SOCK_DGRAM, IPPROTO_UDP);
    if (s == HS_BAD) return 0;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
    struct sockaddr_in me = sin_of(N.bind_ip, 0);
    bind(s, (struct sockaddr *)&me, sizeof me);
    uint32_t to[8];
    int nto = 0;
    if (g_settings.lan_mode == LAN_AUTO) {
        to[nto++] = 0xFFFFFFFF;
        if (N.self_ip >> 24 != 127) to[nto++] = N.self_ip | ~N.mask;
    }
    nto += peers_of(to + nto, 8 - nto);
    uint8_t ask[16];
    uint32_t m = SCAN_ASK, pr = PROTO;
    int64_t lcid = 0;
    uint32_t flags;
    memcpy(&flags, filter + 0x5C, 4);
    if (flags & 1) memcpy(&lcid, filter + NI_LCID, 8);
    if (lcid == -1) lcid = ARMS_LCID;
    memcpy(ask, &m, 4), memcpy(ask + 4, &pr, 4), memcpy(ask + 8, &lcid, 8);
    int found = 0;
    uint64_t t0 = plat_now_ns();
    for (int round = 0; round < 2; round++) {  // (asked twice: a lost datagram)
        for (int i = 0; i < nto; i++) {
            struct sockaddr_in a = sin_of(to[i], LAN_PORT);
            sendto(s, (const char *)ask, sizeof ask, 0, (struct sockaddr *)&a, sizeof a);
        }
        uint64_t end = t0 + (round ? 400 : 150) * 1000000ull;
        for (;;) {
            int64_t left = (int64_t)(end - plat_now_ns()) / 1000000;
            if (left <= 0 || hs_wait(s, false, (int)left) <= 0) break;
            uint8_t b[8 + NI_SIZE + 16];
            int r = recv(s, (char *)b, sizeof b, 0);
            uint32_t mm;
            if (r != 8 + NI_SIZE) continue;
            memcpy(&mm, b, 4);
            if (mm != SCAN_ANSWER || !filter_ok(filter, b + 8)) continue;
            bool dup = false;
            for (int k = 0; k < found && !dup; k++) dup = !memcmp(out + k * NI_SIZE + NI_SESSION, b + 8 + NI_SESSION, 16);
            if (dup || found >= cap) continue;
            memcpy(out + found * NI_SIZE, b + 8, NI_SIZE);
            found++;
        }
    }
    hs_close(s);
    static int nlog;
    if (nlog++ < 6 || found) {
        char a[32];
        ip_str(N.self_ip, a, sizeof a);
        LOG("[lan] scan from %s (%s, %d addresses asked): %d lobbies\n", a, g_settings.lan_mode == LAN_DIRECT ? "direct" : "this network", nto, found);
    }
    return found;
}

// ---- joining one (on the game's thread)
static uint32_t ldn_connect(const uint8_t *target, const uint8_t *user, int32_t version) {
    uint32_t host_ip = node_ip(target, 0);
    char a[32];
    ip_str(host_ip, a, sizeof a);
    hsock s = hs_socket(SOCK_STREAM, IPPROTO_TCP);
    if (s == HS_BAD) return LDN_RESULT(R_CONNECT_FAILED);
    if (N.bind_ip) {
        struct sockaddr_in me = sin_of(N.bind_ip, 0);
        bind(s, (struct sockaddr *)&me, sizeof me);
    }
    struct sockaddr_in to = sin_of(host_ip, LAN_PORT);
    connect(s, (struct sockaddr *)&to, sizeof to);
    int err = 0;
    socklen_t el = sizeof err;
    if (hs_wait(s, true, 3000) <= 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &el) || err) {
        LOG("[lan] couldn't reach the lobby at %s (error %d)\n", a, err);
        char msg[160];
        snprintf(msg, sizeof msg, "Local play: couldn't reach the lobby at %s (a firewall?).", a);
        menu_notice(msg, 6);
        hs_close(s);
        return LDN_RESULT(R_CONNECT_TIMEOUT);
    }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    if (!N.bind_ip) {  // (this PC's address: the one the host sees - the way to it)
        struct sockaddr_in me;
        socklen_t l = sizeof me;
        if (!getsockname(s, (struct sockaddr *)&me, &l)) N.self_ip = ntohl(me.sin_addr.s_addr);
    }
    uint8_t j[0x30] = {0};
    memcpy(j, user, 0x20);
    int16_t v = (int16_t)version;
    memcpy(j + 0x22, &v, 2), memcpy(j + 0x24, &N.self_ip, 4);
    mac_of(N.self_ip, j + 0x28);
    Peer p = {.s = s, .ip = host_ip};
    if (!msg_send(s, M_JOIN, j, sizeof j)) { hs_close(s); return LDN_RESULT(R_CONNECT_FAILED); }
    static uint8_t m[NI_SIZE];
    MsgHdr h;
    bool bad = false;
    uint64_t end = plat_now_ns() + 4000000000ull;
    while (plat_now_ns() < end) {
        if (hs_wait(s, false, 100) < 0 || peer_read(&p) < 0) break;
        if (!peer_next(&p, &h, m, sizeof m, &bad)) { if (bad) break; continue; }
        if (h.type == M_REJECT && h.len == 4) {
            uint32_t why;
            memcpy(&why, m, 4);
            LOG("[lan] the lobby at %s turned us away (result %u)\n", a, why);
            menu_notice(why == R_TOO_MANY ? "Local play: that lobby is full." : why == R_VERSION_LOW || why == R_VERSION_HIGH
                        ? "Local play: that PC runs another version of the game." : "Local play: the lobby turned us away.", 5);
            hs_close(s);
            return LDN_RESULT(why);
        }
        if (h.type != M_INFO || h.len != NI_SIZE) continue;
        pthread_mutex_lock(&L.mu);
        memcpy(L.info, m, NI_SIZE);
        memset(L.updates, 0, sizeof L.updates);
        L.host = p;
        L.state = ST_STATION_CONNECTED, L.reason = DR_NONE;
        ldn_signal();
        pthread_mutex_unlock(&L.mu);
        thread_start();
        char me[32], msg[160];
        ip_str(N.self_ip, me, sizeof me);
        LOG("[lan] joined the lobby of %s at %s (this PC: %s)\n", (const char *)target + NI_NODES + NO_NAME, a, me);
        snprintf(msg, sizeof msg, "Local play: joined %.32s's lobby (%s).", (const char *)target + NI_NODES + NO_NAME, a);
        menu_notice(msg, 4);
        return 0;
    }
    LOG("[lan] the lobby at %s didn't answer the join\n", a);
    hs_close(s);
    return LDN_RESULT(R_CONNECT_TIMEOUT);
}

// ---- making one
static uint32_t ldn_create(const uint8_t *sec, const uint8_t *user, const uint8_t *cfg) {
    lan_address_refresh();
    int64_t lcid;
    memcpy(&lcid, cfg, 8);
    if (lcid == -1) lcid = ARMS_LCID;
    memcpy(L.netcfg, cfg, 0x20);
    memcpy(L.netcfg, &lcid, 8);
    uint8_t *I = L.info;
    uint8_t adv[2 + 0x180];  // (the advertise data set before: kept - the game sets it first, then creates)
    memcpy(adv, I + NI_ADV_SIZE, sizeof adv);
    memset(I, 0, NI_SIZE);
    memcpy(I + NI_ADV_SIZE, adv, sizeof adv);
    memcpy(I + NI_LCID, &lcid, 8);
    memcpy(I + NI_SCENE, cfg + 0x0A, 2);
    random_bytes(I + NI_SESSION, 16);
    mac_of(N.self_ip, I + NI_BSSID);
    static const char hex[] = "0123456789abcdef";
    I[NI_SSID] = 32;
    for (int i = 0; i < 32; i++) I[NI_SSID + 1 + i] = (uint8_t)hex[I[NI_SESSION + i / 2] >> (i & 1 ? 0 : 4) & 15];
    int16_t ch;
    memcpy(&ch, cfg + 0x10, 2);
    if (!ch) ch = 6;
    memcpy(I + NI_CHANNEL, &ch, 2);
    I[NI_LINK] = 3, I[NI_NETTYPE] = 2;
    random_bytes(I + NI_RANDOM, 16);
    uint16_t sm;
    memcpy(&sm, sec, 2);
    memcpy(I + NI_SECMODE, &sm, 2);
    I[NI_VERSION] = 3;
    I[NI_MAXNODES] = cfg[0x12] >= 1 && cfg[0x12] <= 8 ? cfg[0x12] : 8;
    I[NI_NODES_N] = 1;
    uint8_t *n0 = node(0);
    memcpy(n0 + NO_IP, &N.self_ip, 4);
    mac_of(N.self_ip, n0 + NO_MAC);
    n0[NO_ID] = 0, n0[NO_CONNECTED] = 1;
    memcpy(n0 + NO_NAME, user, 0x20);
    memcpy(n0 + NO_VERSION, cfg + 0x14, 2);
    memcpy(L.secparam, I + NI_RANDOM, 16), memcpy(L.secparam + 16, I + NI_SESSION, 16);
    memset(L.updates, 0, sizeof L.updates);
    // its sockets: requests on UDP, PCs joining on TCP (both LAN_PORT)
    host_close(false);
    struct sockaddr_in me = sin_of(N.bind_ip, LAN_PORT);
    L.udp = hs_socket(SOCK_DGRAM, IPPROTO_UDP);
    L.lsn = hs_socket(SOCK_STREAM, IPPROTO_TCP);
    char a[32];
    ip_str(N.self_ip, a, sizeof a);
    if (L.udp == HS_BAD || L.lsn == HS_BAD || bind(L.udp, (struct sockaddr *)&me, sizeof me) ||
        bind(L.lsn, (struct sockaddr *)&me, sizeof me) || listen(L.lsn, 8)) {
        LOG("[lan] the lobby's port %d is taken (error %d): other PCs can't find it\n", LAN_PORT, hs_err());
        char msg[200];
        snprintf(msg, sizeof msg, "Local play: port %d is in use on this PC, so other PCs can't find this lobby.", LAN_PORT);
        menu_notice(msg, 6);
        host_close(false);
    } else {
        int one = 1;
        setsockopt(L.udp, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
        LOG("[lan] lobby open at %s port %d (%d players at most, version %d)\n", a, LAN_PORT, I[NI_MAXNODES], (int)*(int16_t *)(n0 + NO_VERSION));
        char msg[200];
        snprintf(msg, sizeof msg, "Local play: lobby open. Other PCs find it on this network, or join this PC's address: %s.", a);
        menu_notice(msg, 6);
    }
    return 0;
}

// ---- the service
static uint32_t ldn_bad_state(IpcReq *req) {
    LOG("[ldn] cmd %u in state %d: refused\n", req->cmd, L.state);
    return LDN_RESULT(R_BAD_STATE);
}
static void ldn_teardown(void) {  // (Finalize: everything closed)
    pthread_mutex_lock(&L.mu);
    host_close(true);
    if (L.host.s != HS_BAD) peer_close(&L.host);
    pthread_mutex_unlock(&L.mu);
    thread_stop();
}

static void ldn_user(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static int nlog[600], trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_LAN_LOG") != NULL;
    if (req->cmd < 600 && (trace || nlog[req->cmd]++ < 3) && (req->cmd != 0 || trace))
        LOG("[ldn] t=%.3f cmd %u (state %d)\n", plat_now_ns() / 1e9, req->cmd, L.state);
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = (uint32_t)L.state; resp_size(resp, 4); return;  // GetState
    case 1: case 101: {  // GetNetworkInfo, GetNetworkInfoLatestUpdate
        if (L.state != ST_AP_CREATED && L.state != ST_STATION_CONNECTED) { resp->result = ldn_bad_state(req); return; }
        IpcBuf *b = out_buf(req, 0);
        pthread_mutex_lock(&L.mu);
        if (b && b->size >= NI_SIZE) memcpy((void *)(uintptr_t)b->addr, L.info, NI_SIZE);
        if (req->cmd == 101) {
            IpcBuf *u = out_buf(req, 1);
            for (uint64_t i = 0; u && i < u->size / 8 && i < 8; i++) {
                memset((uint8_t *)(uintptr_t)u->addr + i * 8, 0, 8);
                *((uint8_t *)(uintptr_t)u->addr + i * 8) = L.updates[i];
            }
            memset(L.updates, 0, sizeof L.updates);
        }
        pthread_mutex_unlock(&L.mu);
        return;
    }
    case 2:  // GetIpv4Address: (address, mask)
        if (L.state == ST_NONE || L.state == ST_ERROR) { resp->result = ldn_bad_state(req); return; }
        OUT(uint32_t, 0) = N.self_ip, OUT(uint32_t, 4) = N.mask;
        resp_size(resp, 8);
        return;
    case 3: OUT(int16_t, 0) = (int16_t)L.reason; resp_size(resp, 2); return;  // GetDisconnectReason
    case 4: memcpy(resp->data, L.secparam, 0x20); resp_size(resp, 0x20); return;  // GetSecurityParameter
    case 5: memcpy(resp->data, L.netcfg, 0x20); resp_size(resp, 0x20); return;   // GetNetworkConfig
    case 100: {  // AttachStateChangeEvent
        uint32_t w, r;
        KEvent *e = kernel_create_event_pair(&w, &r);
        pthread_mutex_lock(&L.mu);
        if (L.nev < 8) L.ev[L.nev++] = e;
        pthread_mutex_unlock(&L.mu);
        resp->copy_handles[resp->ncopy++] = r;
        return;
    }
    case 102: case 103: {  // Scan, ScanPrivate: (channel s16, pad, ScanFilter) -> count s16; NetworkInfo[] out
        if (L.state == ST_NONE || L.state == ST_ERROR) { resp->result = ldn_bad_state(req); return; }
        IpcBuf *b = out_buf(req, 0);
        int cap = b ? (int)(b->size / NI_SIZE) : 0;
        int n = cap > 0 ? ldn_scan(req->data + 8, (uint8_t *)(uintptr_t)b->addr, cap) : 0;
        OUT(int16_t, 0) = (int16_t)n;
        resp_size(resp, 2);
        return;
    }
    case 104: case 106: return;  // SetWirelessControllerRestriction, SetProtocol
    case 200:  // OpenAccessPoint
        if (L.state != ST_INITIALIZED) { resp->result = ldn_bad_state(req); return; }
        pthread_mutex_lock(&L.mu);
        L.state = ST_AP;
        ldn_signal();
        pthread_mutex_unlock(&L.mu);
        return;
    case 201: case 204: {  // CloseAccessPoint, DestroyNetwork
        if (L.state != ST_AP && L.state != ST_AP_CREATED) { resp->result = ldn_bad_state(req); return; }
        pthread_mutex_lock(&L.mu);
        if (L.state == ST_AP_CREATED) LOG("[lan] lobby closed\n");
        host_close(true);
        memset(L.info, 0, NI_SIZE);
        L.state = req->cmd == 201 ? ST_INITIALIZED : ST_AP;
        ldn_signal();
        pthread_mutex_unlock(&L.mu);
        return;
    }
    case 202: case 203: {  // CreateNetwork(SecurityConfig, UserConfig, pad, NetworkConfig) / Private (+ SecurityParameter)
        if (L.state != ST_AP) { resp->result = ldn_bad_state(req); return; }
        const uint8_t *d = req->data;
        const uint8_t *sec = d, *user = d + (req->cmd == 203 ? 0x64 : 0x44), *cfg = d + (req->cmd == 203 ? 0x98 : 0x78);
        pthread_mutex_lock(&L.mu);
        resp->result = ldn_create(sec, user, cfg);
        if (!resp->result) L.state = ST_AP_CREATED;
        ldn_signal();
        pthread_mutex_unlock(&L.mu);
        thread_start();
        return;
    }
    case 205: {  // Reject(address)
        uint32_t ip = IN(uint32_t, 0);
        pthread_mutex_lock(&L.mu);
        for (int i = 1; i < 8; i++)
            if (L.sta[i].s != HS_BAD && L.sta[i].joined && L.sta[i].ip == ip) {
                uint32_t why = R_REJECTED;
                msg_send(L.sta[i].s, M_REJECT, &why, 4);
                host_drop(i, true);
            }
        pthread_mutex_unlock(&L.mu);
        return;
    }
    case 206: {  // SetAdvertiseData
        IpcBuf *b = in_buf(req, 0);
        uint16_t n = b ? (uint16_t)(b->size > 0x180 ? 0x180 : b->size) : 0;
        pthread_mutex_lock(&L.mu);
        memset(L.info + NI_ADV, 0, 0x180);
        if (n) memcpy(L.info + NI_ADV, (const void *)(uintptr_t)b->addr, n);
        memcpy(L.info + NI_ADV_SIZE, &n, 2);
        if (L.state == ST_AP_CREATED) host_send_info();
        pthread_mutex_unlock(&L.mu);
        return;
    }
    case 207: L.info[NI_POLICY] = IN(uint8_t, 0); return;  // SetStationAcceptPolicy
    case 208: case 209: return;                            // AddAcceptFilterEntry, ClearAcceptFilter
    case 300:  // OpenStation
        if (L.state != ST_INITIALIZED) { resp->result = ldn_bad_state(req); return; }
        pthread_mutex_lock(&L.mu);
        L.state = ST_STATION;
        ldn_signal();
        pthread_mutex_unlock(&L.mu);
        return;
    case 301: case 304:  // CloseStation, Disconnect
        if (L.state != ST_STATION && L.state != ST_STATION_CONNECTED) { resp->result = ldn_bad_state(req); return; }
        pthread_mutex_lock(&L.mu);
        if (L.host.s != HS_BAD) { LOG("[lan] left the lobby\n"); peer_close(&L.host); }
        memset(L.info, 0, NI_SIZE);
        L.state = req->cmd == 301 ? ST_INITIALIZED : ST_STATION;
        L.reason = DR_BY_USER;
        ldn_signal();
        pthread_mutex_unlock(&L.mu);
        return;
    case 302: {  // Connect(SecurityConfig, UserConfig, version s32, option u32; NetworkInfo in)
        if (L.state != ST_STATION) { resp->result = ldn_bad_state(req); return; }
        IpcBuf *b = in_buf(req, 0);
        if (!b || b->size < NI_SIZE) { resp->result = LDN_RESULT(R_CONNECT_FAILED); return; }
        uint8_t target[NI_SIZE];
        memcpy(target, (const void *)(uintptr_t)b->addr, NI_SIZE);
        resp->result = ldn_connect(target, req->data + 0x44, IN(int32_t, 0x74));
        return;
    }
    case 303: LOG("[ldn] ConnectPrivate: not supported\n"); resp->result = LDN_RESULT(R_CONNECT_FAILED); return;
    case 400: case 402: case 403: case 404:  // Initialize, InitializeSystem2 / with a version
        if (g_settings.lan_mode == LAN_OFF) {
            LOG("[ldn] Initialize: local play is off in the settings (as in airplane mode)\n");
            menu_notice("Local play over the network is off (ARMS Rearmed's settings).", 5);
            resp->result = LDN_RESULT(R_DISABLED);
            return;
        }
        lan_address_refresh();
        pthread_mutex_lock(&L.mu);
        ldn_slots_init();
        L.state = ST_INITIALIZED, L.reason = DR_NONE;
        memset(L.info, 0, NI_SIZE);
        pthread_mutex_unlock(&L.mu);
        {
            char a[32], b[32];
            ip_str(N.self_ip, a, sizeof a);
            ip_str(N.bind_ip, b, sizeof b);
            LOG("[ldn] Initialize: local play over the network, this PC %s%s%s%s, finding lobbies: %s%s%s\n", a,
                N.bind_ip ? " (sockets bound to " : "", N.bind_ip ? b : "", N.bind_ip ? ")" : "",
                g_settings.lan_mode == LAN_DIRECT ? "at " : "this network", g_settings.lan_mode == LAN_DIRECT ? g_settings.lan_peer : "",
                g_settings.lan_mode == LAN_AUTO && g_settings.lan_peer[0] ? " + lan_peer" : "");
        }
        return;
    case 401:  // Finalize
        ldn_teardown();
        pthread_mutex_lock(&L.mu);
        L.state = ST_NONE;
        pthread_mutex_unlock(&L.mu);
        return;
    default:
        LOG("[ldn] IUserLocalCommunicationService cmd %u: not handled (ok)\n", req->cmd);
    }
}
SERVICE("ldn:u", ldn_u) {
    (void)s;
    if (req->cmd == 0)  // CreateUserLocalCommunicationService
        ipc_return_object(resp, service_new("ldn:IUserLocalCommunicationService", ldn_user, NULL));
    else
        LOG("[ldn] IUserServiceCreator cmd %u (ok)\n", req->cmd);
}

// For bsd: a broadcast of the lobby's network goes to each other PC in it (a broadcast doesn't cross every network
// - Wi-Fi isolation, VPNs - and doesn't exist on loopback): their addresses, n of them (0: not such a broadcast)
static int lobby_fanout(uint32_t dst, uint32_t *out) {
    if (L.state != ST_AP_CREATED && L.state != ST_STATION_CONNECTED) return 0;
    bool bcast = dst == 0xFFFFFFFF || ((dst | N.mask) == 0xFFFFFFFF && (dst & N.mask) == (N.self_ip & N.mask));
    if (!bcast) return 0;
    int n = 0;
    pthread_mutex_lock(&L.mu);
    for (int i = 0; i < 8; i++) {
        uint32_t ip = node_ip(L.info, i);
        if (L.info[NI_NODES + i * NO_SIZE + NO_CONNECTED] && ip && ip != N.self_ip) out[n++] = ip;
    }
    pthread_mutex_unlock(&L.mu);
    return n ? n : -1;  // (-1: a broadcast, nobody else in the lobby)
}

// ------------------------------------------------------------------ bsd: the game's sockets
#define BSD_FDS 128
typedef struct {
    bool used;
    hsock s;
    int type;          // SOCK_STREAM / SOCK_DGRAM
    bool nonblock;
    int rcv_ms, snd_ms;  // SO_RCVTIMEO / SO_SNDTIMEO (0: none)
} BsdFd;
static BsdFd g_fd[BSD_FDS];
static pthread_mutex_t g_fd_mu = PTHREAD_MUTEX_INITIALIZER;

static BsdFd *fd_get(int fd) { return fd >= 0 && fd < BSD_FDS && g_fd[fd].used ? &g_fd[fd] : NULL; }
static int fd_new(hsock s, int type) {
    pthread_mutex_lock(&g_fd_mu);
    int fd = -1;
    for (int i = 3; i < BSD_FDS && fd < 0; i++)
        if (!g_fd[i].used) fd = i;
    if (fd >= 0) g_fd[fd] = (BsdFd){.used = true, .s = s, .type = type};
    pthread_mutex_unlock(&g_fd_mu);
    return fd;
}

static void bsd_out(IpcResp *resp, int32_t ret, uint32_t err) {
    OUT(int32_t, 0) = ret;
    OUT(uint32_t, 4) = ret < 0 ? err : 0;
    resp_size(resp, 8);
}
static void bsd_fail(IpcResp *resp) { bsd_out(resp, -1, bsd_errno(hs_err())); }

// guest sockaddr_in (FreeBSD: len, family, port, address, zero[8]) <-> host
static bool sa_in(const IpcBuf *b, struct sockaddr_in *a) {
    if (!b || b->size < 8) return false;
    const uint8_t *p = (const uint8_t *)(uintptr_t)b->addr;
    if (p[1] != 2) return false;
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    memcpy(&a->sin_port, p + 2, 2);
    memcpy(&a->sin_addr, p + 4, 4);
    return true;
}
static uint32_t sa_out(IpcBuf *b, const struct sockaddr_in *a) {
    if (!b || b->size < 8) return 0;
    uint8_t g[16] = {16, 2};
    memcpy(g + 2, &a->sin_port, 2);
    memcpy(g + 4, &a->sin_addr, 4);
    uint32_t n = b->size < 16 ? (uint32_t)b->size : 16;
    memcpy((void *)(uintptr_t)b->addr, g, n);
    return 16;
}

// A blocking call's wait: until s is ready, the fd is closed, or its timeout. false: timed out / closed (*err)
static bool fd_wait(int fd, BsdFd *f, bool write, uint64_t start, uint32_t *err) {
    int limit = write ? f->snd_ms : f->rcv_ms;
    for (;;) {
        if (!g_fd[fd].used || g_fd[fd].s != f->s) { *err = B_EBADF; return false; }
        int left = 100;
        if (limit) {
            int64_t l = limit - (int64_t)((plat_now_ns() - start) / 1000000);
            if (l <= 0) { *err = B_EAGAIN; return false; }
            if (l < left) left = (int)l;
        }
        int r = hs_wait(f->s, write, left);
        if (r) return true;  // (ready, or an error the call itself reports)
    }
}

static int host_flags(int g) { return (g & 1 ? MSG_OOB : 0) | (g & 2 ? MSG_PEEK : 0); }

static void bsd_recv(IpcReq *req, IpcResp *resp, int fd, int flags, bool from) {
    BsdFd *f = fd_get(fd);
    IpcBuf *b = out_buf(req, 0);
    if (!f) { bsd_out(resp, -1, B_EBADF); return; }
    char *p = b ? (char *)(uintptr_t)b->addr : NULL;
    int len = b ? (int)b->size : 0;
    bool nb = f->nonblock || (flags & 0x80);
    uint64_t t0 = plat_now_ns();
    for (;;) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        int r = from ? recvfrom(f->s, p, len, host_flags(flags), (struct sockaddr *)&a, &al) : recv(f->s, p, len, host_flags(flags));
        int e = r < 0 ? hs_err() : 0;
#ifdef _WIN32
        if (r < 0 && e == WSAEMSGSIZE) r = len, e = 0;  // (a datagram cut to the buffer: BSD returns what fit)
#endif
        if (r >= 0) {
            bsd_out(resp, r, 0);
            if (from) {
                OUT(uint32_t, 8) = r >= 0 && f->type == SOCK_DGRAM ? sa_out(out_buf(req, 1), &a) : 0;
                resp_size(resp, 12);
            }
            return;
        }
        uint32_t err;
        if (!HS_WOULDBLOCK(e) || nb) { bsd_out(resp, -1, bsd_errno(e)); break; }
        if (!fd_wait(fd, f, false, t0, &err)) { bsd_out(resp, -1, err); break; }
    }
    if (from) { OUT(uint32_t, 8) = 0; resp_size(resp, 12); }
}

static void bsd_send(IpcReq *req, IpcResp *resp, int fd, int flags, bool to) {
    BsdFd *f = fd_get(fd);
    IpcBuf *b = in_buf(req, 0);
    if (!f) { bsd_out(resp, -1, B_EBADF); return; }
    const char *p = b ? (const char *)(uintptr_t)b->addr : NULL;
    int len = b ? (int)b->size : 0;
    struct sockaddr_in a;
    bool has_to = to && sa_in(in_buf(req, 1), &a);
    if (has_to && f->type == SOCK_DGRAM) {  // (the lobby's broadcast: to each other PC in it)
        uint32_t ips[8];
        int n = lobby_fanout(ntohl(a.sin_addr.s_addr), ips);
        if (n) {
            for (int i = 0; i < n; i++) {
                struct sockaddr_in t = a;
                t.sin_addr.s_addr = htonl(ips[i]);
                sendto(f->s, p, len, 0, (struct sockaddr *)&t, sizeof t);
            }
            bsd_out(resp, len, 0);
            return;
        }
    }
    bool nb = f->nonblock || (flags & 0x80);
    uint64_t t0 = plat_now_ns();
    for (;;) {
        int r = has_to ? sendto(f->s, p, len, host_flags(flags), (struct sockaddr *)&a, sizeof a) : send(f->s, p, len, host_flags(flags));
        int e = r < 0 ? hs_err() : 0;
        if (r >= 0) { bsd_out(resp, r, 0); return; }
        uint32_t err;
        if (!HS_WOULDBLOCK(e) || nb) { bsd_out(resp, -1, bsd_errno(e)); return; }
        if (!fd_wait(fd, f, true, t0, &err)) { bsd_out(resp, -1, err); return; }
    }
}

// FreeBSD socket options -> the host's (false: not one we pass on)
static bool opt_map(int level, int opt, int *hl, int *ho) {
    if (level == 0xFFFF) {
        *hl = SOL_SOCKET;
        switch (opt) {
        case 0x4: *ho = SO_REUSEADDR; return true;
        case 0x8: *ho = SO_KEEPALIVE; return true;
        case 0x20: *ho = SO_BROADCAST; return true;
        case 0x80: *ho = SO_LINGER; return true;
        case 0x1001: *ho = SO_SNDBUF; return true;
        case 0x1002: *ho = SO_RCVBUF; return true;
        case 0x1007: *ho = SO_ERROR; return true;
        case 0x1008: *ho = SO_TYPE; return true;
        }
        return false;
    }
    if (level == 6 && opt == 1) { *hl = IPPROTO_TCP, *ho = TCP_NODELAY; return true; }
    if (level == 0) {
        *hl = IPPROTO_IP;
        switch (opt) {
        case 3: *ho = IP_TOS; return true;
        case 4: *ho = IP_TTL; return true;
        case 9: *ho = IP_MULTICAST_IF; return true;
        case 10: *ho = IP_MULTICAST_TTL; return true;
        case 11: *ho = IP_MULTICAST_LOOP; return true;
        case 12: *ho = IP_ADD_MEMBERSHIP; return true;
        case 13: *ho = IP_DROP_MEMBERSHIP; return true;
        }
    }
    return false;
}
static void opt_unknown(const char *what, int level, int opt) {
    static int n;
    if (n++ < 24) LOG("[bsd] %s level %#x option %#x: not passed on (ok)\n", what, level, opt);
}

static int poll_to_host(int g) { return (g & (0x1 | 0x40 | 0x80) ? HS_POLL_IN : 0) | (g & (0x4 | 0x100) ? HS_POLL_OUT : 0); }
static int poll_to_guest(int h, int asked) {
    int g = 0;
    if (h & (POLLRDNORM | POLLRDBAND | POLLIN)) g |= asked & (0x1 | 0x40 | 0x80) ? asked & (0x1 | 0x40) : 0x1;
    if (h & (POLLWRNORM | POLLOUT)) g |= asked & 0x4 ? 0x4 : 0;
    if (h & POLLERR) g |= 0x8;
    if (h & POLLHUP) g |= 0x10;
    if (h & POLLNVAL) g |= 0x20;
    return g;
}

static void bsd_call(Service *s, IpcReq *req, IpcResp *resp);
// LARECOMP_LAN_LOG=1: every call, its arguments and result (else the first few of each kind)
static void bsd(Service *s, IpcReq *req, IpcResp *resp) {
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_LAN_LOG") != NULL;
    static int nlog[40];
    if (!trace && req->cmd < 40 && nlog[req->cmd]++ < 4 && req->cmd != 6) LOG("[bsd] %s cmd %u\n", s->name, req->cmd);
    bsd_call(s, req, resp);
    if (!trace) return;
    char extra[96] = "";
    IpcBuf *bi;
    if ((req->cmd == 13 || req->cmd == 14 || req->cmd == 11) && (bi = in_buf(req, req->cmd == 11 ? 1 : 0)) && bi->size >= 8) {
        const uint8_t *a = (const uint8_t *)(uintptr_t)bi->addr;
        snprintf(extra, sizeof extra, " addr %u.%u.%u.%u:%u", a[4], a[5], a[6], a[7], a[2] << 8 | a[3]);
    }
    if (req->cmd == 9 && resp->data_size >= 12 && *(int32_t *)resp->data >= 0) {
        IpcBuf *bo = out_buf(req, 1);
        if (bo && bo->size >= 8) {
            const uint8_t *a = (const uint8_t *)(uintptr_t)bo->addr;
            snprintf(extra, sizeof extra, " from %u.%u.%u.%u:%u", a[4], a[5], a[6], a[7], a[2] << 8 | a[3]);
        }
    }
    LOG("[bsd] t=%.3f cmd %u args %d %d %d (bufs a%d x%d b%d c%d) -> %d errno %u%s\n", plat_now_ns() / 1e9, req->cmd,
        req->data_size >= 4 ? *(const int32_t *)req->data : 0, req->data_size >= 8 ? *(const int32_t *)(req->data + 4) : 0,
        req->data_size >= 12 ? *(const int32_t *)(req->data + 8) : 0, req->na, req->nx, req->nb, req->nc,
        resp->data_size >= 4 ? *(int32_t *)resp->data : 0, resp->data_size >= 8 ? *(uint32_t *)(resp->data + 4) : 0, extra);
}
static void bsd_call(Service *s, IpcReq *req, IpcResp *resp) {
    switch (req->cmd) {
    case 0: OUT(uint64_t, 0) = 0; resp_size(resp, 8); return;  // RegisterClient -> pid
    case 1: return;                                             // StartMonitoring
    case 2: case 3: {  // Socket, SocketExempt (domain, type, protocol)
        int dom = IN(int32_t, 0), type = IN(int32_t, 4) & 0x0FFFFFFF, proto = IN(int32_t, 8);
        if (dom != 2 || (type != SOCK_STREAM && type != SOCK_DGRAM)) {
            LOG("[bsd] socket(%d, %d, %d): not supported\n", dom, type, proto);
            bsd_out(resp, -1, B_EAFNOSUPPORT);
            return;
        }
        hsock h = hs_socket(type, proto ? proto : type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP);
        if (h == HS_BAD) { bsd_fail(resp); return; }
        int fd = fd_new(h, type);
        if (fd < 0) { hs_close(h); bsd_out(resp, -1, B_EMFILE); return; }
        bsd_out(resp, fd, 0);
        return;
    }
    case 4: bsd_out(resp, -1, B_ENOENT); return;  // Open (a device: none)
    case 5: {  // Select(nfds, timeval {sec, usec}, is_null): read / write / except sets in, the same out
        int nfds = IN(int32_t, 0);
        int64_t sec = IN(int64_t, 8), usec = IN(int64_t, 16);
        bool forever = IN(uint8_t, 24) != 0;
        uint8_t *in[3], *out[3];
        uint64_t sz[3];
        for (int k = 0; k < 3; k++) {
            IpcBuf *bi = in_buf(req, k), *bo = out_buf(req, k);
            in[k] = bi && bi->size ? (uint8_t *)(uintptr_t)bi->addr : NULL;
            out[k] = bo && bo->size ? (uint8_t *)(uintptr_t)bo->addr : NULL;
            sz[k] = bi ? bi->size : 0;
        }
        hpollfd pf[BSD_FDS];
        int map[BSD_FDS], n = 0;
        for (int fd = 0; fd < nfds && fd < BSD_FDS; fd++) {
            bool r = in[0] && (uint64_t)fd / 8 < sz[0] && (in[0][fd / 8] >> (fd % 8) & 1);
            bool w = in[1] && (uint64_t)fd / 8 < sz[1] && (in[1][fd / 8] >> (fd % 8) & 1);
            BsdFd *f = fd_get(fd);
            if ((!r && !w) || !f) continue;
            pf[n] = (hpollfd){.fd = f->s, .events = (short)((r ? HS_POLL_IN : 0) | (w ? HS_POLL_OUT : 0))};
            map[n++] = fd;
        }
        int ms = forever ? -1 : (int)(sec * 1000 + usec / 1000);
        int r = 0;
        if (n) r = hs_poll(pf, (unsigned)n, ms);
        else if (ms > 0) { struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L}; nanosleep(&ts, NULL); }
        for (int k = 0; k < 3; k++) if (out[k]) memset(out[k], 0, sz[k]);
        int count = 0;
        for (int i = 0; r > 0 && i < n; i++) {
            int fd = map[i];
            if ((pf[i].revents & (HS_POLL_IN | POLLHUP | POLLERR)) && (pf[i].events & HS_POLL_IN) && out[0]) out[0][fd / 8] |= 1 << (fd % 8), count++;
            if ((pf[i].revents & (HS_POLL_OUT | POLLERR)) && (pf[i].events & HS_POLL_OUT) && out[1]) out[1][fd / 8] |= 1 << (fd % 8), count++;
        }
        if (r < 0) bsd_fail(resp);
        else bsd_out(resp, count, 0);
        return;
    }
    case 6: {  // Poll(nfds, timeout ms): pollfd {fd, events, revents} in and out
        uint32_t nfds = IN(uint32_t, 0);
        int ms = IN(int32_t, 4);
        IpcBuf *bi = in_buf(req, 0), *bo = out_buf(req, 0);
        if (!bi || nfds > BSD_FDS || bi->size < nfds * 8) { bsd_out(resp, -1, B_EINVAL); return; }
        struct { int32_t fd; int16_t ev, rev; } g[BSD_FDS];
        memcpy(g, (const void *)(uintptr_t)bi->addr, nfds * 8);
        hpollfd pf[BSD_FDS];
        int map[BSD_FDS], n = 0, count = 0;
        for (uint32_t i = 0; i < nfds; i++) {
            g[i].rev = 0;
            if (g[i].fd < 0) continue;
            BsdFd *f = fd_get(g[i].fd);
            if (!f) { g[i].rev = 0x20, count++; continue; }
            pf[n] = (hpollfd){.fd = f->s, .events = (short)poll_to_host(g[i].ev)};
            map[n++] = (int)i;
        }
        if (!count && n) {
            uint64_t t0 = plat_now_ns();
            for (;;) {  // (in slices: a socket closed meanwhile)
                int slice = ms < 0 || ms > 250 ? 250 : ms;
                int r = hs_poll(pf, (unsigned)n, slice);
                if (r < 0) { bsd_fail(resp); return; }
                if (r > 0) break;
                if (ms >= 0 && (int64_t)(plat_now_ns() - t0) / 1000000 >= ms) break;
            }
            for (int i = 0; i < n; i++) {
                g[map[i]].rev = (int16_t)poll_to_guest(pf[i].revents, g[map[i]].ev);
                if (g[map[i]].rev) count++;
            }
        } else if (!count && ms > 0) {
            struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
            nanosleep(&ts, NULL);
        }
        if (bo && bo->size >= nfds * 8) memcpy((void *)(uintptr_t)bo->addr, g, nfds * 8);
        bsd_out(resp, count, 0);
        return;
    }
    case 7: {  // Sysctl
        static int n;
        if (n++ < 4) LOG("[bsd] sysctl: not supported\n");
        bsd_out(resp, -1, B_ENOENT);
        OUT(uint32_t, 8) = 0;
        resp_size(resp, 12);
        return;
    }
    case 8: bsd_recv(req, resp, IN(int32_t, 0), IN(int32_t, 4), false); return;   // Recv(fd, flags)
    case 9: bsd_recv(req, resp, IN(int32_t, 0), IN(int32_t, 4), true); return;    // RecvFrom(fd, flags)
    case 10: bsd_send(req, resp, IN(int32_t, 0), IN(int32_t, 4), false); return;  // Send(fd, flags)
    case 11: bsd_send(req, resp, IN(int32_t, 0), IN(int32_t, 4), true); return;   // SendTo(fd, flags)
    case 24: bsd_send(req, resp, IN(int32_t, 0), 0, false); return;               // Write(fd)
    case 25: bsd_recv(req, resp, IN(int32_t, 0), 0, false); return;               // Read(fd)
    case 12: {  // Accept(fd) -> fd, address
        int fd = IN(int32_t, 0);
        BsdFd *f = fd_get(fd);
        OUT(uint32_t, 8) = 0;
        resp_size(resp, 12);
        if (!f) { bsd_out(resp, -1, B_EBADF); return; }
        uint64_t t0 = plat_now_ns();
        for (;;) {
            struct sockaddr_in a;
            socklen_t al = sizeof a;
            hsock c = accept(f->s, (struct sockaddr *)&a, &al);
            if (c != HS_BAD) {
                hs_nonblock(c);
                int nfd = fd_new(c, SOCK_STREAM);
                if (nfd < 0) { hs_close(c); bsd_out(resp, -1, B_EMFILE); return; }
                bsd_out(resp, nfd, 0);
                OUT(uint32_t, 8) = sa_out(out_buf(req, 0), &a);
                return;
            }
            int e = hs_err();
            uint32_t err;
            if (!HS_WOULDBLOCK(e) || f->nonblock) { bsd_out(resp, -1, bsd_errno(e)); return; }
            if (!fd_wait(fd, f, false, t0, &err)) { bsd_out(resp, -1, err); return; }
        }
    }
    case 13: {  // Bind(fd; address)
        BsdFd *f = fd_get(IN(int32_t, 0));
        struct sockaddr_in a;
        if (!f) { bsd_out(resp, -1, B_EBADF); return; }
        if (!sa_in(in_buf(req, 0), &a)) { bsd_out(resp, -1, B_EINVAL); return; }
        if (N.bind_ip && a.sin_addr.s_addr == htonl(INADDR_ANY)) a.sin_addr.s_addr = htonl(N.bind_ip);  // (lan_address)
        if (bind(f->s, (struct sockaddr *)&a, sizeof a)) {
            LOG("[bsd] bind to port %u failed (error %d)\n", ntohs(a.sin_port), hs_err());
            bsd_fail(resp);
        } else bsd_out(resp, 0, 0);
        return;
    }
    case 14: {  // Connect(fd; address)
        int fd = IN(int32_t, 0);
        BsdFd *f = fd_get(fd);
        struct sockaddr_in a;
        if (!f) { bsd_out(resp, -1, B_EBADF); return; }
        if (!sa_in(in_buf(req, 0), &a)) { bsd_out(resp, -1, B_EINVAL); return; }
        if (N.bind_ip && f->type == SOCK_STREAM) {  // (lan_address: the connection leaves from it)
            struct sockaddr_in me, cur;
            socklen_t l = sizeof cur;
            if (getsockname(f->s, (struct sockaddr *)&cur, &l) || cur.sin_addr.s_addr == htonl(INADDR_ANY)) {
                me = sin_of(N.bind_ip, 0);
                bind(f->s, (struct sockaddr *)&me, sizeof me);
            }
        }
        int r = connect(f->s, (struct sockaddr *)&a, sizeof a);
        int e = r ? hs_err() : 0;
        if (!r || f->type == SOCK_DGRAM) { if (r) bsd_out(resp, -1, bsd_errno(e)); else bsd_out(resp, 0, 0); return; }
#ifdef _WIN32
        bool pending = e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
        bool pending = e == EINPROGRESS;
#endif
        if (!pending) { bsd_out(resp, -1, bsd_errno(e)); return; }
        if (f->nonblock) { bsd_out(resp, -1, B_EINPROGRESS); return; }
        int w = hs_wait(f->s, true, f->snd_ms ? f->snd_ms : 30000);
        int err = 0;
        socklen_t el = sizeof err;
        if (w <= 0) { bsd_out(resp, -1, B_ETIMEDOUT); return; }
        getsockopt(f->s, SOL_SOCKET, SO_ERROR, (char *)&err, &el);
        if (err) bsd_out(resp, -1, bsd_errno(err));
        else bsd_out(resp, 0, 0);
        return;
    }
    case 15: case 16: {  // GetPeerName, GetSockName (fd) -> address
        BsdFd *f = fd_get(IN(int32_t, 0));
        OUT(uint32_t, 8) = 0;
        resp_size(resp, 12);
        if (!f) { bsd_out(resp, -1, B_EBADF); return; }
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        int r = req->cmd == 15 ? getpeername(f->s, (struct sockaddr *)&a, &al) : getsockname(f->s, (struct sockaddr *)&a, &al);
        if (r) { bsd_fail(resp); return; }
        bsd_out(resp, 0, 0);
        OUT(uint32_t, 8) = sa_out(out_buf(req, 0), &a);
        return;
    }
    case 17: {  // GetSockOpt(fd, level, option) -> value, its length
        BsdFd *f = fd_get(IN(int32_t, 0));
        int level = IN(int32_t, 4), opt = IN(int32_t, 8), hl, ho;
        IpcBuf *b = out_buf(req, 0);
        OUT(uint32_t, 8) = 0;
        resp_size(resp, 12);
        if (!f) { bsd_out(resp, -1, B_EBADF); return; }
        int v = 0;
        if (level == 0xFFFF && opt == 0x1008) v = f->type;  // SO_TYPE: the guest's numbers
        else if (opt_map(level, opt, &hl, &ho)) {
            socklen_t l = sizeof v;
            if (getsockopt(f->s, hl, ho, (char *)&v, &l)) { bsd_fail(resp); return; }
            if (ho == SO_ERROR && v) v = (int)bsd_errno(v);
        } else opt_unknown("getsockopt", level, opt);
        if (b && b->size >= 4) memcpy((void *)(uintptr_t)b->addr, &v, 4);
        bsd_out(resp, 0, 0);
        OUT(uint32_t, 8) = 4;
        return;
    }
    case 18: {  // Listen(fd, backlog)
        BsdFd *f = fd_get(IN(int32_t, 0));
        if (!f) bsd_out(resp, -1, B_EBADF);
        else if (listen(f->s, IN(int32_t, 4))) bsd_fail(resp);
        else bsd_out(resp, 0, 0);
        return;
    }
    case 19: {  // Ioctl(fd, request, buffer count)
        BsdFd *f = fd_get(IN(int32_t, 0));
        uint32_t rq = IN(uint32_t, 4);
        IpcBuf *bi = in_buf(req, 0), *bo = out_buf(req, 0);
        if (!f) { bsd_out(resp, -1, B_EBADF); return; }
        if (rq == 0x8004667E && bi && bi->size >= 4) {  // FIONBIO
            f->nonblock = *(const int32_t *)(uintptr_t)bi->addr != 0;
            bsd_out(resp, 0, 0);
        } else if (rq == 0x4004667F && bo && bo->size >= 4) {  // FIONREAD
#ifdef _WIN32
            u_long n = 0;
            ioctlsocket(f->s, FIONREAD, &n);
#else
            int n = 0;
            ioctl(f->s, FIONREAD, &n);
#endif
            *(int32_t *)(uintptr_t)bo->addr = (int32_t)n;
            bsd_out(resp, 0, 0);
        } else {
            static int n;
            if (n++ < 8) LOG("[bsd] ioctl %#x: not supported\n", rq);
            bsd_out(resp, -1, B_EINVAL);
        }
        return;
    }
    case 20: {  // Fcntl(fd, cmd, flags): F_GETFL 3, F_SETFL 4 (O_NONBLOCK: 0x800)
        BsdFd *f = fd_get(IN(int32_t, 0));
        int cmd = IN(int32_t, 4), fl = IN(int32_t, 8);
        if (!f) { bsd_out(resp, -1, B_EBADF); return; }
        if (cmd == 3) bsd_out(resp, 2 | (f->nonblock ? 0x800 : 0), 0);
        else if (cmd == 4) { f->nonblock = (fl & 0x800) != 0; bsd_out(resp, 0, 0); }
        else bsd_out(resp, -1, B_EINVAL);
        return;
    }
    case 21: {  // SetSockOpt(fd, level, option; value)
        BsdFd *f = fd_get(IN(int32_t, 0));
        int level = IN(int32_t, 4), opt = IN(int32_t, 8), hl, ho;
        IpcBuf *b = in_buf(req, 0);
        if (!f) { bsd_out(resp, -1, B_EBADF); return; }
        const uint8_t *v = b ? (const uint8_t *)(uintptr_t)b->addr : NULL;
        uint64_t vl = b ? b->size : 0;
        if (level == 0xFFFF && (opt == 0x1005 || opt == 0x1006)) {  // SO_SNDTIMEO / SO_RCVTIMEO: timeval {s64, s64}
            int64_t sec = 0, us = 0;
            if (v && vl >= 16) memcpy(&sec, v, 8), memcpy(&us, v + 8, 8);
            int ms = (int)(sec * 1000 + us / 1000);
            if (opt == 0x1005) f->snd_ms = ms; else f->rcv_ms = ms;
            bsd_out(resp, 0, 0);
            return;
        }
        if (level == 0xFFFF && opt == 0x4 && f->type == SOCK_DGRAM) { bsd_out(resp, 0, 0); return; }  // (see below)
        // (SO_REUSEADDR on a UDP socket: Windows would let another program take the port too - not passed on)
        if (!opt_map(level, opt, &hl, &ho)) { opt_unknown("setsockopt", level, opt); bsd_out(resp, 0, 0); return; }
        int r;
        if (ho == SO_LINGER && hl == SOL_SOCKET) {
            int32_t on = 0, secs = 0;
            if (v && vl >= 8) memcpy(&on, v, 4), memcpy(&secs, v + 4, 4);
            struct linger lg = {.l_onoff = (unsigned short)(on != 0), .l_linger = (unsigned short)secs};
            r = setsockopt(f->s, hl, ho, (const char *)&lg, sizeof lg);
        } else {
            int iv = 0;  // (a value of 1 to 4 bytes, as an int; IP_ADD_MEMBERSHIP's 8 as they are)
            if (vl > 4) r = setsockopt(f->s, hl, ho, (const char *)v, (int)vl);
            else {
                if (v && vl == 1) iv = v[0];
                else if (v && vl >= 4) memcpy(&iv, v, 4);
                r = setsockopt(f->s, hl, ho, (const char *)&iv, sizeof iv);
            }
        }
        if (r) { LOG("[bsd] setsockopt %#x/%#x failed (error %d)\n", level, opt, hs_err()); bsd_fail(resp); }
        else bsd_out(resp, 0, 0);
        return;
    }
    case 22: {  // Shutdown(fd, how)
        BsdFd *f = fd_get(IN(int32_t, 0));
        if (!f) bsd_out(resp, -1, B_EBADF);
        else if (shutdown(f->s, IN(int32_t, 4))) bsd_fail(resp);
        else bsd_out(resp, 0, 0);
        return;
    }
    case 23: {  // ShutdownAllSockets(how)
        pthread_mutex_lock(&g_fd_mu);
        for (int i = 0; i < BSD_FDS; i++) if (g_fd[i].used) shutdown(g_fd[i].s, IN(int32_t, 0));
        pthread_mutex_unlock(&g_fd_mu);
        bsd_out(resp, 0, 0);
        return;
    }
    case 26: {  // Close(fd)
        int fd = IN(int32_t, 0);
        pthread_mutex_lock(&g_fd_mu);
        BsdFd *f = fd_get(fd);
        if (f) { hs_close(f->s); memset(f, 0, sizeof *f); }
        pthread_mutex_unlock(&g_fd_mu);
        bsd_out(resp, f ? 0 : -1, B_EBADF);
        return;
    }
    default:
        LOG("[bsd] %s cmd %u: not supported\n", s->name, req->cmd);
        bsd_out(resp, -1, B_EOPNOTSUPP);
    }
}
SERVICE("bsd:u", bsd_u) { bsd(s, req, resp); }
SERVICE("bsd:s", bsd_s) { bsd(s, req, resp); }
