// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <net/socket.h>

// NOTE: This should be SCE_NET_##errname but it causes vitaQuake to softlock in online games
#ifdef _WIN32
#define ERROR_CASE(errname) \
    case (WSA##errname):    \
        return SCE_NET_ERROR_##errname;
#else
#define ERROR_CASE(errname) \
    case (errname):         \
        return SCE_NET_ERROR_##errname;
#endif

int PosixSocket::translate_return_value(int retval) {
    if (retval < 0) {
#ifdef _WIN32
        switch (WSAGetLastError()) {
#else
        switch (errno) {
#endif
#ifndef _WIN32 // These errorcodes don't exist in WinSock
            ERROR_CASE(EPERM)
            ERROR_CASE(ENOENT)
            ERROR_CASE(ESRCH)
            ERROR_CASE(EIO)
            ERROR_CASE(ENXIO)
            ERROR_CASE(E2BIG)
            ERROR_CASE(ENOEXEC)
            ERROR_CASE(EDEADLK)
            ERROR_CASE(ENOMEM)
            ERROR_CASE(ECHILD)
            ERROR_CASE(EBUSY)
            ERROR_CASE(EEXIST)
            ERROR_CASE(EXDEV)
            ERROR_CASE(ENODEV)
            ERROR_CASE(ENOTDIR)
            ERROR_CASE(EISDIR)
            ERROR_CASE(ENFILE)
            ERROR_CASE(ENOTTY)
            ERROR_CASE(ETXTBSY)
            ERROR_CASE(EFBIG)
            ERROR_CASE(ENOSPC)
            ERROR_CASE(ESPIPE)
            ERROR_CASE(EROFS)
            ERROR_CASE(EMLINK)
            ERROR_CASE(EPIPE)
            ERROR_CASE(EDOM)
            ERROR_CASE(ERANGE)
            ERROR_CASE(ENOLCK)
            ERROR_CASE(ENOSYS)
            ERROR_CASE(EIDRM)
            ERROR_CASE(EOVERFLOW)
            ERROR_CASE(EILSEQ)
            ERROR_CASE(ENOTSUP)
            ERROR_CASE(ECANCELED)
            ERROR_CASE(EBADMSG)
            ERROR_CASE(ENODATA)
            ERROR_CASE(ENOSR)
            ERROR_CASE(ENOSTR)
            ERROR_CASE(ETIME)
#endif
            ERROR_CASE(EINTR)
            ERROR_CASE(EBADF)
            ERROR_CASE(EACCES)
            ERROR_CASE(EFAULT)
            ERROR_CASE(EINVAL)
            ERROR_CASE(EMFILE)
            ERROR_CASE(EWOULDBLOCK)
            ERROR_CASE(EINPROGRESS)
            ERROR_CASE(EALREADY)
            ERROR_CASE(ENOTSOCK)
            ERROR_CASE(EDESTADDRREQ)
            ERROR_CASE(EMSGSIZE)
            ERROR_CASE(EPROTOTYPE)
            ERROR_CASE(ENOPROTOOPT)
            ERROR_CASE(EPROTONOSUPPORT)
#if defined(__APPLE__) || defined(_WIN32)
            ERROR_CASE(EOPNOTSUPP)
#endif
            ERROR_CASE(EAFNOSUPPORT)
            ERROR_CASE(EADDRINUSE)
            ERROR_CASE(EADDRNOTAVAIL)
            ERROR_CASE(ENETDOWN)
            ERROR_CASE(ENETUNREACH)
            ERROR_CASE(ENETRESET)
            ERROR_CASE(ECONNABORTED)
            ERROR_CASE(ECONNRESET)
            ERROR_CASE(ENOBUFS)
            ERROR_CASE(EISCONN)
            ERROR_CASE(ENOTCONN)
            ERROR_CASE(ETIMEDOUT)
            ERROR_CASE(ECONNREFUSED)
            ERROR_CASE(ELOOP)
            ERROR_CASE(ENAMETOOLONG)
            ERROR_CASE(EHOSTUNREACH)
            ERROR_CASE(ENOTEMPTY)
        }
        return SCE_NET_ERROR_EINTERNAL;
    }

    // zero and positive values do not need to be translated, as they indicate success or bytes sent/received
    return retval;
}

static void convertSceSockaddrToPosix(const SceNetSockaddr *src, sockaddr *dst) {
    if (src == nullptr || dst == nullptr)
        return;
    const SceNetSockaddrIn *src_in = reinterpret_cast<const SceNetSockaddrIn *>(src);
    sockaddr_in *dst_in = reinterpret_cast<sockaddr_in *>(dst);
    memset(dst_in, 0, sizeof(*dst_in));
    dst_in->sin_family = src_in->sin_family;
    dst_in->sin_port = src_in->sin_port;
    memcpy(&dst_in->sin_addr, &src_in->sin_addr, sizeof(dst_in->sin_addr));
}

static void convertPosixSockaddrToSce(sockaddr *src, SceNetSockaddr *dst) {
    if (src == nullptr || dst == nullptr)
        return;
    SceNetSockaddrIn *dst_in = reinterpret_cast<SceNetSockaddrIn *>(dst);
    memset(dst_in, 0, sizeof(*dst_in));
    dst_in->sin_len = sizeof(*dst_in);
    sockaddr_in *src_in = reinterpret_cast<sockaddr_in *>(src);
    dst_in->sin_family = static_cast<unsigned char>(src_in->sin_family);
    dst_in->sin_port = src_in->sin_port;
    memcpy(&dst_in->sin_addr, &src_in->sin_addr, sizeof(dst_in->sin_addr));
}

static bool abort_pending(std::atomic<bool> &is_aborted) {
    return is_aborted.exchange(false, std::memory_order_acq_rel);
}

static bool should_abort(int abort_flags, int flags) {
    return (abort_flags & flags) != 0;
}

struct InFlightGuard {
    PosixSocket &owner;
    bool active = false;

    explicit InFlightGuard(PosixSocket &owner)
        : owner(owner) {
        owner.in_flight.fetch_add(1, std::memory_order_seq_cst);
        if (owner.is_closed.load(std::memory_order_seq_cst)) {
            release();
            return;
        }
        active = true;
    }

    ~InFlightGuard() {
        if (active)
            release();
    }

    void release() {
        active = false;
        if (owner.in_flight.fetch_sub(1, std::memory_order_seq_cst) == 1) {
            std::lock_guard<std::mutex> lock(owner.close_mutex);
            owner.close_cv.notify_all();
        }
    }
};

int PosixSocket::wait_ready(bool for_read, int timeout_us, int abort_mask) {
    constexpr int slice_ms = 25;
    const bool has_timeout = timeout_us > 0;
    const auto deadline = has_timeout
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us))
        : std::chrono::steady_clock::time_point{};

    for (;;) {
        if (is_closed.load(std::memory_order_seq_cst))
            return SCE_NET_ERROR_EBADF;
        if (should_abort(abort_flags.load(std::memory_order_acquire), abort_mask) || abort_pending(is_aborted))
            return SCE_NET_ERROR_EINTR;

        int wait_ms = slice_ms;
        if (has_timeout) {
            const auto remaining_us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (remaining_us <= 0)
                return SCE_NET_ERROR_EWOULDBLOCK;
            wait_ms = std::min(slice_ms, static_cast<int>((remaining_us + 999) / 1000));
        }

#ifdef _WIN32
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(sock, &fds);
        fd_set except_fds;
        FD_ZERO(&except_fds);
        FD_SET(sock, &except_fds);
        timeval tv{};
        tv.tv_sec = wait_ms / 1000;
        tv.tv_usec = (wait_ms % 1000) * 1000;
        const int res = ::select(0, for_read ? &fds : nullptr, for_read ? nullptr : &fds, &except_fds, &tv);
        if (res > 0)
            return 1;
        if (res < 0)
            return translate_return_value(res);
#else
        pollfd pfd{};
        pfd.fd = sock;
        pfd.events = for_read ? POLLIN : POLLOUT;
        const int res = ::poll(&pfd, 1, wait_ms);
        if (res > 0) {
            if (pfd.revents & POLLNVAL)
                return SCE_NET_ERROR_EBADF;
            return 1;
        }
        if (res < 0) {
            if (errno == EINTR)
                continue;
            return translate_return_value(res);
        }
#endif
    }
}

