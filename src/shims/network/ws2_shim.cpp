#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "common/logger.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

namespace {

HMODULE GetSystemWs2() {
    static HMODULE sys = LoadLibraryExW(L"ws2_32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return sys;
}

template <typename Fn>
Fn ResolveWs2(const char* name, std::uint16_t ord = 0) {
    HMODULE h = GetSystemWs2();
    if (!h) return nullptr;
    FARPROC p = name ? GetProcAddress(h, name) : nullptr;
    if (!p && ord != 0) {
        p = GetProcAddress(h, reinterpret_cast<LPCSTR>(static_cast<ULONG_PTR>(ord)));
    }
    return reinterpret_cast<Fn>(p);
}

void SetRealWsaError(int err) {
    using Fn = void(WSAAPI*)(int);
    static Fn fn = ResolveWs2<Fn>("WSASetLastError");
    if (fn) fn(err);
    else SetLastError(static_cast<DWORD>(err));
}

std::uint32_t NetToHost32(std::uint32_t v) {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8)  |
           ((v & 0x00FF0000u) >> 8)  |
           ((v & 0xFF000000u) >> 24);
}

std::uint16_t NetToHost16(std::uint16_t v) {
    return static_cast<std::uint16_t>((v << 8) | (v >> 8));
}

bool IsLoopbackSockaddr(const struct sockaddr* addr, int namelen) {
    if (!addr || namelen < static_cast<int>(sizeof(addr->sa_family))) return false;
    if (addr->sa_family == AF_INET && namelen >= static_cast<int>(sizeof(sockaddr_in))) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(addr);
        const std::uint32_t ip = NetToHost32(sin->sin_addr.s_addr);
        return (ip >> 24) == 127u; // 127.0.0.0/8 Loopback
    }
    if (addr->sa_family == AF_INET6 && namelen >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(addr);
        if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr) != 0) {
            return true;
        }
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&sin6->sin6_addr);
        bool v4_mapped = true;
        for (int i = 0; i < 10; ++i) {
            if (bytes[i] != 0) {
                v4_mapped = false;
                break;
            }
        }
        return v4_mapped && bytes[10] == 0xFFu && bytes[11] == 0xFFu && bytes[12] == 127u;
    }
    return false;
}

bool IsLoopbackHostName(const char* name) {
    if (!name || *name == '\0') return false;
    std::string s(name);
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s == "localhost" || s == "127.0.0.1" || s == "::1";
}

std::string FormatSockaddr(const struct sockaddr* addr, int namelen) {
    if (!addr) return "<null>";
    if (addr->sa_family == AF_INET && namelen >= static_cast<int>(sizeof(sockaddr_in))) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(addr);
        const std::uint32_t ip = NetToHost32(sin->sin_addr.s_addr);
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u:%u",
                      (ip >> 24) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 8) & 0xFFu, ip & 0xFFu,
                      static_cast<unsigned>(NetToHost16(sin->sin_port)));
        return buf;
    }
    return "af=" + std::to_string(addr->sa_family);
}

} // namespace

