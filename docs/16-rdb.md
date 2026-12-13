# 第 16 步：RDB 快照持久化

## 目标
把内存中的全部数据序列化为一个紧凑的二进制文件，重启时加载。对应 Redis `rdb.c`、`rio.c`、`crc64.c`。

## 文件格式
```
52 45 44 49 53 30 30 31 31        "REDIS0011"  魔数 + 版本
FA <redis-ver> <0.1.0>            AUX 辅助字段（redis-ver / redis-bits / ctime）
FE 00                             SELECTDB 0
FB <dbsize> <expires-size>        RESIZEDB：提示加载方预先扩容哈希表
FC <8 字节小端毫秒时间>              EXPIRETIME_MS（可选，紧跟其后的键带过期时间）
<type> <key> <value>              键值对
...
FF                                EOF
<8 字节小端 CRC64>                  校验和（覆盖之前所有字节）
```

### 长度编码（`rdbSaveLen / rdbLoadLen`）
| 首字节高 2 位 | 含义 |
|---|---|
| `00` | 6 位长度（0~63），1 字节 |
| `01` | 14 位长度，2 字节 |
| `10` | `0x80` 后跟 4 字节大端 / `0x81` 后跟 8 字节大端 |
| `11` | 特殊编码：`C0/C1/C2` = int8/int16/int32 整数（小端），`C3` = LZF（本项目未实现）|

字符串 `"12345"` 会被存成 `C1 39 30`（3 字节）；但 `"007"` 不能，因为转回字符串不一致。

### 值类型
| 类型 | 值 | 内容 |
|---|---|---|
| STRING | 0 | 字符串 |
| LIST | 1 | 长度 + 每个元素（Redis 7 实际用 QUICKLIST_2 保存 listpack 节点） |
| SET | 2 | 长度 + 成员 |
| HASH | 4 | 长度 + field/value |
| ZSET_2 | 5 | 长度 + (member, 8 字节二进制 double)，从跳表尾部写 |
| SET_INTSET | 11 | intset 内存块原样写出 |
| HASH_LISTPACK / ZSET_LISTPACK / SET_LISTPACK | 16 / 17 / 20 | listpack 内存块原样写出 |

**关键优化**：紧凑编码的对象本身就是一块连续内存，保存时整块当字符串写出，加载时 `malloc + memcpy` 即可恢复，
无需逐个插入——这也是 Redis 重启速度快的原因之一。加载时校验 blob 头部记录的长度与实际长度一致。

## rio
`rio` 是 Redis 的 I/O 抽象（文件 / 内存缓冲 / socket 等后端），每次读写顺带更新 CRC64。本项目只实现文件后端。

## 保存流程
1. 写到 `<dbfilename>.tmp`；
2. fflush 后关闭，`rename` 为正式文件（POSIX rename 是原子替换；Windows 需先删除旧文件）；
3. `dirty = 0`，`lastsave = now`。

Redis 的 BGSAVE 会 `fork()` 子进程，借助写时复制拿到一致的内存快照，父进程继续服务。
Windows 没有 fork，本项目的 **BGSAVE 同步执行**，仅保持回复格式一致。

## 加载流程
启动时 `loadDataFromDisk()`；逐条读取操作码。已过期的键直接丢弃（主节点行为）。最后比较 CRC64，不一致拒绝加载；
保存的校验和为 0 表示保存方关闭了校验，跳过检查。

## 自动保存
`save "3600 1 300 100 60 10000"`（可 CONFIG SET，空字符串关闭）：serverCron 中只要满足任一
“距上次保存超过 N 秒且至少 M 次修改”就保存。`server.dirty` 由各写命令累加。关闭服务器时若配置了 save 规则会做最后一次快照。

## 命令
SAVE、BGSAVE、LASTSAVE、DEBUG RELOAD（保存 → 清空 → 加载，用于验证），INFO persistence。

## 测试
`tests/test_rdb.cpp`：CRC64 官方测试向量、长度/整数编码往返、所有类型与编码的 DEBUG RELOAD 往返、
过期键在加载时被丢弃、篡改字节后校验失败、save 配置解析。