int PosixSocket::connect(const SceNetSockaddr *addr, unsigned int addrlen) {
    if (should_abort(abort_flags.load(std::memory_order_acquire), SCE_NET_SOCKET_ABORT_FLAG_SND_PRESERVATION))
        return SCE_NET_ERROR_EINTR;

    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    sockaddr addr2{};
    convertSceSockaddrToPosix(addr, &addr2);
    const auto res = ::connect(sock, &addr2, sizeof(sockaddr_in));

    if (is_closed.load(std::memory_order_acquire))
        return SCE_NET_ERROR_EBADF;
    if (abort_pending(is_aborted))
        return SCE_NET_ERROR_EINTR;

    return translate_return_value(res);
}

int PosixSocket::bind(const SceNetSockaddr *addr, unsigned int addrlen) {
    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    sockaddr addr2;
    convertSceSockaddrToPosix(addr, &addr2);
    return translate_return_value(::bind(sock, &addr2, sizeof(sockaddr_in)));
}

int PosixSocket::listen(int backlog) {
    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    return translate_return_value(::listen(sock, backlog));
}

int PosixSocket::get_peer_address(SceNetSockaddr *addr, unsigned int *addrlen) {
    if (!addr || !addrlen)
        return SCE_NET_EINVAL;

    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    sockaddr addr2{};
    socklen_t posix_addrlen = sizeof(addr2);
    const auto res = ::getpeername(sock, &addr2, &posix_addrlen);
    if (res >= 0) {
        convertPosixSockaddrToSce(&addr2, addr);
        *addrlen = sizeof(SceNetSockaddrIn);
    }

    return translate_return_value(res);
}

