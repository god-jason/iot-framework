/*
 * gateway.c - 采集网关主入口（全局单例，无 ctx）
 *
 * 负责：配置目录/上报参数、启停与状态查询、加载器回调注册。
 * JSON / config 二进制解析由 app 层通过 loader callback 提供。
 */

#include "gateway.h"

#include "ros.h"
#include "strings.h"

#include <string.h>

/* ============================== 单例状态 ============================== */

static char     s_dir[GATEWAY_PATH_MAX];
static uint32_t s_report_period_ms;
static uint8_t  s_report_max_points;
static bool     s_inited;
static bool     s_loaded;

const char *gateway_dir(void)
{
    return s_dir;
}

uint32_t gateway_report_period_ms(void)
{
    return s_report_period_ms;
}

void gateway_set_report_period(uint32_t ms)
{
    if (ms >= 1000U) {
        s_report_period_ms = ms;
    }
}

uint8_t gateway_report_max_points(void)
{
    return s_report_max_points;
}

void gateway_set_report_max_points(uint8_t n)
{
    if (n > 0U && n <= 100U) {
        s_report_max_points = n;
    }
}

bool gateway_loaded(void)
{
    return s_loaded;
}

/* ============================== Loader 状态 ============================== */

/* 把 gateway_config_t 里的 loader/user 抄进单例（init 之后 cfg 可以释放） */
static gateway_links_loader_fn   s_links_loader;
static void                     *s_links_user;
static gateway_devices_loader_fn s_devices_loader;
static void                     *s_devices_user;
static gateway_model_loader_fn   s_model_loader;
static void                     *s_model_user;

/* ============================== 生命周期 ============================== */

static int gateway_init_impl(const gateway_config_t *cfg)
{
    const char *dir = (cfg != NULL) ? cfg->dir : NULL;

    gateway_master_reset();
    gateway_model_reset();
    str_copy(s_dir, sizeof(s_dir),
             (dir != NULL && dir[0] != '\0') ? dir : GATEWAY_DEFAULT_DIR);
    s_report_period_ms = GATEWAY_DEFAULT_REPORT;
    s_report_max_points = GATEWAY_REPORT_MAX_POINTS;
    s_loaded = false;
    s_inited = true;

    /* 抄 loader（cfg 用完可释放） */
    if (cfg != NULL) {
        s_links_loader   = cfg->links_loader;
        s_links_user     = cfg->links_user;
        s_devices_loader = cfg->devices_loader;
        s_devices_user   = cfg->devices_user;
        s_model_loader   = cfg->model_loader;
        s_model_user     = cfg->model_user;
    } else {
        s_links_loader = NULL;
        s_devices_loader = NULL;
        s_model_loader = NULL;
        s_links_user = s_devices_user = s_model_user = NULL;
    }

    gateway_uplink_attach();
    return GATEWAY_OK;
}

int gateway_init(const gateway_config_t *cfg)
{
    return gateway_init_impl(cfg);
}

/* 依次调 loader：links -> devices -> model（逐台绑定） */
static int gateway_load_impl(void)
{
    uint32_t i;
    bool model_missing = false;

    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    gateway_master_reset();
    gateway_model_reset();

    /* 1) 连接/主站表 */
    if (s_links_loader != NULL) {
        int rc = s_links_loader(s_links_user);

        if (rc != GATEWAY_OK) {
            return (rc < 0) ? rc : GATEWAY_ERR_LIMIT;
        }
    }

    /* 2) 设备表 */
    if (s_devices_loader != NULL) {
        int rc = s_devices_loader(s_devices_user);

        if (rc != GATEWAY_OK) {
            return (rc < 0) ? rc : GATEWAY_ERR_LIMIT;
        }
    }

    /* 3) 物模型：按 pid 逐台绑定（pid 转十进制字符串作 key，同产品共用一份） */
    if (s_model_loader != NULL) {
        for (i = 0U; i < gateway_master_count(); i++) {
            gateway_master_t *m = gateway_master_at(i);
            uint32_t k;

            if (m == NULL) {
                continue;
            }
            for (k = 0U; k < vec_size(&m->devs); k++) {
                gateway_dev_t *dev = (gateway_dev_t *)vec_at(&m->devs, k);
                gateway_model_t *model;
                char key[8];

                if (dev == NULL || dev->base.pid == 0U) {
                    continue;
                }
                (void)str_printf(key, sizeof(key), "%u", (unsigned)dev->base.pid);
                model = gateway_model_find(key);
                if (model == NULL) {
                    model = s_model_loader(key, s_model_user);
                }
                if (model != NULL) {
                    (void)gateway_dev_bind(dev, model);
                } else {
                    model_missing = true;
                }
            }
        }
    }
    s_loaded = true;
    return model_missing ? GATEWAY_ERR_MODEL : GATEWAY_OK;
}

int gateway_load(void)
{
    return gateway_load_impl();
}

/* ============================== 启停 ============================== */

static int gateway_start_impl(void)
{
    int rc;

    if (!s_loaded) {
        rc = gateway_load();
        if (rc != GATEWAY_OK && rc != GATEWAY_ERR_MODEL) {
            return rc;
        }
    }
    if (gateway_master_open_all() != GATEWAY_OK) {
        return GATEWAY_ERR_BUS;
    }
    gateway_uplink_attach();
    return gateway_poll_task_start();
}

int gateway_start(void)
{
    return gateway_start_impl();
}

/*
 * 停止采集：先让采集任务退出，再关闭各主站链路。
 */
void gateway_stop(void)
{
    gateway_poll_task_stop();
    gateway_master_close_all();
}

static int gateway_task_start_impl(void)
{
    return gateway_start();
}

int gateway_task_start(void)
{
    return gateway_task_start_impl();
}

void gateway_task_stop(void)
{
    gateway_stop();
}

/* ============================== 便捷封装 ============================== */

static int gateway_poll_once_impl(const char *dev_id)
{
    return gateway_poll_run(dev_id);
}

int gateway_poll_once(const char *dev_id)
{
    return gateway_poll_once_impl(dev_id);
}

static int gateway_report_impl(bool force)
{
    return gateway_uplink_report(force);
}

int gateway_report(bool force)
{
    return gateway_report_impl(force);
}

static void gateway_mark_dirty_impl(const char *dev_id, bool force)
{
    gateway_poll_mark_dirty(dev_id, force);
}

void gateway_mark_dirty(const char *dev_id, bool force)
{
    gateway_mark_dirty_impl(dev_id, force);
}

const gateway_dev_t *gateway_find_dev(const char *id)
{
    return gateway_dev_find(id);
}

uint8_t gateway_online_count(void)
{
    return gateway_dev_online_count();
}

static int gateway_status_impl(char *buf, uint32_t cap)
{
    return gateway_poll_status(buf, cap);
}

int gateway_status(char *buf, uint32_t cap)
{
    return gateway_status_impl(buf, cap);
}
