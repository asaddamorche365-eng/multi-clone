// Per-clone proxy: hooks libc sockets inside one virtual app process.
// TCP goes through SOCKS5 or HTTP CONNECT; UDP to the internet is refused; no direct fallback.
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#ifdef PROXY_HOST_TEST
extern "C" int DobbyHook(void *, void *, void **);
#else
#include "../Dobby/dobby.h"
#endif

namespace {
int (*o_connect)(int, const sockaddr *, socklen_t);
ssize_t (*o_sendto)(int, const void *, size_t, int, const sockaddr *, socklen_t);
ssize_t (*o_sendmsg)(int, const msghdr *, int);
bool g_socks, g_ready;
std::string g_user, g_pass;
sockaddr_in g_proxy;

bool isLocal(const sockaddr *a) {
    if (!a) return true;
    if (a->sa_family == AF_INET) {
#ifdef PROXY_HOST_TEST
        return false;
#else
        return (ntohl(((const sockaddr_in *) a)->sin_addr.s_addr) >> 24) == 127;
#endif
    }
    if (a->sa_family == AF_INET6) {
        const in6_addr &v = ((const sockaddr_in6 *) a)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v)) return v.s6_addr[12] == 127;
        return IN6_IS_ADDR_LOOPBACK(&v);
    }
    return true; // unix, netlink etc.
}

bool isUdp(int fd) {
    int t = 0;
    socklen_t l = sizeof(t);
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &l) == 0 && t == SOCK_DGRAM;
}

bool sendAll(int fd, const std::string &s) {
    size_t off = 0;
    while (off < s.size()) {
        ssize_t n = send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += n;
    }
    return true;
}