extern "C" {

SOCKET WSAAPI xsx_impl_accept(SOCKET s, struct sockaddr* addr, int* addrlen) {
    static auto fn = ResolveWs2<decltype(&accept)>("accept", 1);
    return fn ? fn(s, addr, addrlen) : INVALID_SOCKET;
}

int WSAAPI xsx_impl_bind(SOCKET s, const struct sockaddr* name, int namelen) {
    static auto fn = ResolveWs2<decltype(&bind)>("bind", 2);
    return fn ? fn(s, name, namelen) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_closesocket(SOCKET s) {
    static auto fn = ResolveWs2<decltype(&closesocket)>("closesocket", 3);
    return fn ? fn(s) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_connect(SOCKET s, const struct sockaddr* name, int namelen) {
    if (!IsLoopbackSockaddr(name, namelen)) {
        XSX_LOG_INFO("NET_GUARD", "Blocked outbound WS2 connect -> " + FormatSockaddr(name, namelen));
        SetRealWsaError(WSAECONNREFUSED);
        return SOCKET_ERROR;
    }
    static auto fn = ResolveWs2<decltype(&connect)>("connect", 4);
    return fn ? fn(s, name, namelen) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_getsockname(SOCKET s, struct sockaddr* name, int* namelen) {
    static auto fn = ResolveWs2<decltype(&getsockname)>("getsockname", 6);
    return fn ? fn(s, name, namelen) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_getsockopt(SOCKET s, int level, int optname, char* optval, int* optlen) {
    static auto fn = ResolveWs2<decltype(&getsockopt)>("getsockopt", 7);
    return fn ? fn(s, level, optname, optval, optlen) : SOCKET_ERROR;
}

u_short WSAAPI xsx_impl_htons(u_short hostshort) {
    static auto fn = ResolveWs2<decltype(&htons)>("htons", 9);
    return fn ? fn(hostshort) : hostshort;
}

int WSAAPI xsx_impl_ioctlsocket(SOCKET s, long cmd, u_long* argp) {
    static auto fn = ResolveWs2<decltype(&ioctlsocket)>("ioctlsocket", 10);
    return fn ? fn(s, cmd, argp) : SOCKET_ERROR;
}

unsigned long WSAAPI xsx_impl_inet_addr(const char* cp) {
    static auto fn = ResolveWs2<decltype(&inet_addr)>("inet_addr", 11);
    return fn ? fn(cp) : INADDR_NONE;
}

int WSAAPI xsx_impl_listen(SOCKET s, int backlog) {
    static auto fn = ResolveWs2<decltype(&listen)>("listen", 13);
    return fn ? fn(s, backlog) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_recv(SOCKET s, char* buf, int len, int flags) {
    static auto fn = ResolveWs2<decltype(&recv)>("recv", 16);
    return fn ? fn(s, buf, len, flags) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_recvfrom(SOCKET s, char* buf, int len, int flags, struct sockaddr* from, int* fromlen) {
    static auto fn = ResolveWs2<decltype(&recvfrom)>("recvfrom", 17);
    return fn ? fn(s, buf, len, flags, from, fromlen) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_select(int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds, const struct timeval* timeout) {
    static auto fn = ResolveWs2<decltype(&select)>("select", 18);
    return fn ? fn(nfds, readfds, writefds, exceptfds, timeout) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_send(SOCKET s, const char* buf, int len, int flags) {
    static auto fn = ResolveWs2<decltype(&send)>("send", 19);
    return fn ? fn(s, buf, len, flags) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_sendto(SOCKET s, const char* buf, int len, int flags, const struct sockaddr* to, int tolen) {
    if (to && !IsLoopbackSockaddr(to, tolen)) {
        XSX_LOG_INFO("NET_GUARD", "Blocked outbound WS2 sendto -> " + FormatSockaddr(to, tolen));
        SetRealWsaError(WSAECONNREFUSED);
        return SOCKET_ERROR;
    }
    static auto fn = ResolveWs2<decltype(&sendto)>("sendto", 20);
    return fn ? fn(s, buf, len, flags, to, tolen) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_setsockopt(SOCKET s, int level, int optname, const char* optval, int optlen) {
    static auto fn = ResolveWs2<decltype(&setsockopt)>("setsockopt", 21);
    return fn ? fn(s, level, optname, optval, optlen) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_shutdown(SOCKET s, int how) {
    static auto fn = ResolveWs2<decltype(&shutdown)>("shutdown", 22);
    return fn ? fn(s, how) : SOCKET_ERROR;
}

SOCKET WSAAPI xsx_impl_socket(int af, int type, int protocol) {
    static auto fn = ResolveWs2<decltype(&socket)>("socket", 23);
    return fn ? fn(af, type, protocol) : INVALID_SOCKET;
}

struct hostent* WSAAPI xsx_impl_gethostbyname(const char* name) {
    if (!IsLoopbackHostName(name)) {
        XSX_LOG_INFO("NET_GUARD", std::string("Blocked gethostbyname: ") + (name ? name : "<null>"));
        SetRealWsaError(WSAHOST_NOT_FOUND);
        return nullptr;
    }
    using Fn = struct hostent*(WSAAPI*)(const char*);
    static Fn fn = ResolveWs2<Fn>("gethostbyname", 52);
    return fn ? fn(name) : nullptr;
}

int WSAAPI xsx_impl_gethostname(char* name, int namelen) {
    static auto fn = ResolveWs2<decltype(&gethostname)>("gethostname", 57);
    return fn ? fn(name, namelen) : SOCKET_ERROR;
}

int WSAAPI xsx_impl_WSAGetLastError() {
    static auto fn = ResolveWs2<decltype(&WSAGetLastError)>("WSAGetLastError", 111);
    return fn ? fn() : WSAEINVAL;
}

int WSAAPI xsx_impl_WSAStartup(WORD wVersionRequested, LPWSADATA lpWSAData) {
    static auto fn = ResolveWs2<decltype(&WSAStartup)>("WSAStartup", 115);
    return fn ? fn(wVersionRequested, lpWSAData) : WSASYSNOTREADY;
}

int WSAAPI xsx_impl___WSAFDIsSet(SOCKET fd, fd_set* set) {
    using Fn = int(WSAAPI*)(SOCKET, fd_set*);
    static Fn fn = ResolveWs2<Fn>("__WSAFDIsSet", 151);
    return fn ? fn(fd, set) : 0;
}

void WSAAPI xsx_impl_freeaddrinfo(struct addrinfo* ai) {
    static auto fn = ResolveWs2<decltype(&freeaddrinfo)>("freeaddrinfo");
    if (fn) fn(ai);
}

int WSAAPI xsx_impl_getaddrinfo(const char* nodename,
                                const char* servname,
                                const struct addrinfo* hints,
                                struct addrinfo** res) {
    const bool passive_bind = (nodename == nullptr && hints != nullptr && (hints->ai_flags & AI_PASSIVE) != 0);
    if (!passive_bind && !IsLoopbackHostName(nodename)) {
        XSX_LOG_INFO("NET_GUARD", std::string("Blocked DNS getaddrinfo: ") + (nodename ? nodename : "<null>"));
        SetRealWsaError(WSAHOST_NOT_FOUND);
        if (res) *res = nullptr;
        return WSAHOST_NOT_FOUND;
    }
    static auto fn = ResolveWs2<decltype(&getaddrinfo)>("getaddrinfo");
    return fn ? fn(nodename, servname, hints, res) : WSAHOST_NOT_FOUND;
}

INT WSAAPI xsx_impl_inet_pton(INT family, PCSTR addr_str, PVOID addr_buf) {
    static auto fn = ResolveWs2<decltype(&inet_pton)>("inet_pton");
    return fn ? fn(family, addr_str, addr_buf) : -1;
}

} // extern "C"
