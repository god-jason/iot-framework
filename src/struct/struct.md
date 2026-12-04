# struct.h 使用说明（结构体 ↔ JSON 直接互转）

`struct.h` 提供 C 结构体与 JSON 文本之间的双向转换，不经过 `var_t`/cJSON 中间树：

- 解析：单遍递归下降，按 JSON key 匹配字段表，直接写入结构体；
  普通字段**不分配堆内存**（变长数组 `vec` 字段按需扩容，属于例外）；
- 序列化：按字段表顺序直接写出紧凑 JSON；
- 支持标量、定长字符串、嵌套结构体、定长数组、变长标量数组（`vec_t`）、
  变长结构体数组（`vec_t`）、定长结构体数组；
- 同一份数据每次输出字段顺序固定，便于比对 / 缓存。

提供两种使用方式：

| 方式 | 适用场景 |
|---|---|
| 描述表（`st_field_t[]` + `ST_DESC`） | 任意结构体，可自由组合嵌套/数组 |
| `STRUCT_DEFINE` X 宏 | 配置类结构体，字段声明与默认值在同一张表 |

---

## 一、快速开始

### 1.1 描述表方式

```c
#include "struct.h"

typedef struct { int32_t x, y; } point_t;

static const st_field_t point_fields[] = {
    STF_I32(point_t, x),
    STF_I32(point_t, y),
};
static const st_desc_t point_desc = ST_DESC(point_t, point_fields);

typedef struct {
    bool     ok;
    char     name[16];
    point_t  pos;
    uint16_t freqs[4];
    point_t  pts[2];
} cfg_t;

static const st_field_t cfg_fields[] = {
    STF_BOOL(cfg_t, ok),
    STF_STR(cfg_t, name),
    STF_OBJ(cfg_t, pos, &point_desc),
    STF_ARR(cfg_t, freqs, VAR_UINT16),
    STF_ARR_OBJ(cfg_t, pts, &point_desc),
};
static const st_desc_t cfg_desc = ST_DESC(cfg_t, cfg_fields);

void demo(void)
{
    cfg_t c;
    char out[256];

    memset(&c, 0, sizeof(c));
    struct_json_from_text(&cfg_desc, &c, "{\"ok\":true,\"pos\":{\"x\":1}}", 0U);
    if (struct_json_to_buf(&cfg_desc, &c, out, sizeof(out)) >= 0) {
        /* out 中为紧凑 JSON */
    }
}
```

### 1.2 STRUCT_DEFINE 方式

```c
#define DEV_FIELDS(X) \
    X(int32,  id, 0) \
    X(bool,   enabled, true) \
    X(string, name, "device", 32)

STRUCT_DEFINE(dev_t, DEV_FIELDS)

void demo(void)
{
    dev_t d;
    char *json;

    STRUCT_DEFAULTS(dev_t, &d);                 /* 按默认值初始化 */
    d.id = 7;

    json = STRUCT_TO_JSON(dev_t, &d);           /* ros_mem 分配，需释放 */
    if (json != NULL) {
        STRUCT_FROM_JSON(dev_t, &d, json, NULL, 0U);
        var_free_json(json);
    }
}
```

`STRUCT_DEFINE(dev_t, DEV_FIELDS)` 会生成：

- `typedef struct dev_t { ... } dev_t;`
- `dev_t_defaults(dev_t *s)`：按字段表填默认值
- `dev_t_to_var(const dev_t *, var_t *)`：转成 `VAR_OBJECT`
- `dev_t_from_var(const var_t *, dev_t *)`：从 `VAR_OBJECT` 读取，缺失字段回默认值
- `dev_t_desc(void)`：返回直连描述表
- `dev_t_free(dev_t *)`：释放 `vec` 等动态字段（递归处理嵌套/数组）
- `dev_t_to_json(const void *)`：序列化为 `ros_mem` 分配的字符串
- `dev_t_from_json(void *, const char *, char *, uint32_t)`：先填默认值再解析
  （`buf/cap` 仅为兼容旧接口保留，不使用）

---

## 二、描述表详解