bool recvN(int fd, unsigned char *p, size_t n) {
    while (n) {
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

std::string base64(const std::string &in) {
    static const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = -6;
    for (unsigned char c : in) {
        val = (val << 8) | c;
        bits += 8;
        while (bits >= 0) {
            out += t[(val >> bits) & 63];
            bits -= 6;
        }
    }
    if (bits > -6) out += t[((val << 8) >> (bits + 8)) & 63];
    while (out.size() % 4) out += '=';
    return out;
}

bool socks5(int fd, const unsigned char *ip, int ipLen, uint16_t netPort) {
    unsigned char r[262];
    bool auth = !g_user.empty();
    if (!sendAll(fd, std::string("\x05\x01", 2) + (char) (auth ? 2 : 0))) return false;
    if (!recvN(fd, r, 2) || r[0] != 5 || r[1] != (auth ? 2 : 0)) return false;
    if (auth) {
        std::string m("\x01", 1);
        m += (char) g_user.size();
        m += g_user;
        m += (char) g_pass.size();
        m += g_pass;
        if (!sendAll(fd, m) || !recvN(fd, r, 2) || r[1] != 0) return false;
    }
    std::string q("\x05\x01\x00", 3);
    q += (char) (ipLen == 4 ? 1 : 4);
    q.append((const char *) ip, ipLen);
    q.append((const char *) &netPort, 2);
    if (!sendAll(fd, q) || !recvN(fd, r, 4) || r[1] != 0) return false;
    size_t rest;
    if (r[3] == 1) rest = 6;
    else if (r[3] == 4) rest = 18;
    else {
        if (!recvN(fd, r, 1)) return false;
        rest = r[0] + 2;
    }
    return recvN(fd, r, rest);
}

bool httpConnect(int fd, const unsigned char *ip, int ipLen, uint16_t netPort) {
    char host[INET6_ADDRSTRLEN];
    inet_ntop(ipLen == 4 ? AF_INET : AF_INET6, ip, host, sizeof(host));
    std::string target = ipLen == 4 ? host : "[" + std::string(host) + "]";
    target += ":" + std::to_string(ntohs(netPort));
    std::string q = "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n";
    if (!g_user.empty()) q += "Proxy-Authorization: Basic " + base64(g_user + ":" + g_pass) + "\r\n";
    q += "\r\n";
    if (!sendAll(fd, q)) return false;
    std::string head;
    unsigned char c;
    while (head.size() < 8192 && recvN(fd, &c, 1)) {
        head += (char) c;
        if (head.size() >= 4 && head.compare(head.size() - 4, 4, "\r\n\r\n") == 0)
            return head.size() > 12 && head.compare(9, 3, "200") == 0;
    }
    return false;
}

int my_connect(int fd, const sockaddr *addr, socklen_t len) {
    if (isLocal(addr)) return o_connect(fd, addr, len);
    if (isUdp(fd) || !g_ready) {
        errno = ENETUNREACH;
        return -1;
    }
    unsigned char ip[16];
    int ipLen = 4;
    uint16_t port;
    sockaddr_storage to{};
    socklen_t toLen;
    if (addr->sa_family == AF_INET) {
        auto *a = (const sockaddr_in *) addr;
        memcpy(ip, &a->sin_addr, 4);
        port = a->sin_port;
        memcpy(&to, &g_proxy, sizeof(g_proxy));
        toLen = sizeof(g_proxy);
    } else {
        auto *a = (const sockaddr_in6 *) addr;
        port = a->sin6_port;
        if (IN6_IS_ADDR_V4MAPPED(&a->sin6_addr)) {
            memcpy(ip, a->sin6_addr.s6_addr + 12, 4);
        } else {
            ipLen = 16;
            memcpy(ip, a->sin6_addr.s6_addr, 16);
        }
        auto *p = (sockaddr_in6 *) &to;
        p->sin6_family = AF_INET6;
        p->sin6_port = g_proxy.sin_port;
        p->sin6_addr.s6_addr[10] = p->sin6_addr.s6_addr[11] = 0xff;
        memcpy(p->sin6_addr.s6_addr + 12, &g_proxy.sin_addr, 4);
        toLen = sizeof(sockaddr_in6);
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    timeval tv{15, 0}, none{0, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    bool ok = o_connect(fd, (sockaddr *) &to, toLen) == 0 &&
              (g_socks ? socks5(fd, ip, ipLen, port) : httpConnect(fd, ip, ipLen, port));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &none, sizeof(none));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof(none));
    fcntl(fd, F_SETFL, flags);
    if (ok) return 0;
    shutdown(fd, SHUT_RDWR);
    errno = ECONNREFUSED;
    return -1;
}

ssize_t my_sendto(int fd, const void *b, size_t n, int f, const sockaddr *a, socklen_t l) {
    if (a && !isLocal(a) && isUdp(fd)) {
        errno = ENETUNREACH;
        return -1;
    }
    return o_sendto(fd, b, n, f, a, l);
}

ssize_t my_sendmsg(int fd, const msghdr *m, int f) {
    if (m && m->msg_name && !isLocal((const sockaddr *) m->msg_name) && isUdp(fd)) {
        errno = ENETUNREACH;
        return -1;
    }
    return o_sendmsg(fd, m, f);
}
}

// Returns false only if the hooks could not be installed.
bool installProxy(bool socks, const char *host, int port, const char *user, const char *pass) {
    g_socks = socks;
    g_user = user;
    g_pass = pass;
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (port > 0 && getaddrinfo(host, nullptr, &hints, &res) == 0 && res) {
        g_proxy = *(sockaddr_in *) res->ai_addr;
        g_proxy.sin_port = htons(port);
        g_ready = true; // otherwise all internet connects fail
        freeaddrinfo(res);
    }
    return DobbyHook((void *) connect, (void *) my_connect, (void **) &o_connect) == 0 &&
           DobbyHook((void *) sendto, (void *) my_sendto, (void **) &o_sendto) == 0 &&
           DobbyHook((void *) sendmsg, (void *) my_sendmsg, (void **) &o_sendmsg) == 0;
}
