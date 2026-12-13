# FKV - 多分区滚动日志键值存储

面向 MCU 的**小数据键值存储**：`字符串 key → 一段小数据`，用于保存配置、标定参数、
运行计数等场景。所有更新都是追加写，不原地覆盖；N 个分区（默认 2，最多 4）按顺序
轮转使用，写满时把有效数据搬到下一分区，旧分区保留一代后才会被擦除。

> 不是通用文件系统：没有目录树、没有文件名、不支持任意长度的大文件。
> 需要文件/目录语义请用 `src/storage/mfs`。

## 1. 设计来源

| 参考 | 借鉴点 |
|---|---|
| [boot_meta.c](../../src/platforms/stm32/bootloader/boot_meta.c) | 分区状态记录 + CRC 校验 + 追加历史 |
| [config.c](../config/config.c) | 分区轮转、记录追加、**Commit 最后写** |

相比 `config`：从"只保存一份结构体"扩展到"多键独立更新"，并增加了
写满后的**有效数据搬迁**（相当于整分区 GC）；分区数可配（2~4），
分区越多单次回收搬的数据越少、旧数据保留越久。

## 2. 存储布局

```
介质分区（fkv_blockdev_t.total_size，N = cfg.region_count）
┌──────────────────────────────┐  <- start_addr（分区 0）
│ 分区 0（region_size）         │
│   0x00: SUPER 32B（最后写入） │
│   0x20: 记录 1                │
│         记录 2 ...            │
│         0xFF ...（空尾）      │
├──────────────────────────────┤  <- start_addr + region_size（分区 1）
│ 分区 1（region_size）         │
│   与分区 0 结构完全相同       │
├──────────────────────────────┤
│ ...（最多 4 个分区）          │
└──────────────────────────────┘
```

- `region_size = floor(total_size / region_count / erase_size) * erase_size`
- 要求 `total_size >= region_count * erase_size`，且 `region_size >= 512`
- 分区首尾相接：第 i 个分区起始 = `start_addr + i * region_size`
- 只有 `SUPER` 已提交的分区才可用；所有已提交分区中取 `generation` 最大的一个

### 2.1 SUPER（32B，位于分区起始）

| 字段 | 长度 | 说明 |
|---|---|---|
| magic | 4 | `'F','K','V','S'`（"FKVS"） |
| version | 2 | `FKV_VERSION` |
| hdr_size | 2 | 固定 32 |
| generation | 4 | 分区代次，越大越新 |
| data_start | 4 | 记录区起始（=32） |
| record_count | 4 | 提交时记录数 |
| live_bytes | 4 | 有效 value 字节数（诊断） |
| rsv | 4 | 保留 |
| crc32 | 4 | 前 28B 的 CRC32 |

SUPER 是分区的**提交点**：压缩时先复制全部有效记录，最后才写 SUPER。
掉电发生在写 SUPER 之前，该分区不会被挂载选中。

### 2.2 记录（Header 20B + Key + Padding + Payload + Padding + Commit 4B）

| 字段 | 长度 | 说明 |
|---|---|---|
| magic | 4 | `'F','K','V','R'`（"FKVR"） |
| version | 2 | `FKV_VERSION` |
| key_len | 2 | Key 字节数（1 ~ `FKV_KEY_MAX`=128） |
| payload_len | 2 | Payload 字节数（0 ~ max_value） |
| flags | 1 | bit0 = 墓碑（删除） |
| rsv | 1 | 保留 |
| sequence | 4 | 全局递增序号，越大越新 |
| crc32 | 4 | Header（本字段按 0）+ Key + Payload 的 CRC32 |

Key 紧跟 Header，按 `key_len` 原样存储，**不保存结尾 `'\0'`**，最大 128 字节。
Header/Key/Payload 各自扩展到 4B 对齐，填充字节统一写 **0**（不是擦除态 0xFF）。

```
+--------+--------+---------+---------+---------+----------+
| Header | Key    | Padding | Payload | Padding | Commit   |
| 20B    | KeyLen | 0..3B   | Len B   | 0..3B   | 4B       |
+--------+--------+---------+---------+---------+----------+
```

写入顺序（单条记录掉电安全）：

1. 写 Header + Key + Payload；
2. 回读 Header，并从介质重算 Key + Payload CRC 复核；
3. 最后写 Commit 4B —— 没有 Commit 的记录一律忽略。

## 3. 读、写、删除与压缩

| 操作 | 行为 |
|---|---|
| `fkv_put` | 追加一条记录（同 key 旧记录自动失效） |
| `fkv_get` / `fkv_size` | 扫描日志，取同 key 中 `sequence` 最大者 |
| `fkv_del` | 追加一条墓碑记录（length = 0，flags bit0 = 1） |
| `fkv_foreach` | 扫描出每个 key 的最新存活记录，逐条回调 |
| 写满 | 自动触发分区切换（压缩）；也可 `fkv_gc` 手动触发 |