int PosixSocket::get_socket_address(SceNetSockaddr *addr, unsigned int *addrlen) {
    if (!addr || !addrlen)
        return SCE_NET_EINVAL;

    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    sockaddr addr2{};
    socklen_t posix_addrlen = sizeof(addr2);
    const auto res = ::getsockname(sock, &addr2, &posix_addrlen);
    if (res >= 0) {
        convertPosixSockaddrToSce(&addr2, addr);
        *addrlen = sizeof(SceNetSockaddrIn);
    }
    return translate_return_value(res);
}

int PosixSocket::abort(int flags) {
    abort_flags.fetch_or(flags, std::memory_order_acq_rel);
    is_aborted.store(true, std::memory_order_seq_cst);

    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

#ifdef _WIN32
    auto res = CancelIoEx((HANDLE)sock, nullptr);
    if (res == 0) {
        DWORD err = WSAGetLastError();
        if (err == ERROR_NOT_FOUND)
            return SCE_NET_ERROR_ENOTBLK;
        else
            return SCE_NET_ERROR_EINTERNAL;
    }

    return 0;
#else
    const int res = ::shutdown(sock, SHUT_RDWR);
    // Unconnected datagram/raw sockets return ENOTCONN on shutdown();
    // blocked wait_ready() calls still wake on is_aborted.
    if (res < 0 && errno == ENOTCONN)
        return 0;
    return translate_return_value(res);
#endif
}

int PosixSocket::close() {
    if (is_closed.exchange(true, std::memory_order_seq_cst))
        return SCE_NET_ERROR_EBADF;

    const abs_socket fd = sock;
    if (fd != invalid_socket) {
#ifdef _WIN32
        ::shutdown(fd, SD_BOTH);
#else
        ::shutdown(fd, SHUT_RDWR);
#endif
    }

    {
        std::unique_lock<std::mutex> lock(close_mutex);
        close_cv.wait_for(lock, std::chrono::milliseconds(200), [this]() {
            return in_flight.load(std::memory_order_seq_cst) == 0;
        });
    }

    sock = invalid_socket;
    if (fd == invalid_socket)
        return SCE_NET_ERROR_EBADF;

#ifdef _WIN32
    auto out = closesocket(fd);
#else
    auto out = ::close(fd);
#endif
    return translate_return_value(out);
}

int PosixSocket::shutdown_socket(int how) {
    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    return translate_return_value(shutdown(sock, how));
}

