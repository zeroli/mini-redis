// 命令级测试辅助：用伪客户端（fd=-1）直接执行命令，并把回复解码为 RespValue
#pragma once
#include <initializer_list>
#include <set>
#include <string>
#include <vector>

#include "server.h"

namespace mredis {

inline void ensureServerInit() {
    static bool inited = false;
    if (!inited) {
        initServerConfig();
        server.verbosity = LL_WARNING + 1;  // 测试中静默日志
        initServer();
        inited = true;
    }
}

struct FakeClient {
    client* c;
    FakeClient() {
        ensureServerInit();
        c = createClient(-1);
        selectDb(c, 0);
    }
    ~FakeClient() { freeClient(c); }

    // 执行一条命令，返回解码后的回复
    RespValue run(std::initializer_list<std::string> args) { return run(std::vector<std::string>(args)); }
    RespValue run(const std::vector<std::string>& args) {
        std::vector<robj*> argv;
        for (auto& a : args) argv.push_back(createStringObject(a.data(), a.size()));
        sdsclear(c->reply);
        c->sentlen = 0;
        processCommandArgs(c, argv);
        RespValue v;
        respDecodeReply(c->reply, sdslen(c->reply), v);
        return v;
    }
    // 便捷：返回字符串形式（bulk/status/error 的文本，整数转字符串，nil 为 "(nil)"）
    std::string str(std::initializer_list<std::string> args) { return toStr(run(args)); }
    static std::string toStr(const RespValue& v) {
        if (v.isNull) return "(nil)";
        if (v.type == ':') return std::to_string(v.integer);
        if (v.type == '*') {
            std::string s = "[";
            for (size_t i = 0; i < v.elems.size(); i++) s += (i ? "," : "") + toStr(v.elems[i]);
            return s + "]";
        }
        return v.str;
    }
};

// 每个测试开始时清空所有数据库
inline void flushAll() {
    ensureServerInit();
    emptyData(-1);
}

}  // namespace mredis