### 2.1 数据结构

```c
typedef struct st_field {
    const char          *name;      /* JSON key */
    var_e                type;      /* 字段类型 */
    var_e                elem_type; /* VAR_ARRAY 元素类型；其它为 VAR_NONE */
    uint16_t             offset;    /* offsetof(parent, member) */
    uint16_t             count;     /* VAR_ARRAY 元素个数（定长） */
    uint16_t             elem_size; /* VAR_STRING 容量 / 数组元素步长 */
    uint16_t             flags;     /* ST_FIELD_VEC 等字段标志 */
    const struct st_desc *child;    /* 子描述表（手工描述表用） */
    const struct st_desc *(*child_fn)(void); /* 子表访问器（STRUCT_DEFINE 用） */
} st_field_t;

typedef struct st_desc {
    const st_field_t *fields;
    uint16_t          count;        /* 字段个数 */
    uint16_t          size;         /* sizeof(struct) */
} st_desc_t;

/* 字段标志：VAR_ARRAY 存储在 vec_t 中（变长数组，解析时按需分配） */
#define ST_FIELD_VEC   0x0001U
```

字段类型直接复用 `var_e`：
`VAR_BOOL`、`VAR_INT8..VAR_UINT64`、`VAR_FLOAT32/VAR_FLOAT64`、`VAR_STRING`、`VAR_ARRAY`、`VAR_OBJECT`。

`child` 与 `child_fn` 二选一：

- 手工描述表用 `child` 指向静态子表（如 `&s_point_desc`）；
- `STRUCT_DEFINE` 生成类型用 `child_fn` 存子表访问函数
  （静态初始化不能调用函数，只能保存函数指针）。

### 2.2 字段宏

| 宏 | 用途 |
|---|---|
| `STF_BOOL(T, m)` / `STF_I8` / `STF_U8` / `STF_I16` / `STF_U16` / `STF_I32` / `STF_U32` / `STF_I64` / `STF_U64` / `STF_F32` / `STF_F64` | 标量字段 |
| `STF_STR(T, m)` | 定长字符串（`char m[N]`），容量自动取 `sizeof(m)` |
| `STF_OBJ(T, m, &child_desc)` | 嵌套结构体 |
| `STF_ARR(T, m, elem_type)` | 定长标量数组；若 `elem_type == VAR_STRING` 则为字符串数组 `char m[n][cap]` |
| `STF_ARR_OBJ(T, m, &child_desc)` | 结构体数组 |
| `STF_VEC(T, m, elem_type)` | 变长标量数组，成员为 `vec_t` |
| `STF_VEC_OBJ(T, m, &child_desc)` | 变长结构体数组，成员为 `vec_t` |
| `ST_DESC(T, fields)` | 由字段数组生成 `st_desc_t` 常量 |

数组个数由 `sizeof(m)/sizeof(m[0])` 自动推导，不需要手写。

### 2.3 转换接口

```c
/* JSON -> 结构体（顶层必须是 object）；len == 0 时按 strlen 处理 */
int struct_json_from_text(const st_desc_t *desc, void *obj,
                          const char *text, uint32_t len);

/* 带选项版本；flags 见 ST_F_TRUNCATE_STR */
int struct_json_from_text_ex(const st_desc_t *desc, void *obj,
                             const char *text, uint32_t len, uint32_t flags);

/* 结构体 -> JSON（写缓冲区）；cap 含结尾 '\0'，返回写入字节数 */
int struct_json_to_buf(const st_desc_t *desc, const void *obj,
                       char *buf, uint32_t cap);

/* 结构体 -> JSON（ros_mem 分配，失败返回 NULL，用 var_free_json 释放） */
char *struct_json_to_text(const st_desc_t *desc, const void *obj);

/* 结构体 -> JSON（直接写 stream） */
int struct_json_to_stream(const st_desc_t *desc, const void *obj, stream_t *out);
```

解析选项：

| flags | 含义 |
|---|---|
| `0` | 默认；字符串超长返回 `ST_ERR_RANGE` |
| `ST_F_TRUNCATE_STR` | 字符串超长时按容量截断 |

