/*
 * fkv_test.c - 多分区滚动键值存储测试
 *
 * 用 RAM 模拟 Flash（编程只能 1→0、擦除按扇区），覆盖：
 *   空设备、格式化、读写覆盖、删除/墓碑、掉电半条记录、写满轮转、
 *   多分区（4 区）轮转、只读、遍历。
 */

#include "test.h"
#include "fkv_internal.h"

#define T_ERASE     1024u                       /* 单扇区大小 */
#define T_SECTORS   4u                          /* 模拟介质扇区数（覆盖最大分区数） */
#define T_TOTAL     (T_ERASE * T_SECTORS)

static uint8_t s_flash[T_TOTAL];
static uint32_t s_erase_count;
static fkv_t s_kv;
static uint8_t s_work[128];

/* ============================== RAM Flash ============================== */

/*
 * 模拟 Flash 读取。
 * 返回：0 成功；越界返回 -1。
 */
static int t_read(void *ctx, uint32_t addr, void *buf, uint32_t size)
{
    (void)ctx;
    if (addr > T_TOTAL || size > T_TOTAL - addr) {
        return -1;
    }
    memcpy(buf, &s_flash[addr], size);
    return 0;
}

/*
 * 模拟 Flash 编程：按位与实现“只能 1→0”。
 * 返回：0 成功；越界返回 -1。
 * 说明：故意不先擦除，若上层重复写同一区域会得到错误数据，从而暴露逻辑问题。
 */
static int t_program(void *ctx, uint32_t addr, const void *buf, uint32_t size)
{
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t i;

    (void)ctx;
    if (addr > T_TOTAL || size > T_TOTAL - addr) {
        return -1;
    }
    for (i = 0U; i < size; i++) {
        s_flash[addr + i] &= src[i];       /* Flash：编程只能把 1 变成 0 */
    }
    return 0;
}

/*
 * 模拟按扇区擦除：地址/长度必须扇区对齐，擦除后填 0xFF。
 * 返回：0 成功；未对齐或越界返回 -1；同时累计擦除次数供轮转断言。
 */
static int t_erase(void *ctx, uint32_t addr, uint32_t size)
{
    (void)ctx;
    if (size != T_ERASE || (addr % T_ERASE) != 0U ||
        addr > T_TOTAL || size > T_TOTAL - addr) {
        return -1;
    }
    memset(&s_flash[addr], 0xFF, size);
    s_erase_count++;
    return 0;
}

/* ============================== 辅助 ============================== */

static const fkv_blockdev_t s_dev = {
    .read = t_read,
    .program = t_program,
    .erase = t_erase,
    .sync = NULL,
    .ctx = NULL,
    .start_addr = 0U,
    .total_size = T_ERASE * 2u,
    .erase_size = T_ERASE,
    .program_size = 1U
};

static const fkv_config_t s_cfg = {
    .workbuf = s_work,
    .workbuf_size = sizeof(s_work),
    .max_value = 64U,
    .region_count = 2U,
    .readonly = 0U
};

/* 4 分区配置：整个模拟介质等分为 4 个扇区区 */
static const fkv_blockdev_t s_dev4 = {
    .read = t_read,
    .program = t_program,
    .erase = t_erase,
    .sync = NULL,
    .ctx = NULL,
    .start_addr = 0U,
    .total_size = T_TOTAL,
    .erase_size = T_ERASE,
    .program_size = 1U
};

static const fkv_config_t s_cfg4 = {
    .workbuf = s_work,
    .workbuf_size = sizeof(s_work),
    .max_value = 64U,
    .region_count = 4U,
    .readonly = 0U
};

/* 重置模拟介质与 fkv 对象，模拟掉电后重新上电。 */
static void kv_reset(void)
{
    memset(s_flash, 0xFF, sizeof(s_flash));
    s_erase_count = 0U;
    memset(&s_kv, 0, sizeof(s_kv));
}

/*
 * 以指定只读标志初始化 fkv。
 * 参数：readonly 非 0 表示只读挂载。
 * 返回：fkv_init 的结果。
 * 说明：每次初始化前清零 s_kv，模拟重新打开设备。
 */
static int kv_open(uint8_t readonly)
{
    fkv_config_t cfg = s_cfg;

    cfg.readonly = readonly;
    memset(&s_kv, 0, sizeof(s_kv));
    return fkv_init(&s_kv, &s_dev, &cfg);
}

