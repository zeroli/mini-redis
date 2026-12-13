// aof：追加日志持久化（对应 Redis aof.c）
#pragma once
#include "server.h"

namespace mredis {

#define AOF_FSYNC_NO 0
#define AOF_FSYNC_EVERYSEC 1
#define AOF_FSYNC_ALWAYS 2

sds catAppendOnlyGenericCommand(sds dst, int argc, robj** argv);
void feedAppendOnlyFile(int dictid, robj** argv, int argc);
void propagate(int dbid, robj** argv, int argc);
void propagateDeletion(redisDb* db, robj* key);
void flushAppendOnlyFile(int force);
int loadAppendOnlyFile(const char* filename);
int rewriteAppendOnlyFile(const char* filename);
int startAppendOnly();
void stopAppendOnly();
int openAppendOnlyFileOnStartup();
std::string aofFullPath();
void aofCron();

void bgrewriteaofCommand(client* c);

}  // namespace mredis