SocketPtr PosixSocket::accept(SceNetSockaddr *addr, unsigned int *addrlen, int &err) {
    if (should_abort(abort_flags.load(std::memory_order_acquire), SCE_NET_SOCKET_ABORT_FLAG_RCV_PRESERVATION)) {
        err = SCE_NET_ERROR_EINTR;
        return nullptr;
    }

    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket) {
        err = SCE_NET_ERROR_EBADF;
        return nullptr;
    }

    if (sockopt_so_nbio.load(std::memory_order_acquire) == 0) {
        const int ready = wait_ready(true, sockopt_so_rcvtimeo_us.load(std::memory_order_acquire), SCE_NET_SOCKET_ABORT_FLAG_RCV_PRESERVATION);
        if (ready <= 0) {
            err = ready;
            return nullptr;
        }
    }

    sockaddr addr2{};
    socklen_t posix_addrlen = sizeof(addr2);
    const abs_socket new_socket = ::accept(sock, &addr2, &posix_addrlen);
    const auto close_accepted = [new_socket]() {
#ifdef _WIN32
        if (new_socket != INVALID_SOCKET)
            closesocket(new_socket);
#else
        if (new_socket >= 0)
            ::close(new_socket);
#endif
    };
    if (is_closed.load(std::memory_order_acquire)) {
        close_accepted();
        err = SCE_NET_ERROR_EBADF;
        return nullptr;
    }
    if (abort_pending(is_aborted)) {
        close_accepted();
        err = SCE_NET_ERROR_EINTR;
        return nullptr;
    }
#ifdef _WIN32
    if (new_socket != INVALID_SOCKET) {
#else
    if (new_socket >= 0) {
#endif
        convertPosixSockaddrToSce(&addr2, addr);
        if (addrlen)
            *addrlen = sizeof(SceNetSockaddrIn);
        return std::make_shared<PosixSocket>(new_socket, sce_type);
    }
    err = translate_return_value(new_socket);
    return nullptr;
}

static int translate_sockopt_level(int level) {
    switch (level) {
    case SCE_NET_SOL_SOCKET: return SOL_SOCKET;
    case SCE_NET_IPPROTO_IP: return IPPROTO_IP;
    case SCE_NET_IPPROTO_TCP: return IPPROTO_TCP;
    }
    return -1;
}

#define CASE_SETSOCKOPT(opt) \
    case SCE_NET_##opt:      \
        return translate_return_value(setsockopt(sock, level, opt, reinterpret_cast<const char *>(optval), optlen))

#define CASE_SETSOCKOPT_VALUE(opt, value) \
    case opt:                             \
        if (optlen != sizeof(*value)) {   \
            return SCE_NET_ERROR_EFAULT;  \
        }                                 \
        memcpy(value, optval, optlen);    \
        return 0