### 2.4 手工描述表中的变长字段

`vec` / `vec_obj` 字段同样可手工描述：

```c
typedef struct {
    vec_t samples;          /* 变长标量数组 */
    vec_t children;         /* 变长结构体数组 */
} bag_t;

static const st_field_t bag_fields[] = {
    STF_VEC(bag_t, samples, VAR_INT32),
    STF_VEC_OBJ(bag_t, children, &point_desc),
};
static const st_desc_t bag_desc = ST_DESC(bag_t, bag_fields);

bag_t b;
memset(&b, 0, sizeof(b));                  /* 使用前必须清零 */
struct_json_from_text(&bag_desc, &b, json, 0U);
/* ... 使用 ... */
vec_deinit(&b.samples);
vec_deinit(&b.children);                   /* 子结构体不含动态字段时直接 deinit */
```

手工描述表没有 `STRUCT_FREE`，需要调用方自行 `vec_deinit`；
若 `vec_obj` 元素内部还含 `vec`，需先逐元素释放再 `vec_deinit`。

---

## 三、STRUCT_DEFINE 详解

### 3.1 X 字段表

字段表使用 `X(type, member, ...)` 形式：

```c
#define CFG_FIELDS(X) \
    X(int32,   id, 0) \
    X(bool,    enabled, true) \
    X(float32, gain, 1.5f) \
    X(string,  name, "device", 32)
```

支持的类型：

| type | 写法 | 生成成员 |
|---|---|---|
| 标量 | `X(int32, id, 0)` | `int32_t id;` |
| 字符串 | `X(string, name, "device")` 或 `X(string, name, "device", 32)` | `char name[容量];`，省略容量时取默认字面量长度 |
| 嵌套结构体 | `X(obj, pos, geo_t)` | `geo_t pos;` |
| 标量数组 | `X(arr, freqs, uint16, 4)` | `uint16_t freqs[4];` |
| 字符串数组 | `X(arr_str, tags, 2, 8)` | `char tags[2][8];` |
| 结构体数组 | `X(arr_obj, pts, geo_t, 2)` | `geo_t pts[2];` |
| 变长数组 | `X(vec, samples, int32)` | `vec_t samples;` |
| 变长结构体数组 | `X(vec_obj, items, geo_t)` | `vec_t items;` |
| 枚举 | `X(enum, mode, &s_mode_enum)` | `int32_t mode;` |
| 枚举（窄存储） | `X(enum8, level, &s_level_enum)` | `int8_t level;` |
| 真实 C 枚举 | `X(enum_e, real, mode_e, &s_mode_enum)` | `mode_e real;` |
| 枚举定长数组 | `X(arr_enum, modes, 3, &s_mode_enum)` | `int32_t modes[3];` |
| 枚举变长数组 | `X(vec_enum, vmodes, &s_mode_enum)` | `vec_t vmodes;` |

数组元素类型标记支持：`bool`、`int8`、`uint8`、`int16`、`uint16`、`int32`、`uint32`、`int64`、`uint64`、`float32`、`float64`。

### 3.1.1 枚举字段

枚举在结构体里按整数存储，JSON 可以写名字或数字；名字表要求静态生命周期：

```c
static const st_enum_item_t s_mode_items[] = {
    { "off", 0 }, { "auto", 1 }, { "manual", 2 },
};
static const st_enum_t s_mode_enum = { s_mode_items, 3 };

typedef enum { MODE_OFF = 0, MODE_AUTO = 1, MODE_MANUAL = 2 } mode_e;

#define CFG_FIELDS(X) \
    X(enum,     mode,  &s_mode_enum) \
    X(enum8,    level, &s_mode_enum) \
    X(enum_e,   real,  mode_e, &s_mode_enum) \
    X(arr_enum, modes, 3, &s_mode_enum) \
    X(vec_enum, vmodes, &s_mode_enum)
STRUCT_DEFINE(cfg_t, CFG_FIELDS)
```