/* 以指定块设备/配置初始化（只读标志可覆盖），用于多分区用例 */
static int kv_open_cfg(const fkv_blockdev_t *dev, const fkv_config_t *cfg,
                       uint8_t readonly)
{
    fkv_config_t c = *cfg;

    c.readonly = readonly;
    memset(&s_kv, 0, sizeof(s_kv));
    return fkv_init(&s_kv, dev, &c);
}

/*
 * 打开设备后格式化并挂载，得到可读写的新卷。
 * 返回：任一步失败返回对应错误码，全部成功返回 FKV_OK。
 */
static int kv_format_open(void)
{
    int rc = kv_open(0U);

    if (rc != FKV_OK) {
        return rc;
    }
    rc = fkv_format(&s_kv);
    if (rc != FKV_OK) {
        return rc;
    }
    return fkv_mount(&s_kv);
}

/* 读取并比较；返回 FKV_OK 表示一致 */
static int expect_value(const char *key, const void *want, uint32_t len)
{
    uint8_t buf[64];
    uint32_t got = 0U;
    int rc = fkv_get(&s_kv, key, buf, sizeof(buf), &got);

    if (rc != FKV_OK || got != len || memcmp(buf, want, len) != 0) {
        return -1;
    }
    return FKV_OK;
}

/* 遍历回调：统计存活键数量，并确认两个期望的键都出现 */
typedef struct {
    uint32_t count;
    uint32_t bytes;
    uint8_t saw_a;
    uint8_t saw_b;
} visit_ctx_t;

/*
 * foreach 遍历回调：统计存活键数量与总字节数，
 * 并标记是否看到期望的 k10/k30。
 * 返回：0 继续遍历。
 */
static int visit_cb(void *ctx, const char *key, const void *value, uint32_t len)
{
    visit_ctx_t *v = (visit_ctx_t *)ctx;

    (void)value;
    v->count++;
    v->bytes += len;
    if (strcmp(key, "k10") == 0) {
        v->saw_a = 1U;
    }
    if (strcmp(key, "k30") == 0) {
        v->saw_b = 1U;
    }
    return 0;
}

/* ============================== 测试 ============================== */

/*
 * 多分区 KV 综合用例。
 * 覆盖：未格式化、格式化、读写覆盖、缓冲不足/超长、墓碑删除、掉电半条记录、
 *       写满轮转、手动 GC 与遍历、只读挂载。
 * 关键断言：未挂载时写入返回 FKV_ERR_STATE；掉电半条记录不可见且该区标记待压缩；
 *           轮转后 generation 增长且每个 key 读到最后一次写入；只读写/删/格式化
 *           统一返回 FKV_ERR_READONLY。
 */