int PosixSocket::set_socket_options(int level, int optname, const void *optval, unsigned int optlen) {
    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    level = translate_sockopt_level(level);
    if (level == SOL_SOCKET) {
        switch (optname) {
            CASE_SETSOCKOPT(SO_REUSEADDR);
            CASE_SETSOCKOPT(SO_KEEPALIVE);
            CASE_SETSOCKOPT(SO_BROADCAST);
            CASE_SETSOCKOPT(SO_LINGER);
            CASE_SETSOCKOPT(SO_OOBINLINE);
            CASE_SETSOCKOPT(SO_SNDBUF);
            CASE_SETSOCKOPT(SO_RCVBUF);
            CASE_SETSOCKOPT(SO_SNDLOWAT);
            CASE_SETSOCKOPT(SO_RCVLOWAT);
            CASE_SETSOCKOPT(SO_ERROR);
            CASE_SETSOCKOPT(SO_TYPE);
            CASE_SETSOCKOPT_VALUE(SCE_NET_SO_REUSEPORT, &sockopt_so_reuseport);
            CASE_SETSOCKOPT_VALUE(SCE_NET_SO_USECRYPTO, &sockopt_so_usecrypto);
            CASE_SETSOCKOPT_VALUE(SCE_NET_SO_USESIGNATURE, &sockopt_so_usesignature);
            CASE_SETSOCKOPT_VALUE(SCE_NET_SO_TPPOLICY, &sockopt_so_tppolicy);
        case SCE_NET_SO_ONESBCAST:
            if (optlen != sizeof(sockopt_so_onesbcast))
                return SCE_NET_ERROR_EFAULT;
            memcpy(&sockopt_so_onesbcast, optval, optlen);

            // Sets the option to allow sending broadcast packets on a socket
            return translate_return_value(setsockopt(sock, level, SO_BROADCAST, reinterpret_cast<const char *>(optval), optlen));
        case SCE_NET_SO_SNDTIMEO:
        case SCE_NET_SO_RCVTIMEO: {
            if (optlen != sizeof(int))
                return SCE_NET_ERROR_EFAULT;

            std::vector<char> val;
            const auto optname_nat = (optname == SCE_NET_SO_SNDTIMEO) ? SO_SNDTIMEO : SO_RCVTIMEO;
            int timeout_us = *reinterpret_cast<const int *>(optval);
#ifdef _WIN32
            DWORD timeout = timeout_us / 1000;
            val.insert(val.end(), reinterpret_cast<char *>(&timeout), reinterpret_cast<char *>(&timeout) + sizeof(timeout));
            optlen = sizeof(timeout);
#else
            timeval timeout{
                .tv_sec = timeout_us / 1000000,
                .tv_usec = timeout_us % 1000000
            };
            val.insert(val.end(), reinterpret_cast<char *>(&timeout), reinterpret_cast<char *>(&timeout) + sizeof(timeout));
            optlen = sizeof(timeout);
#endif
            const int res = translate_return_value(setsockopt(sock, level, optname_nat, val.data(), optlen));
            if (res >= 0) {
                if (optname == SCE_NET_SO_RCVTIMEO)
                    sockopt_so_rcvtimeo_us.store(timeout_us, std::memory_order_release);
                else
                    sockopt_so_sndtimeo_us.store(timeout_us, std::memory_order_release);
            }
            return res;
        }
        case SCE_NET_SO_NAME:
            return SCE_NET_ERROR_EINVAL; // don't support set for name
        case SCE_NET_SO_NBIO: {
            if (optlen != sizeof(int))
                return SCE_NET_ERROR_EFAULT;
            int nbio = 0;
            memcpy(&nbio, optval, optlen);
            sockopt_so_nbio.store(nbio, std::memory_order_release);
#ifdef _WIN32
            u_long mode = static_cast<u_long>(nbio);
            return translate_return_value(ioctlsocket(sock, FIONBIO, &mode));
#else
            return translate_return_value(ioctl(sock, FIONBIO, &nbio));
#endif
        }
        }
    } else if (level == IPPROTO_IP) {
        switch (optname) {
            CASE_SETSOCKOPT(IP_HDRINCL);
            CASE_SETSOCKOPT(IP_TOS);
            CASE_SETSOCKOPT(IP_TTL);
            CASE_SETSOCKOPT(IP_MULTICAST_IF);
            CASE_SETSOCKOPT(IP_MULTICAST_TTL);
            CASE_SETSOCKOPT(IP_MULTICAST_LOOP);
            CASE_SETSOCKOPT(IP_ADD_MEMBERSHIP);
            CASE_SETSOCKOPT(IP_DROP_MEMBERSHIP);
            CASE_SETSOCKOPT_VALUE(SCE_NET_IP_TTLCHK, &sockopt_ip_ttlchk);
            CASE_SETSOCKOPT_VALUE(SCE_NET_IP_MAXTTL, &sockopt_ip_maxttl);
        }
    } else if (level == IPPROTO_TCP) {
        switch (optname) {
            CASE_SETSOCKOPT(TCP_NODELAY);
            CASE_SETSOCKOPT(TCP_MAXSEG);
            CASE_SETSOCKOPT_VALUE(SCE_NET_TCP_MSS_TO_ADVERTISE, &sockopt_tcp_mss_to_advertise);
        }
    }

    return SCE_NET_ERROR_EINVAL;
}

#define CASE_GETSOCKOPT(opt)                                                                                                \
    case SCE_NET_##opt: {                                                                                                   \
        socklen_t optlen_temp = *optlen;                                                                                    \
        auto retval = translate_return_value(getsockopt(sock, level, opt, reinterpret_cast<char *>(optval), &optlen_temp)); \
        *optlen = optlen_temp;                                                                                              \
        return retval;                                                                                                      \
    }
#define CASE_GETSOCKOPT_VALUE(opt, value)   \
    case opt:                               \
        if (*optlen < sizeof(value)) {      \
            *optlen = sizeof(value);        \
            return SCE_NET_ERROR_EFAULT;    \
        }                                   \
        *optlen = sizeof(value);            \
        *(decltype(value) *)optval = value; \
        return 0;