- JSON 输入：`"mode": "auto"` 或 `"mode": 1` 都接受；未知名字按字段宽度写入最大值（无符号 `0xFF/0xFFFF/0xFFFFFFFF`，有符号 `0x7F/0x7FFF/0x7FFFFFFF`），数字字符串如 `"2"` 按整数解析。
- JSON 输出：表中存在的值输出名字，未定义的值回退输出数字。
- 手工描述表可用 `STF_ENUM_I8/I16/I32/U8/U16/U32`、`STF_ARR_ENUM`、`STF_VEC_ENUM`。
- 名字表是静态表，`var_t` 里仍是整数（`STRUCT_TO_VAR` 输出数字）。
- 默认启用 `ST_ENABLE_ENUM=1`；f103cb 也保持启用。若确有空间压力可在编译选项定义
  `ST_ENABLE_ENUM=0`，枚举按普通整数处理。

### 3.2 复杂字段

子类型必须先用 `STRUCT_DEFINE` 定义（这样父类型才能拿到其默认值表与描述表）：

```c
#define GEO_FIELDS(X) \
    X(int32, x, 0) \
    X(int32, y, 0)
STRUCT_DEFINE(geo_t, GEO_FIELDS)

#define ROBOT_CFG(X) \
    X(int32,   id, 1) \
    X(obj,     pos, geo_t) \
    X(arr,     freqs, uint16, 4) \
    X(arr_str,  tags, 2, 8) \
    X(arr_obj, pts, geo_t, 2) \
    X(vec,     samples, int32) \
    X(vec_obj, trail, geo_t)
STRUCT_DEFINE(robot_cfg_t, ROBOT_CFG)
```

复杂字段默认值：

- `arr`：全部元素清零；
- `arr_str`：每一项置为空串；
- `vec` / `vec_obj`：空表（`vec_init`，不分配存储）；
- `obj` / `arr_obj`：递归调用子类型的默认值表。

变长数组 `vec` / `vec_obj` 的元素在解析 JSON 时按需扩容（`ros_mem`），
因此含这些字段的结构体使用完后必须调用 `STRUCT_FREE` 释放：

```c
robot_cfg_t cfg;
memset(&cfg, 0, sizeof(cfg));      /* 必须先清零，vec 才能安全初始化 */
STRUCT_DEFAULTS(robot_cfg_t, &cfg);
/* ... 使用 / 解析 ... */
STRUCT_FREE(robot_cfg_t, &cfg);    /* 释放 vec 存储；vec_obj 递归释放元素内的动态字段 */
```

### 3.3 入口宏

| 宏 | 作用 |
|---|---|
| `STRUCT_DEFAULTS(name, s)` | 按默认值填结构体 |
| `STRUCT_TO_VAR(name, s, v)` | 结构体 → `var_t`（对象） |
| `STRUCT_FROM_VAR(name, s, v)` | `var_t` → 结构体（缺失字段回默认值） |
| `STRUCT_TO_JSON(name, s)` | 结构体 → `ros_mem` 分配的 JSON 字符串 |
| `STRUCT_FROM_JSON(name, s, text, buf, cap)` | JSON → 结构体（先回默认值再解析；`buf/cap` 已不使用） |
| `STRUCT_FREE(name, s)` | 释放 `vec` 等动态字段（可重复调用） |

`STRUCT_TO_JSON` 的返回值用 `var_free_json()` 释放；分配失败返回 `NULL`。

> `STRUCT_FROM_JSON` 与直接调用 `struct_json_from_text()` 的区别：
> 前者会先执行默认值填充，所以 JSON 中缺失的字段是默认值；
> 后者不填默认值，缺失字段保持调用前的内容。

---

## 四、解析与序列化语义

### 4.1 解析（JSON → 结构体）