void ut_fkv(void)
{
    uint8_t val[16];
    uint32_t len = 0U;
    uint32_t i;

    tf_begin("fkv/未格式化");
    kv_reset();
    TF_CHECK_INT(kv_open(0U), FKV_OK);
    TF_CHECK_INT(fkv_mount(&s_kv), FKV_ERR_FORMAT);
    TF_CHECK_INT(fkv_put(&s_kv, "k1", "x", 1U), FKV_ERR_STATE);
    tf_end();

    tf_begin("fkv/格式化与读写");
    kv_reset();
    TF_CHECK_INT(kv_format_open(), FKV_OK);
    {
        fkv_statfs_t st;

        TF_CHECK_INT(fkv_statfs(&s_kv, &st), FKV_OK);
        TF_CHECK_INT(st.total_bytes, T_ERASE - FKV_SUPER_SIZE);
        TF_CHECK_INT(st.free_bytes, T_ERASE - FKV_SUPER_SIZE);
        TF_CHECK_INT(st.total_blocks, 2U);
    }
    TF_CHECK_INT(fkv_put(&s_kv, "k1", "abc", 3U), FKV_OK);
    TF_CHECK_INT(expect_value("k1", "abc", 3U), FKV_OK);
    TF_CHECK_INT(fkv_size(&s_kv, "k1", &len), FKV_OK);
    TF_CHECK_INT(len, 3U);
    TF_CHECK_INT(fkv_exists(&s_kv, "k1"), 1);

    /* 覆盖写：读取返回最新值 */
    TF_CHECK_INT(fkv_put(&s_kv, "k1", "xy", 2U), FKV_OK);
    TF_CHECK_INT(expect_value("k1", "xy", 2U), FKV_OK);

    /* 不存在 / 缓冲不足 / 超长 */
    TF_CHECK_INT(fkv_get(&s_kv, "k2", NULL, 0U, &len), FKV_ERR_NOENT);
    TF_CHECK_INT(fkv_exists(&s_kv, "k2"), 0);
    TF_CHECK_INT(fkv_get(&s_kv, "k1", val, 1U, &len), FKV_ERR_NOMEM);
    TF_CHECK_INT(len, 2U);
    {
        uint8_t big[80];

        memset(big, 0x5A, sizeof(big));
        TF_CHECK_INT(fkv_put(&s_kv, "k3", big, sizeof(big)), FKV_ERR_INVAL);
    }
    TF_CHECK_INT(fkv_check(&s_kv), FKV_OK);
    tf_end();

    tf_begin("fkv/删除与墓碑");
    TF_CHECK_INT(fkv_del(&s_kv, "k1"), FKV_OK);
    TF_CHECK_INT(fkv_exists(&s_kv, "k1"), 0);
    TF_CHECK_INT(fkv_get(&s_kv, "k1", NULL, 0U, NULL), FKV_ERR_NOENT);
    TF_CHECK_INT(fkv_del(&s_kv, "k1"), FKV_ERR_NOENT);
    TF_CHECK_INT(fkv_put(&s_kv, "k1", "new", 3U), FKV_OK);
    TF_CHECK_INT(expect_value("k1", "new", 3U), FKV_OK);
    tf_end();

    tf_begin("fkv/掉电未提交记录");
    kv_reset();
    TF_CHECK_INT(kv_format_open(), FKV_OK);
    TF_CHECK_INT(fkv_put(&s_kv, "k7", "hello", 5U), FKV_OK);
    {
        /* 在日志尾部伪造“Header+Key+Payload 已写、Commit 未写”的半成品 */
        fkv_rec_hdr_t hdr;
        uint32_t addr = s_kv.region_base[s_kv.active] + s_kv.write_off;

        memset(&hdr, 0, sizeof(hdr));
        hdr.magic = FKV_REC_MAGIC;
        hdr.version = FKV_VERSION;
        hdr.key_len = 2U;
        hdr.payload_len = 5U;
        hdr.sequence = 999U;
        hdr.flags = 0U;
        TF_CHECK_INT(t_program(NULL, addr, &hdr, sizeof(hdr)), 0);
        TF_CHECK_INT(t_program(NULL, addr + FKV_REC_HDR_SIZE, "k7", 2U), 0);
        TF_CHECK_INT(t_program(NULL, addr + fkv_payload_off(&s_kv, 2U),
                               "world", 5U), 0);
    }

    /* 重新上电：半成品不可见，旧值仍可读；该区被标记为需要压缩 */
    TF_CHECK_INT(kv_open(0U), FKV_OK);
    TF_CHECK_INT(fkv_mount(&s_kv), FKV_OK);
    TF_CHECK_INT(expect_value("k7", "hello", 5U), FKV_OK);
    TF_CHECK_INT(s_kv.write_off, T_ERASE);
    {
        uint32_t before = s_erase_count;

        TF_CHECK_INT(fkv_put(&s_kv, "k7", "world", 5U), FKV_OK);
        TF_CHECK(s_erase_count > before);       /* 触发滚动压缩 */
        TF_CHECK_INT(expect_value("k7", "world", 5U), FKV_OK);
    }
    tf_end();

    tf_begin("fkv/写满轮转");
    kv_reset();
    TF_CHECK_INT(kv_format_open(), FKV_OK);
    {
        static const char *const keys[6] = {
            "k0", "k1", "k2", "k3", "k4", "k5"
        };
        uint32_t seq_no;

        for (seq_no = 0U; seq_no < 80U; seq_no++) {
            uint8_t buf[8];

            memset(buf, 0, sizeof(buf));
            buf[0] = (uint8_t)seq_no;
            buf[1] = (uint8_t)(seq_no >> 8);
            TF_CHECK_INT(fkv_put(&s_kv, keys[seq_no % 6U], buf, sizeof(buf)),
                         FKV_OK);
        }
        TF_CHECK(s_kv.generation > 1U);
        TF_CHECK(s_erase_count >= 3U);
        for (i = 0U; i < 6U; i++) {
            uint8_t buf[8];
            uint32_t last = 0U;
            uint32_t j;

            for (j = 0U; j < 80U; j++) {
                if ((j % 6U) == i) {
                    last = j;               /* 每个 key 的最后一次写入 */
                }
            }
            memset(buf, 0, sizeof(buf));
            buf[0] = (uint8_t)last;
            buf[1] = (uint8_t)(last >> 8);
            TF_CHECK_INT(expect_value(keys[i], buf, sizeof(buf)), FKV_OK);
        }
        TF_CHECK_INT(fkv_check(&s_kv), FKV_OK);
    }
    tf_end();

    tf_begin("fkv/手动压缩与遍历");
    kv_reset();
    TF_CHECK_INT(kv_format_open(), FKV_OK);
    TF_CHECK_INT(fkv_put(&s_kv, "k10", "aaa", 3U), FKV_OK);
    TF_CHECK_INT(fkv_put(&s_kv, "k20", "bb", 2U), FKV_OK);
    TF_CHECK_INT(fkv_put(&s_kv, "k30", "c", 1U), FKV_OK);
    TF_CHECK_INT(fkv_del(&s_kv, "k20"), FKV_OK);
    {
        uint32_t gen = s_kv.generation;
        uint32_t before = s_erase_count;
        visit_ctx_t v;

        TF_CHECK_INT(fkv_gc(&s_kv), FKV_OK);
        TF_CHECK_INT(s_kv.generation, gen + 1U);
        TF_CHECK(s_erase_count > before);
        TF_CHECK_INT(expect_value("k10", "aaa", 3U), FKV_OK);
        TF_CHECK_INT(expect_value("k30", "c", 1U), FKV_OK);
        TF_CHECK_INT(fkv_exists(&s_kv, "k20"), 0);

        /* 遍历：只剩 k10 与 k30 两个存活键 */
        memset(&v, 0, sizeof(v));
        TF_CHECK_INT(fkv_foreach(&s_kv, visit_cb, &v), FKV_OK);
        TF_CHECK_INT(v.count, 2U);
        TF_CHECK_INT(v.saw_a, 1U);
        TF_CHECK_INT(v.saw_b, 1U);
        TF_CHECK_INT(v.bytes, 4U);
    }
    tf_end();

    tf_begin("fkv/只读挂载");
    TF_CHECK_INT(kv_open(1U), FKV_OK);
    TF_CHECK_INT(fkv_mount(&s_kv), FKV_OK);
    TF_CHECK_INT(fkv_put(&s_kv, "k10", "zzz", 3U), FKV_ERR_READONLY);
    TF_CHECK_INT(fkv_del(&s_kv, "k10"), FKV_ERR_READONLY);
    TF_CHECK_INT(fkv_format(&s_kv), FKV_ERR_READONLY);
    TF_CHECK_INT(expect_value("k10", "aaa", 3U), FKV_OK);
    TF_CHECK_INT(fkv_check(&s_kv), FKV_OK);
    tf_end();

    tf_begin("fkv/四分区分区轮转");
    kv_reset();
    TF_CHECK_INT(kv_open_cfg(&s_dev4, &s_cfg4, 0U), FKV_OK);
    TF_CHECK_INT(s_kv.region_count, 4U);
    TF_CHECK_INT(fkv_format(&s_kv), FKV_OK);
    TF_CHECK_INT(fkv_mount(&s_kv), FKV_OK);
    {
        fkv_statfs_t st;

        TF_CHECK_INT(fkv_statfs(&s_kv, &st), FKV_OK);
        TF_CHECK_INT(st.block_size, T_ERASE);
        TF_CHECK_INT(st.total_blocks, 4U);
        TF_CHECK_INT(st.used_blocks, 1U);
    }
    {
        uint8_t prev = s_kv.active;
        uint32_t roll = 0U;

        for (i = 0U; i < 200U; i++) {
            uint8_t buf[8];

            memset(buf, 0, sizeof(buf));
            buf[0] = (uint8_t)i;
            buf[1] = (uint8_t)(i >> 8);
            TF_CHECK_INT(fkv_put(&s_kv, "r0", buf, sizeof(buf)), FKV_OK);
            if (s_kv.active != prev) {
                /* 分区必须严格按 0→1→2→3→0 轮转 */
                TF_CHECK_INT(s_kv.active, (uint8_t)((prev + 1U) % 4U));
                prev = s_kv.active;
                roll++;
            }
        }
        TF_CHECK(roll >= 4U);                   /* 4 个分区都轮到过 */
        TF_CHECK_INT(s_kv.generation, roll + 1U);
    }
    /* 重新上电：仍取代次最大的分区，数据不丢 */
    TF_CHECK_INT(kv_open_cfg(&s_dev4, &s_cfg4, 0U), FKV_OK);
    TF_CHECK_INT(fkv_mount(&s_kv), FKV_OK);
    TF_CHECK_INT(fkv_check(&s_kv), FKV_OK);
    {
        uint8_t want[8];

        memset(want, 0, sizeof(want));
        want[0] = (uint8_t)199U;
        want[1] = (uint8_t)(199U >> 8);
        TF_CHECK_INT(expect_value("r0", want, sizeof(want)), FKV_OK);
    }
    tf_end();
}