int PosixSocket::get_socket_options(int level, int optname, void *optval, unsigned int *optlen) {
    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    level = translate_sockopt_level(level);
    if (level == SOL_SOCKET) {
        switch (optname) {
            CASE_GETSOCKOPT(SO_REUSEADDR);
            CASE_GETSOCKOPT(SO_KEEPALIVE);
            CASE_GETSOCKOPT(SO_BROADCAST);
            CASE_GETSOCKOPT(SO_LINGER);
            CASE_GETSOCKOPT(SO_OOBINLINE);
            CASE_GETSOCKOPT(SO_SNDBUF);
            CASE_GETSOCKOPT(SO_RCVBUF);
            CASE_GETSOCKOPT(SO_SNDLOWAT);
            CASE_GETSOCKOPT(SO_RCVLOWAT);
            CASE_GETSOCKOPT(SO_SNDTIMEO);
            CASE_GETSOCKOPT(SO_RCVTIMEO);
            CASE_GETSOCKOPT(SO_ERROR);
            CASE_GETSOCKOPT(SO_TYPE);
        case SCE_NET_SO_NBIO: {
            const int nbio = sockopt_so_nbio.load(std::memory_order_acquire);
            if (*optlen < sizeof(nbio)) {
                *optlen = sizeof(nbio);
                return SCE_NET_ERROR_EFAULT;
            }
            *optlen = sizeof(nbio);
            memcpy(optval, &nbio, sizeof(nbio));
            return 0;
        }
            CASE_GETSOCKOPT_VALUE(SCE_NET_SO_REUSEPORT, sockopt_so_reuseport);
            CASE_GETSOCKOPT_VALUE(SCE_NET_SO_ONESBCAST, sockopt_so_onesbcast);
            CASE_GETSOCKOPT_VALUE(SCE_NET_SO_USECRYPTO, sockopt_so_usecrypto);
            CASE_GETSOCKOPT_VALUE(SCE_NET_SO_USESIGNATURE, sockopt_so_usesignature);
            CASE_GETSOCKOPT_VALUE(SCE_NET_SO_TPPOLICY, sockopt_so_tppolicy);
            CASE_GETSOCKOPT_VALUE(SCE_NET_SO_NAME, (char)0); // writes an empty string to the output buffer
        }
    } else if (level == IPPROTO_IP) {
        switch (optname) {
            CASE_GETSOCKOPT(IP_HDRINCL);
            CASE_GETSOCKOPT(IP_TOS);
            CASE_GETSOCKOPT(IP_TTL);
            CASE_GETSOCKOPT(IP_MULTICAST_IF);
            CASE_GETSOCKOPT(IP_MULTICAST_TTL);
            CASE_GETSOCKOPT(IP_MULTICAST_LOOP);
            CASE_GETSOCKOPT(IP_ADD_MEMBERSHIP);
            CASE_GETSOCKOPT(IP_DROP_MEMBERSHIP);
            CASE_GETSOCKOPT_VALUE(SCE_NET_IP_TTLCHK, sockopt_ip_ttlchk);
            CASE_GETSOCKOPT_VALUE(SCE_NET_IP_MAXTTL, sockopt_ip_maxttl);
        }
    } else if (level == IPPROTO_TCP) {
        switch (optname) {
            CASE_GETSOCKOPT(TCP_NODELAY);
            CASE_GETSOCKOPT(TCP_MAXSEG);
            CASE_GETSOCKOPT_VALUE(SCE_NET_TCP_MSS_TO_ADVERTISE, sockopt_tcp_mss_to_advertise);
        }
    }
    return SCE_NET_ERROR_EINVAL;
}

static int convertSceFlagsToPosix(int sock_type, int sce_flags) {
    int posix_flags = 0;

    if (sce_flags & SCE_NET_MSG_PEEK)
        posix_flags |= MSG_PEEK;
#ifndef _WIN32
    if (sce_flags & SCE_NET_MSG_DONTWAIT)
        posix_flags |= MSG_DONTWAIT;
#endif
    // MSG_WAITALL is only valid for stream sockets
    if ((sce_flags & SCE_NET_MSG_WAITALL) && ((sock_type == SCE_NET_SOCK_STREAM) || (sock_type == SCE_NET_SOCK_STREAM_P2P)))
        posix_flags |= MSG_WAITALL;

    return posix_flags;
}

// On Windows, MSG_DONTWAIT is not handled natively by recv/send.
// This function uses select() with zero timeout to simulate non-blocking behavior.
static int socket_is_ready(int sock, bool is_read = true) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(sock, &fds);
    timeval timeout{ 0, 0 };
    int res = select(sock + 1, is_read ? &fds : nullptr, is_read ? nullptr : &fds, nullptr, &timeout);
    if (res == 0)
        return SCE_NET_ERROR_EWOULDBLOCK;
    else if (res < 0)
        return PosixSocket::translate_return_value(res);

    return res;
}