- **顶层必须是 JSON object**，否则返回 `ST_ERR_TYPE`；
- `len == 0` 时按 `strlen(text)` 处理；解析成功后要求**整个输入被消费完**（允许首尾空白）；
- **未知字段**：递归跳过其值，不报错；
- **缺失字段**：保持结构体原有内容（`STRUCT_FROM_JSON` 场景下即默认值）；
- **`null`**：表示“不修改该字段”；
- **类型不匹配**：返回 `ST_ERR_TYPE`；
- **数值越界**：返回 `ST_ERR_RANGE`（如把 300 写进 `uint8`）；
- **整数字段接受字符串数值**：字段类型为整数、JSON 值是字符串时，会按整数文本解析
  （与网关地址解析一致）：`"123"`、`"-12"`、`"0x7B"`、`"H0012"`、`"I3"`；
  `H/I/C/D` 前缀只表示寄存器类型、解析时忽略，前缀后仍按十进制；
  十六进制不接受正负号；解析失败返回 `ST_ERR_TYPE`，超出字段宽度返回 `ST_ERR_RANGE`；
  浮点 / 布尔 / 字符串字段仍按原类型严格匹配；
- **字符串超长**：默认返回 `ST_ERR_RANGE`；带 `ST_F_TRUNCATE_STR` 时按容量截断；
  `STRUCT_DEFINE` 生成的 `_from_json` 默认启用截断；
- **数组元素多于容量（定长数组）**：跳过多余元素并返回 `ST_ERR_RANGE`；
- **数组元素少于容量（定长数组）**：未出现的元素保持原值；
- **变长数组 `vec`**：按 JSON 实际元素个数重建（先 `vec_deinit` 再 `vec_push`），
  元素仅支持标量类型；`null` 元素写入零值；
- **变长结构体数组 `vec_obj`**：按 JSON 实际元素个数重建，元素为子结构体；
  元素中未出现的字段为零值，`null` 元素为零值结构体；
- **嵌套深度**：超过 `ST_MAX_DEPTH`（默认 16）返回 `ST_ERR_DEPTH`；
- 出错时结构体**可能已被部分写入**，调用方按需回滚或重新初始化。

### 4.2 序列化（结构体 → JSON）

- 输出紧凑 JSON，无多余空白；字段顺序与描述表一致；
- 浮点最多 6 位小数，去除末尾 0；`NaN`/`Inf`/超大值输出 `null`；
- `struct_json_to_buf()` 容量不足返回 `ST_ERR_RANGE`；
- `struct_json_to_text()` 先计数再按精确容量分配一次内存；
- `struct_json_to_stream()` 由 `stream_write()` 决定是否分块写出。

### 4.3 返回码

| 返回码 | 含义 |
|---|---|
| `ST_OK` (0) | 成功 |
| `ST_ERR_PARAM` (-1) | 参数非法（空指针、描述表配置错误等） |
| `ST_ERR_PARSE` (-2) | JSON 语法错误 / 输入未完全消费 |
| `ST_ERR_TYPE` (-3) | JSON 类型与字段类型不匹配 |
| `ST_ERR_RANGE` (-4) | 数值越界、字符串超长、数组元素过多、输出缓冲不足 |
| `ST_ERR_DEPTH` (-5) | 嵌套超过 `ST_MAX_DEPTH` |
| `ST_ERR_IO` (-6) | 写 stream 失败 |

---

## 五、内存管理

- **普通字段解析不分配堆内存**，只写调用方提供的结构体；
- **`vec` / `vec_obj` 变长数组**元素由 `ros_mem` 分配（解析时按需扩容），使用完调用
  `STRUCT_FREE(name, s)` 释放；`STRUCT_FROM_VAR` 也会重建这些字段；
- `struct_json_to_text()` / `STRUCT_TO_JSON()` 返回 `ros_mem_malloc` 分配的字符串，
  使用完调用 `var_free_json()`（等价于 `ros_mem_free`）释放；
- `STRUCT_TO_VAR()` 生成的对象由 `var` 持有，用 `var_free()` 释放；
- 描述表与字段表应为 `static const`，生命周期贯穿程序运行期。

---

## 六、注意事项

