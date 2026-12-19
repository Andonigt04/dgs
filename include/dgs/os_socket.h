#pragma once
/**
 * @file os_socket.h
 * @brief THE SOCKETS OF EACH SYSTEM. The client library is built on Linux and on Windows (Winsock); everything that is
 *        not the same call there has its one name here. The nodes stay Linux-only.
 *
 * A descriptor is an `int` on both: a Windows SOCKET is a kernel handle, whose value fits in 32 bits by contract.
 */
#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <mstcpip.h>
#  ifdef _MSC_VER
#    pragma comment(lib, "ws2_32.lib")
#    include <basetsd.h>
     typedef SSIZE_T ssize_t;
#  endif
// <windows.h> macros that collide with ordinary names.
#  undef ERROR
#  undef near
#  undef far
#else
#  include <arpa/inet.h>
#  include <cerrno>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/time.h>
#  include <sys/uio.h>
#  include <unistd.h>
#endif

namespace DGS::os
{
#ifdef _WIN32
    /// Winsock must be started once per process, before the first socket.
    inline void netStart()
    {
        static const bool started = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
        (void)started;
    }
    inline int  closeFd(int fd)      { return ::closesocket((SOCKET)fd); }
    inline int  lastError()          { return WSAGetLastError(); }
    /// "Nothing yet", as opposed to a dead connection.
    inline bool wouldBlock(int e)    { return e == WSAEWOULDBLOCK || e == WSAETIMEDOUT || e == WSAEINTR; }
    inline bool connecting(int e)    { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
    inline bool setNonBlocking(int fd, bool on) { u_long v = on ? 1 : 0; return ::ioctlsocket((SOCKET)fd, FIONBIO, &v) == 0; }
    inline int  pollFd(pollfd* p, int timeoutMs) { return ::WSAPoll(p, 1, timeoutMs); }
    inline int  setOpt(int fd, int level, int name, const void* v, int n) { return ::setsockopt((SOCKET)fd, level, name, (const char*)v, n); }
    inline int  getOpt(int fd, int level, int name, void* v, socklen_t* n) { return ::getsockopt((SOCKET)fd, level, name, (char*)v, n); }
    inline ssize_t recvFd(int fd, void* b, size_t n) { return ::recv((SOCKET)fd, (char*)b, (int)n, 0); }
    inline ssize_t sendFd(int fd, const void* b, size_t n) { return ::send((SOCKET)fd, (const char*)b, (int)n, 0); }
    inline ssize_t sendToFd(int fd, const void* b, size_t n, const sockaddr* a, socklen_t l) { return ::sendto((SOCKET)fd, (const char*)b, (int)n, 0, a, l); }
    inline ssize_t recvFromFd(int fd, void* b, size_t n, sockaddr* a, socklen_t* l) { return ::recvfrom((SOCKET)fd, (char*)b, (int)n, 0, a, l); }
    /// SO_RCVTIMEO / SO_SNDTIMEO: here a DWORD of milliseconds, not a timeval.
    inline bool setTimeoutMs(int fd, int which, int ms) { DWORD v = (DWORD)ms; return setOpt(fd, SOL_SOCKET, which, &v, sizeof(v)) == 0; }
    inline int  timeoutMs(int fd, int which)
    {
        DWORD v = 0; socklen_t n = sizeof(v);
        return getOpt(fd, SOL_SOCKET, which, &v, &n) == 0 && v > 0 ? (int)v : -1;
    }
    inline ssize_t recvNow(int fd, void* b, size_t n)   // MSG_DONTWAIT does not exist
    {
        pollfd p{ (SOCKET)fd, POLLIN, 0 };
        const int k = ::WSAPoll(&p, 1, 0);
        if (k == 0) { WSASetLastError(WSAEWOULDBLOCK); return -1; }
        return recvFd(fd, b, n);
    }
    using IoVec = WSABUF;
    inline IoVec   ioVec(const void* p, size_t n) { IoVec v; v.buf = (CHAR*)p; v.len = (ULONG)n; return v; }
    inline size_t  ioLen(const IoVec& v)          { return v.len; }
    inline void    ioSkip(IoVec& v, size_t n)     { v.buf += n; v.len -= (ULONG)n; }
    inline ssize_t writeV(int fd, IoVec* v, int n)
    {
        DWORD sent = 0;
        return ::WSASend((SOCKET)fd, v, (DWORD)n, &sent, 0, nullptr, nullptr) == 0 ? (ssize_t)sent : -1;
    }
    /// What a UDP socket needs to behave as on Linux: IPv4 through an IPv6 socket (off by default here), and an ICMP
    /// "port unreachable" from one peer not turning into an error of the next `recvfrom`.
    inline void tuneUdp(int fd, int family)
    {
        if (family == AF_INET6) { DWORD no = 0; setOpt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no)); }
        BOOL report = FALSE; DWORD out = 0;
        ::WSAIoctl((SOCKET)fd, _WSAIOW(IOC_VENDOR, 12) /*SIO_UDP_CONNRESET*/, &report, sizeof(report), nullptr, 0, &out, nullptr, nullptr);
    }
    inline void tuneListen(int fd, int family) { if (family == AF_INET6) { DWORD no = 0; setOpt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no)); } }