int PosixSocket::recv_packet(void *buf, unsigned int len, int flags, SceNetSockaddr *from, unsigned int *fromlen) {
    if (should_abort(abort_flags.load(std::memory_order_acquire), SCE_NET_SOCKET_ABORT_FLAG_RCV_PRESERVATION))
        return SCE_NET_ERROR_EINTR;

    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    const bool nonblocking = (sockopt_so_nbio.load(std::memory_order_acquire) != 0) || ((flags & SCE_NET_MSG_DONTWAIT) != 0);
    const auto posix_flags = convertSceFlagsToPosix(sce_type, flags);

    if (nonblocking) {
        int res = 0;
#ifdef _WIN32
        if (flags & SCE_NET_MSG_DONTWAIT) {
            res = socket_is_ready(sock);
            if (res <= 0)
                return res;
        }
#endif
        if (from == nullptr) {
            res = recv(sock, reinterpret_cast<char *>(buf), len, posix_flags);
        } else {
            sockaddr addr{};
            socklen_t addrlen = (fromlen && *fromlen <= sizeof(addr)) ? static_cast<socklen_t>(*fromlen) : sizeof(addr);
            res = recvfrom(sock, reinterpret_cast<char *>(buf), len, posix_flags, &addr, &addrlen);
            if (res >= 0 && fromlen && *fromlen <= sizeof(addr))
                *fromlen = static_cast<unsigned int>(addrlen);
            if (res > 0)
                convertPosixSockaddrToSce(&addr, from);
        }

        if (is_closed.load(std::memory_order_acquire))
            return SCE_NET_ERROR_EBADF;
        if (abort_pending(is_aborted))
            return SCE_NET_ERROR_EINTR;

        return translate_return_value(res);
    }

    const bool is_stream = (sce_type == SCE_NET_SOCK_STREAM) || (sce_type == SCE_NET_SOCK_STREAM_P2P);
    const bool waitall = is_stream && ((flags & SCE_NET_MSG_WAITALL) != 0) && ((flags & SCE_NET_MSG_PEEK) == 0);
    const int timeout_us = sockopt_so_rcvtimeo_us.load(std::memory_order_acquire);
    const bool has_timeout = timeout_us > 0;
    const auto deadline = has_timeout
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us))
        : std::chrono::steady_clock::time_point{};

    unsigned int total_read = 0;
    for (;;) {
        int remaining_us = 0;
        if (has_timeout) {
            const auto rem = std::chrono::duration_cast<std::chrono::microseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (rem <= 0)
                return total_read > 0 ? static_cast<int>(total_read) : SCE_NET_ERROR_EWOULDBLOCK;
            remaining_us = static_cast<int>(rem);
        }

        const int ready = wait_ready(true, remaining_us, SCE_NET_SOCKET_ABORT_FLAG_RCV_PRESERVATION);
        if (ready <= 0)
            return total_read > 0 ? static_cast<int>(total_read) : ready;

        int call_flags = posix_flags;
#ifndef _WIN32
        call_flags = (call_flags & ~MSG_WAITALL) | MSG_DONTWAIT;
#endif
        char *dst = reinterpret_cast<char *>(buf) + total_read;
        const unsigned int rem_len = len - total_read;
        int res = 0;
        if (from == nullptr) {
            res = recv(sock, dst, rem_len, call_flags);
        } else {
            sockaddr addr{};
            socklen_t addrlen = (fromlen && *fromlen <= sizeof(addr)) ? static_cast<socklen_t>(*fromlen) : sizeof(addr);
            res = recvfrom(sock, dst, rem_len, call_flags, &addr, &addrlen);
            if (res >= 0 && fromlen && *fromlen <= sizeof(addr))
                *fromlen = static_cast<unsigned int>(addrlen);
            if (res > 0)
                convertPosixSockaddrToSce(&addr, from);
        }

        if (res < 0) {
#ifdef _WIN32
            const int err = WSAGetLastError();
            const bool would_block = (err == WSAEWOULDBLOCK);
            const bool intr = (err == WSAEINTR);
#else
            const int err = errno;
            const bool would_block = (err == EAGAIN || err == EWOULDBLOCK);
            const bool intr = (err == EINTR);
#endif
            if (is_closed.load(std::memory_order_acquire))
                return SCE_NET_ERROR_EBADF;
            if (abort_pending(is_aborted))
                return SCE_NET_ERROR_EINTR;
            if (would_block || intr)
                continue;
            return total_read > 0 ? static_cast<int>(total_read) : translate_return_value(res);
        }

        if (waitall && res > 0) {
            total_read += static_cast<unsigned int>(res);
            if (total_read < len)
                continue;
            return static_cast<int>(total_read);
        }

        return total_read > 0 ? static_cast<int>(total_read + res) : res;
    }
}