1. **字段名必须唯一**：解析按 key 顺序查找，重名时只有第一个生效。
2. **描述表必须 `static const`**：`st_desc_t` 内部保存指向字段表的指针。
3. **X 宏的子类型顺序**：嵌套/结构体数组的子类型必须先定义（`_defaults`/`_desc` 需可见）。
4. **X 宏字段声明顺序**：结构体成员按 X 表顺序生成，数组个数会写进 C 声明，
   请保证同一字段的个数只写一次（`X(arr, m, T, n)` 的 `n` 同时用于声明与遍历）。
5. **字符串字段**：`char` 数组；写入时按容量截断（`STRUCT_DEFINE`）或报错。
6. **字段数、偏移量**：`count` 与 `offset` 为 `uint16_t`，适用于字段数较少、
   单结构体不超过 64KB 的场景。
7. **深层嵌套**：解析深度上限 `ST_MAX_DEPTH`（默认 16），可在编译时重定义。
8. **跨平台**：描述表用 `offsetof` 生成偏移，与编译器/对齐方式无关；
   但同一份 JSON 在不同平台解析时，需保证结构体布局各自有效（不跨平台传输内存镜像）。
9. **`vec` / `vec_obj` 使用约定**：
   - 结构体使用这些字段前必须先清零（`memset`）或调用过 `STRUCT_FREE`；
   - 同一结构体重复 `STRUCT_FROM_JSON` / `STRUCT_DEFAULTS` 前先 `STRUCT_FREE`，
     否则旧 `vec` 存储会失去引用；
   - `vec` 元素仅支持标量类型；结构体元素请用 `vec_obj`；
   - `vec_obj` 元素若还含 `vec`/`vec_obj`，`STRUCT_FREE` 会递归释放；
   - `vec` 内部元素个数为 `uint32_t`，与 JSON 数组长度一致。

---

## 七、完整示例：设备配置

```c
#include "struct.h"

#define GEO_FIELDS(X) \
    X(int32, x, 0) \
    X(int32, y, 0)
STRUCT_DEFINE(geo_t, GEO_FIELDS)

#define DEVICE_CFG(X) \
    X(uint32, magic, 0x44455631U) \
    X(string, device_id, "dev-0001", 32) \
    X(bool,   enabled, true) \
    X(uint16, port, 1883) \
    X(obj,    home, geo_t) \
    X(arr,    channels, uint8, 4) \
    X(arr_str, tags, 2, 16) \
    X(arr_obj, waypoints, geo_t, 3) \
    X(vec,    samples, int32)
STRUCT_DEFINE(device_cfg_t, DEVICE_CFG)

void example(void)
{
    device_cfg_t cfg;
    char *json;

    /* 默认值 -> 修改 -> 序列化（含 vec 字段，必须先清零） */
    memset(&cfg, 0, sizeof(cfg));
    STRUCT_DEFAULTS(device_cfg_t, &cfg);
    cfg.port = 8883;
    cfg.channels[0] = 1;
    cfg.home.x = 100;
    {
        int32_t s = 42;

        (void)vec_push(&cfg.samples, &s);
    }

    json = STRUCT_TO_JSON(device_cfg_t, &cfg);
    if (json != NULL) {
        /* 反序列化（缺失字段回默认值） */
        device_cfg_t in;

        memset(&in, 0, sizeof(in));
        if (STRUCT_FROM_JSON(device_cfg_t, &in, json, NULL, 0U)) {
            /* in 已按 JSON 填充 */
        }
        STRUCT_FREE(device_cfg_t, &in);
        var_free_json(json);
    }

    /* 与 var 互转 */
    var_t v;
    STRUCT_TO_VAR(device_cfg_t, &cfg, &v);
    STRUCT_FROM_VAR(device_cfg_t, &cfg, &v);
    var_free(&v);

    STRUCT_FREE(device_cfg_t, &cfg);
}
```

对应的 JSON 形如：

```json
{"magic":1145394737,"device_id":"dev-0001","enabled":true,"port":8883,
 "home":{"x":100,"y":0},"channels":[1,0,0,0],"tags":["",""],
 "waypoints":[{"x":0,"y":0},{"x":0,"y":0},{"x":0,"y":0}],"samples":[42]}
```

---

## 八、单元测试