压缩（分区切换）流程，分区索引按 `(active + 1) % region_count` 轮转：

```
1) 扫描活动区 -> 建立“每个 key 的最新记录”表（静态 32 槽）
2) 擦除下一个分区（轮转序上最旧，其内容只会更旧）
3) 第二遍扫描，把最新且未删除的记录按原序号复制到新分区
4) 写 SUPER（generation + 1）           <-- 新分区此刻才提交
5) 内存状态切到新分区；旧分区保留为上一代数据，
   直到下一轮压缩成为目标区时才被擦除
```

任意一步掉电都能恢复到某一完整分区：新分区没有 SUPER 就继续用旧分区。
分区数 > 2 时至少保留两个已提交分区，新区出现坏块仍可回退到上一代。

## 4. API 速览

初始化与生命周期：

```c
int fkv_init(fkv_t *kv, const fkv_blockdev_t *dev, const fkv_config_t *cfg);
int fkv_format(fkv_t *kv);      // 擦除全部分区并写 SUPER（代次 1）
int fkv_mount(fkv_t *kv);       // 选更大代次的已提交分区
int fkv_unmount(fkv_t *kv);
int fkv_sync(fkv_t *kv);
int fkv_check(fkv_t *kv);       // 全量校验 CRC（慢，建议诊断时调用）
int fkv_statfs(fkv_t *kv, fkv_statfs_t *stat);
int fkv_gc(fkv_t *kv);          // 手动压缩
```

键值操作：

```c
int fkv_put(fkv_t *kv, const char *key, const void *value, uint32_t len);
int fkv_get(fkv_t *kv, const char *key, void *buf, uint32_t cap, uint32_t *len);
int fkv_size(fkv_t *kv, const char *key, uint32_t *len);
int fkv_exists(fkv_t *kv, const char *key);   // 1=存在，0=不存在，负值=错误
int fkv_del(fkv_t *kv, const char *key);
int fkv_foreach(fkv_t *kv, fkv_visit_cb cb, void *ctx);
const char *fkv_strerror(int error);
```

### 4.1 使用示例

```c
#include "fkv.h"

#define KEY_WIFI_SSID   "wifi.ssid"
#define KEY_WIFI_PASS   "wifi.pass"
#define KEY_BOOT_COUNT  "boot.count"

static uint8_t s_work[128];       /* 工作缓冲：>= cfg.max_value */
static fkv_t  s_kv;

/* 由 app 适配层实现：内部 Flash 或 W25Q */
extern int board_flash_read(void *ctx, uint32_t addr, void *buf, uint32_t size);
extern int board_flash_program(void *ctx, uint32_t addr, const void *buf, uint32_t size);
extern int board_flash_erase(void *ctx, uint32_t addr, uint32_t size);

int board_kv_init(void)
{
    fkv_blockdev_t dev = {
        .read = board_flash_read,
        .program = board_flash_program,
        .erase = board_flash_erase,
        .sync = NULL,
        .ctx = NULL,
        .start_addr = 0x08004000u,     /* 分区起始（F407VE 的 KV A 区） */
        .total_size = 48u * 1024u,     /* 三个 16KB 扇区（A/B/C） */
        .erase_size = 16u * 1024u,     /* F4 最小擦除单位 */
        .program_size = 4u,            /* F4 字编程 */
    };
    fkv_config_t cfg = {
        .workbuf = s_work,
        .workbuf_size = sizeof(s_work),
        .max_value = 96u,              /* 单条数据上限 */
        .region_count = 3u,            /* 分区数：A/B/C 轮转 */
    };

    if (fkv_init(&s_kv, &dev, &cfg) != FKV_OK) {
        return -1;
    }
    if (fkv_mount(&s_kv) == FKV_ERR_FORMAT) {
        if (fkv_format(&s_kv) != FKV_OK) {
            return -1;
        }
    }
    return 0;
}

void save_wifi(const char *ssid, const char *pass)
{
    fkv_put(&s_kv, KEY_WIFI_SSID, ssid, (uint32_t)strlen(ssid));
    fkv_put(&s_kv, KEY_WIFI_PASS, pass, (uint32_t)strlen(pass));
}

int load_ssid(char *out, uint32_t cap)
{
    uint32_t len = 0;

    if (fkv_get(&s_kv, KEY_WIFI_SSID, out, cap, &len) != FKV_OK) {
        return -1;
    }
    out[len] = '\0';
    return (int)len;
}
```

遍历：