int PosixSocket::send_packet(const void *msg, unsigned int len, int flags, const SceNetSockaddr *to, unsigned int tolen) {
    if (should_abort(abort_flags.load(std::memory_order_acquire), SCE_NET_SOCKET_ABORT_FLAG_SND_PRESERVATION))
        return SCE_NET_ERROR_EINTR;

    InFlightGuard guard(*this);
    if (!guard.active || sock == invalid_socket)
        return SCE_NET_ERROR_EBADF;

    const bool nonblocking = (sockopt_so_nbio.load(std::memory_order_acquire) != 0) || ((flags & SCE_NET_MSG_DONTWAIT) != 0);
    const auto posix_flags = convertSceFlagsToPosix(sce_type, flags);

    if (nonblocking) {
        int res = 0;
#ifdef _WIN32
        if (flags & SCE_NET_MSG_DONTWAIT) {
            res = socket_is_ready(sock, false);
            if (res <= 0)
                return res;
        }
#endif
        if (to == nullptr) {
            res = send(sock, reinterpret_cast<const char *>(msg), len, posix_flags);
        } else {
            sockaddr addr{};
            convertSceSockaddrToPosix(to, &addr);
            res = sendto(sock, reinterpret_cast<const char *>(msg), len, posix_flags, &addr, tolen);
        }

        if (is_closed.load(std::memory_order_acquire))
            return SCE_NET_ERROR_EBADF;
        if (abort_pending(is_aborted))
            return SCE_NET_ERROR_EINTR;

        return translate_return_value(res);
    }

    // A blocking stream send returns once everything is sent, but the host call
    // below doesn't block: it takes what fits in the socket's buffer.
    const bool is_stream = (sce_type == SCE_NET_SOCK_STREAM) || (sce_type == SCE_NET_SOCK_STREAM_P2P);
    const int timeout_us = sockopt_so_sndtimeo_us.load(std::memory_order_acquire);
    const bool has_timeout = timeout_us > 0;
    const auto deadline = has_timeout
        ? (std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us))
        : std::chrono::steady_clock::time_point{};

    unsigned int total_sent = 0;
    for (;;) {
        int remaining_us = 0;
        if (has_timeout) {
            const auto rem = std::chrono::duration_cast<std::chrono::microseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (rem <= 0)
                return total_sent > 0 ? static_cast<int>(total_sent) : SCE_NET_ERROR_EWOULDBLOCK;
            remaining_us = static_cast<int>(rem);
        }

        const int ready = wait_ready(false, remaining_us, SCE_NET_SOCKET_ABORT_FLAG_SND_PRESERVATION);
        if (ready <= 0)
            return total_sent > 0 ? static_cast<int>(total_sent) : ready;

        int call_flags = posix_flags;
#ifndef _WIN32
        call_flags |= MSG_DONTWAIT;
#endif
        const char *src = reinterpret_cast<const char *>(msg) + total_sent;
        const unsigned int rem_len = len - total_sent;
        int res = 0;
        if (to == nullptr) {
            res = send(sock, src, rem_len, call_flags);
        } else {
            sockaddr addr{};
            convertSceSockaddrToPosix(to, &addr);
            res = sendto(sock, src, rem_len, call_flags, &addr, tolen);
        }

        if (res < 0) {
#ifdef _WIN32
            const int err = WSAGetLastError();
            const bool would_block = (err == WSAEWOULDBLOCK);
            const bool intr = (err == WSAEINTR);
#else
            const int err = errno;
            const bool would_block = (err == EAGAIN || err == EWOULDBLOCK);
            const bool intr = (err == EINTR);
#endif
            if (is_closed.load(std::memory_order_acquire))
                return SCE_NET_ERROR_EBADF;
            if (abort_pending(is_aborted))
                return SCE_NET_ERROR_EINTR;
            if (would_block || intr)
                continue;
            return total_sent > 0 ? static_cast<int>(total_sent) : translate_return_value(res);
        }

        total_sent += static_cast<unsigned int>(res);
        if (is_stream && res > 0 && total_sent < len)
            continue;
        return static_cast<int>(total_sent);
    }
}