| 文件 | 覆盖内容 |
|---|---|
| [struct_json_test.c](struct_json_test.c) | 描述表 API：全类型、嵌套、数组、vec、vec_obj、错误码、转义/Unicode、截断、流与文本输出 |
| [struct_test.c](struct_test.c) | `STRUCT_DEFINE`：字段声明、默认值、to_var/from_var、JSON 往返、复杂字段、`STRUCT_FREE` |
| [struct_flatten_test.c](struct_flatten_test.c) | 扁平化：长度计算、往返一致性、空变长字段、容量不足/截断错误 |

```bash
xmake b app-test
./build/windows/x64/release/app-test.exe
```

---

## 九、扁平化（struct_flatten）

[struct_flatten.h](struct_flatten.h) 把含 `vec` / `vec_obj` 的结构体编码为一段连续字节，
每个变长数组前写入 `uint16_t` 实际元素个数，便于持久化或定长报文传输。

### 9.1 编码格式

按描述表字段顺序、深度优先排列：

| 字段类型 | 编码 |
|---|---|
| 标量 | `type_size` 字节原始数据 |
| 字符串 | `elem_size` 字节（定长数组，含 `'\0'`） |
| `obj` | 递归编码子结构体 |
| 定长数组 `arr` | `count * 步长` 字节；元素为结构体时逐个递归 |
| 变长数组 `vec` | `uint16_t 个数` + `个数 * 元素步长` |
| 变长结构体数组 `vec_obj` | `uint16_t 个数` + 每个元素递归编码 |

编码使用**本机字节序**；元素个数上限 65535。

### 9.2 API

```c
/* 计算扁平化字节数 */
int struct_flatten_size(const st_desc_t *desc, const void *obj, uint32_t *size);

/* 扁平化；返回字节数或负错误码（容量不足为 ST_ERR_RANGE） */
int struct_flatten(const st_desc_t *desc, const void *obj,
                   void *buf, uint32_t cap);

/* 还原；必须精确消费 len 字节，否则 ST_ERR_PARSE */
int struct_unflatten(const st_desc_t *desc, void *obj,
                     const void *buf, uint32_t len);
```

### 9.3 示例

```c
uint32_t size;
uint8_t buf[256];
t_fx a, b;

struct_flatten_size(t_fx_desc(), &a, &size);        /* 需多少字节 */
struct_flatten(t_fx_desc(), &a, buf, sizeof(buf)); /* 编码 */

memset(&b, 0, sizeof(b));                           /* 还原前必须清零 */
struct_unflatten(t_fx_desc(), &b, buf, size);       /* 解码，vec 重新分配 */
STRUCT_FREE(t_fx, &b);                              /* 释放动态字段 */
```

注意：

- 源结构体的 `vec` 必须是有效状态；
- 目标结构体必须清零或已 `STRUCT_FREE`；
- 数据被截断、字段配置错误或尾部有多余字节均返回 `ST_ERR_PARSE`；
- 手工描述表同样支持，子表通过 `STF_OBJ` / `STF_ARR_OBJ` / `STF_VEC_OBJ` 提供。

### 9.4 映射到寄存器数组时的约束

如果希望把扁平化结果直接当作寄存器数组（如 Modbus 保持寄存器，按 `uint16` 地址访问），
建议遵守以下三点：

1. **结构尽可能简单**：以标量、定长字符串、定长数组为主，避免多层嵌套 `obj` 和过多的复合字段。
2. **`vec` / `vec_obj` 尽量只有一个**：多个变长字段会让各段的长度互相影响，偏移计算复杂。
3. **把 `vec` / `vec_obj` 放在结构体最后**。

原因是变长字段前面有 `uint16_t` 元素个数，元素数量随数据变化，会使其后所有字段的
偏移随之浮动；只有把唯一的变长字段放到末尾，前面字段的寄存器地址才是固定可寻址的，
变长部分自然落在寄存器区尾部。

> 提示：扁平化按字段原始字节拷贝，结构体的对齐填充也会被编码。跨设备/跨编译器
> 映射寄存器时，需确保两端结构体布局（字段顺序、类型宽度、对齐）一致。