```c
static int dump_one(void *ctx, const char *key, const void *value, uint32_t len)
{
    printf("key=%s len=%u\n", key, len);
    return 0;             /* 非 0 可提前结束遍历 */
}

fkv_foreach(&s_kv, dump_one, NULL);
```

## 5. 约束与注意事项

1. **键数量上限**：压缩需要静态槽位表，默认 `FKV_MAX_KEYS = 32`
   （可在编译选项或头文件覆盖）。超过后写入仍可继续，但压缩返回
   `FKV_ERR_NOSPC`；删除部分键后可恢复。
2. **单条长度上限**：`FKV_VALUE_MAX = 1024`，实际由 `cfg.max_value` 收紧；
   `cfg.workbuf` 必须不小于 `max_value`。
3. **`fkv_get` 的 `buf` 可以为 NULL**：只查询存在性；`cap` 不足返回
   `FKV_ERR_NOMEM`，但 `*len` 仍会写入实际长度。
4. **fkv 自身不加锁**：并发访问由调用方负责（本工程在 src/config 用
   ROS 互斥量保护）。`fkv_foreach` 回调执行期间静态槽位表与工作缓冲仍在使用，
   回调内不要调用其它 `fkv_*`，需要写回时先收集到本地数组。
5. **容量语义**：`fkv_statfs` 的 `used_bytes` 是活动区已追加字节数，
   包含尚未压缩的旧记录；`free_bytes` 到 0 前会自动压缩。
6. **只读模式**：`cfg.readonly = 1` 时禁止 put/del/format/gc，只允许读。
7. **`fkv_check` 会读取整个分区数据**（校验每条记录 CRC），
   上电挂载只做结构与 Commit 快速扫描，不做全量 CRC。
8. **键为字符串**（落盘按实际长度保存，最大 128 字节），建议用宏统一
   命名（如 `"wifi.ssid"`），升级时不要随意改名，否则旧记录会成为孤立数据。
9. **魔术字**（定义见 `fkv_internal.h` 的 `FKV_MAGIC4`）：
   `FKVS`（分区 SUPER）、`FKVR`（记录头）、`FKVC`（提交标记）。
   格式不兼容时会返回 `FKV_ERR_FORMAT`（按未格式化处理）。
10. **分区数**：`cfg.region_count` 取 2~`FKV_MAX_REGIONS`（=4），
   0/1 或超限按 2/4 处理；`total_size` 必须不小于 `region_count * erase_size`。
   分区越多：单次回收要搬的数据越少、旧数据保留越久（可回退），
   但格式化时要擦的分区也越多，且 `fkv_statfs` 的 `total_blocks` 随之变化。

## 6. 资源占用

ARM Cortex-M4（`-Os`）实测：

| 项目 | 大小 |
|---|---|
| 代码（fkv.c + fkv_log.c + fkv_store.c） | 约 3.9 KB Flash |
| 键槽表（`FKV_MAX_KEYS` = 32） | 640 B `.bss`（组件内静态） |
| `fkv_t` 实例 | 108 B（调用者静态分配，含 4 个分区基址） |
| 工作缓冲 | `>= cfg.max_value`（调用者提供） |
| 栈占用 | 无递归、无大局部数组（最大局部缓冲为 32B 的 CRC 分块） |

## 7. 接入真实 Flash

只需实现 `fkv_blockdev_t` 的三个回调：

| 回调 | 要求 |
|---|---|
| `read` | 任意地址/长度读取，返回 0 成功 |
| `program` | 只能 1→0；目标必须已擦除；可跨页由驱动自行处理 |
| `erase` | `addr`/`size` 必须按 `erase_size` 对齐 |

参数建议：

| 介质 | `erase_size` | `program_size` |
|---|---|---|
| STM32F4 内部 Flash | 16 KB（最小扇区） | 4 |
| STM32F1 内部 Flash | 1 KB | 4 |
| W25Qxx（SPI NOR） | 4 KB | 1 |

内部 Flash 注意：F4 扇区最小 16KB，两区需 32KB、三区需 48KB；且执行 Flash
擦写时代码不能运行在同一 Bank 上（按芯片手册处理）。

## 8. 测试

组件自带主机测试 [fkv_test.c](fkv_test.c)，用 RAM 模拟 Flash
（编程只能 1→0、按扇区擦除），覆盖：

- 未格式化挂载
- 格式化、读写、覆盖、缓冲不足、超长拒绝
- 删除与墓碑
- 掉电半条记录（Header 已写、Commit 未写）
- 写满多轮滚动切换 + 数据校验
- 手动压缩、遍历
- 只读挂载

```bash
xmake build app-test && xmake run app-test
```

也可直接用主机编译器单独做语法检查（组件不依赖平台层）：

```bash
gcc -std=c99 -fsyntax-only src/storage/fkv/fkv*.c -Isrc/storage/fkv -Isrc/common/common
```
