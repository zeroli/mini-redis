// anet：对 socket API 的薄封装（对应 Redis anet.c），屏蔽 Windows(Winsock) 与 POSIX 的差异。
// 所有 fd 一律用 int 表示（Winsock 的 SOCKET 实际取值很小，可安全转换）。
#pragma once
#ifdef _WIN32
#ifndef FD_SETSIZE
#define FD_SETSIZE 1024  // Winsock 默认只有 64，必须在包含 winsock2.h 之前定义
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/select.h>
#endif
#include <cstddef>

namespace mredis {

#define ANET_OK 0
#define ANET_ERR -1
#define ANET_ERR_LEN 256

int anetInit();  // Windows 下调用 WSAStartup，其它平台为空操作
int anetTcpServer(char* err, int port, const char* bindaddr, int backlog);
int anetTcpAccept(char* err, int serversock, char* ip, size_t iplen, int* port);
int anetTcpConnect(char* err, const char* addr, int port);  // 阻塞连接，主要供测试使用
int anetNonBlock(char* err, int fd);
int anetBlock(char* err, int fd);
int anetEnableTcpNoDelay(char* err, int fd);
int anetSockPort(int fd);  // 获取本地监听端口（port=0 绑定随机端口时使用）
int anetRead(int fd, char* buf, int len);   // 返回 recv 结果
int anetWrite(int fd, const char* buf, int len);
void anetClose(int fd);
bool anetWouldBlock();  // 最近一次读写错误是否为 EAGAIN / WSAEWOULDBLOCK

}  // namespace mredis
