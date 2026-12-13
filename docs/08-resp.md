# 08 RESP 协议

RESP（REdis Serialization Protocol）是 Redis 客户端与服务器之间的文本+二进制安全协议。
设计目标：人类可读、解析极快（前缀长度，无需转义）、实现简单。

## 请求格式

客户端发送的命令总是一个 **bulk string 数组**：

```
*3\r\n          ← 3 个参数
$3\r\nSET\r\n    ← 长度 3 的字符串
$1\r\nk\r\n
$5\r\nv\r\nx!\r\n ← 长度前缀，所以值中可以包含 \r\n（二进制安全）
```

另有 **inline** 格式 `SET k v\r\n`，方便 `telnet` 手工调试。根据首字节是否为 `*` 区分。
inline 支持引号：`set "a b" 'c'`（对应 Redis 的 `sdssplitargs`）。

## 回复格式（RESP2）

| 前缀 | 类型 | 例子 |
|---|---|---|
| `+` | 简单字符串 | `+OK\r\n` |
| `-` | 错误 | `-ERR unknown command\r\n`、`-WRONGTYPE ...\r\n` |
| `:` | 整数 | `:1000\r\n` |
| `$` | bulk string | `$3\r\nfoo\r\n`，空值 `$-1\r\n` |
| `*` | 数组 | `*2\r\n$1\r\na\r\n:1\r\n`，空数组 `*-1\r\n` |

RESP3（`HELLO 3`）增加了 map/set/double/null 等类型，本项目只实现 RESP2。

## 可恢复的增量解析

TCP 是字节流：一条命令可能被拆成多次 `read()`，一次 `read()` 也可能包含多条命令（**pipeline**）。
因此解析器必须把状态保存在 client 上（Redis 中是 `c->multibulklen`、`c->bulklen`、`c->argv`）：

```
 multibulklen == 0 ──读 "*N\r\n"──► multibulklen = N
      ▲                               │
      │                        bulklen == -1 ──读 "$L\r\n"──► bulklen = L
      │                               │
      │                        数据够 L+2 字节? ──否──► 返回 INCOMPLETE（保留状态，等下次 read）
      │                               │是
      └──── multibulklen==0 ◄── 创建 argv[i]，multibulklen--，bulklen=-1
```

`qb_pos` 记录 querybuf 中已消费的位置。Redis 不会每解析一条命令就 memmove querybuf，
而是在一批命令处理完后统一 `sdsrange(querybuf, qb_pos, -1)`，第 10 步的网络层也是如此。

测试 `multibulk_byte_by_byte` 每次只追加一个字节，验证解析器可以在任何位置暂停/恢复。

## 安全限制

- inline 请求或长度行超过 64KB 仍没有换行 → 协议错误（防止恶意客户端撑爆内存）；
- 单个 bulk 最大 512MB；参数个数上限 1M。

## 回复编码 / 解码

`respAdd*` 系列函数把回复追加到 sds（第 10 步中就是 client 的输出缓冲）。
`respAddError` 会自动补 `ERR ` 前缀（除非消息以大写错误码开头，如 `WRONGTYPE`）并去掉换行。
`respDecodeReply` 是一个小型 RESP 回复解析器，用于单元测试校验命令输出。

## 测试

`tests/test_resp.cpp`：完整命令、逐字节到达、pipeline + inline + 引号、各种协议错误、回复编码与解码往返。