#else
    inline void netStart() {}
    inline int  closeFd(int fd)      { return ::close(fd); }
    inline int  lastError()          { return errno; }
    inline bool wouldBlock(int e)    { return e == EAGAIN || e == EWOULDBLOCK || e == EINTR; }
    inline bool connecting(int e)    { return e == EINPROGRESS; }
    inline bool setNonBlocking(int fd, bool on)
    {
        const int f = ::fcntl(fd, F_GETFL, 0);
        return f >= 0 && ::fcntl(fd, F_SETFL, on ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK)) >= 0;
    }
    inline int  pollFd(pollfd* p, int timeoutMs) { return ::poll(p, 1, timeoutMs); }
    inline int  setOpt(int fd, int level, int name, const void* v, int n) { return ::setsockopt(fd, level, name, v, (socklen_t)n); }
    inline int  getOpt(int fd, int level, int name, void* v, socklen_t* n) { return ::getsockopt(fd, level, name, v, n); }
    inline ssize_t recvFd(int fd, void* b, size_t n) { return ::recv(fd, b, n, 0); }
    inline ssize_t sendFd(int fd, const void* b, size_t n) { return ::send(fd, b, n, 0); }
    inline ssize_t sendToFd(int fd, const void* b, size_t n, const sockaddr* a, socklen_t l) { return ::sendto(fd, b, n, 0, a, l); }
    inline ssize_t recvFromFd(int fd, void* b, size_t n, sockaddr* a, socklen_t* l) { return ::recvfrom(fd, b, n, 0, a, l); }
    inline bool setTimeoutMs(int fd, int which, int ms)
    {
        timeval tv{}; tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
        return setOpt(fd, SOL_SOCKET, which, &tv, sizeof(tv)) == 0;
    }
    inline int  timeoutMs(int fd, int which)
    {
        timeval tv{}; socklen_t n = sizeof(tv);
        if (getOpt(fd, SOL_SOCKET, which, &tv, &n) != 0) return -1;
        const long ms = (long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
        return ms > 0 ? (int)ms : -1;
    }
    inline ssize_t recvNow(int fd, void* b, size_t n) { return ::recv(fd, b, n, MSG_DONTWAIT); }
    using IoVec = iovec;
    inline IoVec   ioVec(const void* p, size_t n) { return { const_cast<void*>(p), n }; }
    inline size_t  ioLen(const IoVec& v)          { return v.iov_len; }
    inline void    ioSkip(IoVec& v, size_t n)     { v.iov_base = (uint8_t*)v.iov_base + n; v.iov_len -= n; }
    inline ssize_t writeV(int fd, IoVec* v, int n) { return ::writev(fd, v, n); }
    inline void    tuneUdp(int, int) {}
    inline void    tuneListen(int, int) {}
#endif
}
