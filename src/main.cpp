// main：进程入口（对应 Redis server.c 中的 main()）
#include "anet.h"

#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>

#include "aof.h"
#include "server.h"
#include "version.h"

using namespace mredis;

static void sigShutdownHandler(int) { server.shutdown_asap = 1; }

static void usage() {
    std::fprintf(stderr, "Usage: mini-redis-server [--<config-name> <value>]...\n");
    std::fprintf(stderr, "Example: mini-redis-server --port 6380 --hz 20\n");
}

int main(int argc, char** argv) {
    initServerConfig();
    // 命令行参数与 CONFIG SET 共用同一张配置表
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--help") || !std::strcmp(argv[i], "-h")) {
            usage();
            return 0;
        }
        if (!std::strcmp(argv[i], "--version") || !std::strcmp(argv[i], "-v")) {
            std::printf("mini-redis %s\n", version());
            return 0;
        }
        if (std::strncmp(argv[i], "--", 2) != 0 || i + 1 >= argc) {
            usage();
            return 1;
        }
        standardConfig* cfg = lookupConfig(argv[i] + 2);
        std::string err;
        if (!cfg || configSetValue(cfg, argv[i + 1], err) != C_OK) {
            std::fprintf(stderr, "Bad directive or value: %s %s %s\n", argv[i], argv[i + 1], err.c_str());
            return 1;
        }
        i++;
    }
    initServer();
    loadDataFromDisk();
    if (openAppendOnlyFileOnStartup() != C_OK) return 1;
    if (listenToPort() != C_OK) return 1;
    aeCreateFileEvent(server.el, server.ipfd, AE_READABLE, acceptTcpHandler, nullptr);
    aeCreateTimeEvent(server.el, 1, serverCron, nullptr, nullptr);
    aeSetBeforeSleepProc(server.el, beforeSleep);
    std::signal(SIGINT, sigShutdownHandler);
    std::signal(SIGTERM, sigShutdownHandler);
    serverLog(LL_NOTICE, "mini-redis %s started, port %d", version(), server.port);
    aeMain(server.el);
    return 0;
}
