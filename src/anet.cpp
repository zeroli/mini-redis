#include "anet.h"

#include <cstdio>
#include <cstring>

#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace mredis {

static void anetSetError(char* err, const char* msg) {
    if (!err) return;
#ifdef _WIN32
    std::snprintf(err, ANET_ERR_LEN, "%s: winsock error %d", msg, WSAGetLastError());
#else
    std::snprintf(err, ANET_ERR_LEN, "%s: %s", msg, std::strerror(errno));
#endif
}

int anetInit() {
#ifdef _WIN32
    static bool inited = false;
    if (!inited) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return ANET_ERR;
        inited = true;
    }
#endif
    return ANET_OK;
}

void anetClose(int fd) {
#ifdef _WIN32
    closesocket((SOCKET)fd);
#else
    close(fd);
#endif
}

static int anetSetBlock(char* err, int fd, int non_block) {
#ifdef _WIN32
    u_long mode = non_block ? 1 : 0;
    if (ioctlsocket((SOCKET)fd, FIONBIO, &mode) != 0) {
        anetSetError(err, "ioctlsocket(FIONBIO)");
        return ANET_ERR;
    }
#else
    int flags = fcntl(fd, F_GETFL);
    if (flags == -1) {
        anetSetError(err, "fcntl(F_GETFL)");
        return ANET_ERR;
    }
    flags = non_block ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    if (fcntl(fd, F_SETFL, flags) == -1) {
        anetSetError(err, "fcntl(F_SETFL)");
        return ANET_ERR;
    }
#endif
    return ANET_OK;
}

int anetNonBlock(char* err, int fd) { return anetSetBlock(err, fd, 1); }
int anetBlock(char* err, int fd) { return anetSetBlock(err, fd, 0); }

int anetEnableTcpNoDelay(char* err, int fd) {
    int yes = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&yes, sizeof(yes)) == -1) {
        anetSetError(err, "setsockopt TCP_NODELAY");
        return ANET_ERR;
    }
    return ANET_OK;
}

int anetTcpServer(char* err, int port, const char* bindaddr, int backlog) {
    anetInit();
    int s = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        anetSetError(err, "socket");
        return ANET_ERR;
    }
    int yes = 1;
#ifndef _WIN32
    // Windows 上 SO_REUSEADDR 语义不同（允许抢占端口），因此只在 POSIX 上设置
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
#else
    (void)yes;
#endif
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bindaddr && inet_pton(AF_INET, bindaddr, &sa.sin_addr) != 1) {
        anetSetError(err, "invalid bind address");
        anetClose(s);
        return ANET_ERR;
    }
    if (bind(s, (sockaddr*)&sa, sizeof(sa)) == -1) {
        anetSetError(err, "bind");
        anetClose(s);
        return ANET_ERR;
    }
    if (listen(s, backlog) == -1) {
        anetSetError(err, "listen");
        anetClose(s);
        return ANET_ERR;
    }
    return s;
}

int anetTcpAccept(char* err, int serversock, char* ip, size_t iplen, int* port) {
    sockaddr_in sa{};
    socklen_t salen = sizeof(sa);
    int fd = (int)accept(serversock, (sockaddr*)&sa, &salen);
    if (fd < 0) {
        anetSetError(err, "accept");
        return ANET_ERR;
    }
    if (ip) inet_ntop(AF_INET, &sa.sin_addr, ip, (socklen_t)iplen);
    if (port) *port = ntohs(sa.sin_port);
    return fd;
}

int anetTcpConnect(char* err, const char* addr, int port) {
    anetInit();
    int s = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        anetSetError(err, "socket");
        return ANET_ERR;
    }
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    inet_pton(AF_INET, addr, &sa.sin_addr);
    if (connect(s, (sockaddr*)&sa, sizeof(sa)) == -1) {
        anetSetError(err, "connect");
        anetClose(s);
        return ANET_ERR;
    }
    return s;
}

int anetSockPort(int fd) {
    sockaddr_in sa{};
    socklen_t salen = sizeof(sa);
    if (getsockname(fd, (sockaddr*)&sa, &salen) == -1) return -1;
    return ntohs(sa.sin_port);
}

int anetRead(int fd, char* buf, int len) { return (int)recv(fd, buf, len, 0); }
int anetWrite(int fd, const char* buf, int len) { return (int)send(fd, buf, len, 0); }

bool anetWouldBlock() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

}  // namespace mredis
