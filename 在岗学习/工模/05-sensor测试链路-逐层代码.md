# 工模 sensor 测试链路：逐层代码与细节

> 整理：2026-12-03
> 类型：在岗学习 / 工模 · 代码层拆解（配合 04 篇）
> 素材：一次逐层读码。**已脱敏**：厂商前缀、私有 so 名、机型名已替换成通用写法（`sensor_factory_test` / `SensorTest` / `em_sensor_main0` / `libemsensor.so` / `<model>`），其余保持原样
> 配套：[04-AT指令到sensor测试-八步调用链.md](04-AT指令到sensor测试-八步调用链.md)（先看那篇的八步表）

---

## 0. 这一篇解决什么

04 篇讲**顺序**，这一篇讲**每一层的代码长什么样、哪里容易踩坑**。

> 一句话：**这条链上所有"查表"都是线性数组遍历，所有"跨层"都是 函数指针 / HIDL 回调。**

---

## 一、全景（两个 so 各管一段）

| 段 | 所在 | 干什么 |
|---|---|---|
| **前半段** | atcid（C） | 收 AT → 查表 → 处理函数 |
| **中段** | `lib<..>sensortest.so` + `lib<..>hidlinf.so`（C++） | 把 C 的调用翻译成 HIDL 调用 |
| **后半段** | HIDL 服务 + `libemsensor.so`（C/C++） | 查"测试表" → 调具体测试 → 走 QMI 到 SEE/MCU |

```
atcid(cust_cmd_sensor.c)
   └─ sensor_factory_test()          ← lib*sensortest.so
        └─ SensorTest()              ← lib*hidlinf.so（HIDL 客户端）
             │ HIDL / Binder
             ▼
      SensorFactory::SensorTest()    ← HIDL 服务端
             └─ em_sensor_main0()    ← libemsensor.so
                  └─ entry->func()   ← 测试表
                       └─ QMI ──► SEE sensor
```

---

## 二、初始化：四个文件各管一段

| 文件 | 入口 | 干什么 |
|---|---|---|
| `atcid.c` | `int main()` | 进程入口 |
| `atcid_monitor.c` | `vcom_init()` → `vcom_thread()` → `vcom_monitor()` | 通道初始化与读循环 |
| `atcid_serial.c` | `dispatch_command()` | 分发（加锁那一层） |
| `atcid_cmd_dispatch.c` | `process_cmd_line()` | 查表 |

`process_cmd_line()` 会根据条件调用不同函数，去访问保存 AT 指令的 `cmd_item_t`（命令表项类型）。

---

## 三、命令表：一条命令的"身份证"

以 `AT+BKHWKJ`（距离传感器校准）为例，登记在
`cust_cmd_process_qcom_samsung.h` 的 `qcom_samsung_cmd_table[]`：

```c
static cmd_item_t qcom_samsung_cmd_table[] = {
#if defined(SENSOR_FACTORY_TEST)
    { "AT+BKZLJC",       AT_ACTION_OP | AT_SET_OP, gsensor_handler },
    { "AT+BK_SNS_GRA",   AT_ACTION_OP | AT_SET_OP, gsensor_handler },
    { "AT+BKZLP",        AT_ACTION_OP | AT_SET_OP, msensor_test_handler },
    { "AT+BKHWKJ",       AT_ACTION_OP | AT_SET_OP, ps_test_handler },        // ← 距离校准
    { "AT+BK_SNS_INF",   AT_ACTION_OP | AT_SET_OP, ps_check_cover_handler },
    { "AT+BK_IR_POLL_STATUS", AT_ACTION_OP | AT_SET_OP, hw_poll_status_handler },
    { "AT+BKGM",         AT_ACTION_OP | AT_SET_OP, als_test_handler },       // ← 光照
    { "AT+BK_SNS_LGT",   AT_ACTION_OP | AT_SET_OP, als_lightsensor_handler },
    { "AT+BK_SNS_LGT_UD",AT_ACTION_OP | AT_SET_OP, als_lightsensor_handler },// ← 屏下光感
    { "AT+BKHWKL_BACK",  AT_ACTION_OP | AT_SET_OP, ps_test_handler_back },   // ← 背面
    { "AT+BKTLY",        AT_ACTION_OP | AT_SET_OP, gyroscope_calibration_handler },
    { "AT+BK_SNS_CCT",   AT_ACTION_OP | AT_SET_OP, cct_test_handler },
    { "AT+BK_AUD_CTE",   AT_ACTION_OP | AT_SET_OP, ultrasound_test_handler },
    { "AT+BK_SNS_BAR",   AT_ACTION_OP | AT_SET_OP, barometer_function_handler },
    /* ... */
#endif
};
```

**读法**：

| 观察 | 含义 |
|---|---|
| 绝大多数是 `AT_ACTION_OP \| AT_SET_OP` | 都是"执行 + 带参数"型命令 |
| 多个命令共用一个 handler | `gsensor_handler` 管 3 条，`ps_test_handler` 管多条 → **handler 内部还要二次分叉** |
| `_BACK` 后缀 | 背面/副屏传感器，和正面是**同一套代码、不同表项** |
| 整表在 `#if` 里 | 没开 `SENSOR_FACTORY_TEST` 的机型，这些命令**不存在** |

---

## 四、分发：`process_cmd_line` 里的平台分支

```c
#if defined(FACTORY_PRODUCT_SOLUTION_QCOM) || defined(FACTORY_PRODUCT_SOLUTION_SAMSUNG)
    if (qcom_samsung_command_hdlr(line)) {
        return ATCI_TYPE;
    }
#endif
```

`qcom_samsung_command_hdlr()` 全文（37 行，结构就是"取头 → 遍历 → 命中即调"）：

```c
int qcom_samsung_command_hdlr(const char *line)
{
    int i, ret = -1;
    int table_size = 0;
    char cmd_head[MAX_AT_COMMAND_LEN + 1] = {0};

    ret = get_cmd_head(line, cmd_head, MAX_AT_COMMAND_LEN);   // 取 "=" 之前的头
    if (ret != 0) return 0;

    table_size = (sizeof(qcom_samsung_cmd_table) / sizeof(cmd_item_t));
    for (i = 0; i < table_size; i++) {
        if (strcmp(cmd_head, qcom_samsung_cmd_table[i].cmdName) == 0) {
            char response[MAX_AT_RESPONSE] = {0};
            char buffer[MAX_DATA_SIZE + 1] = {0};
            strncpy(buffer, line, MAX_AT_RESPONSE);

            ret = qcom_samsung_cmd_table[i].cmd_handle_func(buffer,
                    qcom_samsung_cmd_table[i].opType, response);

            if (ret != AT_NONE_OP) {
                writeDataToserialByResponseType(line, response, ret);
                if (qcom_samsung_cmd_table[i].callback_func && ret == AT_OK) {
                    qcom_samsung_cmd_table[i].callback_func(buffer);
                }
                return 1;
            }
            return 0;
        }
    }
    return 0;
}
```

**注意 `table_size` 的算法**：`sizeof(数组) / sizeof(元素类型)` —— 加表项不用改任何计数。

---

## 五、处理函数：`ps_test_handler`

定义在 `cust_cmd_sensor.c`，节选（原文件 ~1548 行起）：

```c
ATRESPONSE_t ps_test_handler(char *cmdline, ATOP_t opType, char *response)
{
    LOGEM(EM_LOG_DEBUG, "%s start\n", __FUNCTION__);
    ...
    if (!strcasecmp(cmdline, "AT+BKHWKJ=1")) {
        /* AT+BKHWKJ=1: 常规积分时间下校准 proximity，
           等价于工程模式 App 里的 "DoubleInfraredCaliHigh" */

        int  is_support = 0;
        bool is_dual_under_prox = false;

        sensor_test_result *p_test_res =
            (sensor_test_result *)malloc(sizeof(sensor_test_result));
        if (p_test_res == NULL) {
            LOGEM(EM_LOG_DEBUG, "malloc fail!");
            sprintf(response, "\"malloc fail\"");
            return AT_ERROR;                       // ← 必须判，见"细节 1"
        }
        memset(p_test_res, 0, sizeof(sensor_test_result));

        // 先问一句：这台机器是不是"屏下双距离"？
        is_support = sensor_factory_test(PS_CHECK_UNDERDISPLAY_DUAL, p_test_res, NULL, 0);
        if ((is_support == 0) && (p_test_res->success == 1) && (p_test_res->test_val[0] > 0)) {
            is_dual_under_prox = true;
            LOGEM(EM_LOG_DEBUG, "is_dual_under_prox:%d\n", is_dual_under_prox);
        }

        memset(p_test_res, 0, sizeof(sensor_test_result));

        // 再做真正的校准
        is_support = sensor_factory_test(PS_CALI_TEST, p_test_res, NULL, 0);
        int cali_type = 0;
        if (is_support != 0) {
            LOGEM(EM_LOG_DEBUG, "material mismatch!\n");   // ← 见"细节 2"
            free(p_test_res);
            sprintf(response, "\"material mismatch\"");
            return AT_ERROR;
        }

        show_sensor_test_result(p_test_res);
        LOGEM(EM_LOG_DEBUG, "p_test_res->success:%d\n", p_test_res->success);
        ...
    }
    ...
}
```

**这段代码的两个设计点**：

1. **先探测、再执行**：先用 `PS_CHECK_UNDERDISPLAY_DUAL` 问"是不是双距离"，再决定后面走哪条路。
2. **同一句 AT 可能已经"暗中"调了两次框架**：调试日志别只看一次调用。

---

## 六、框架层：`sensor_factory_test`

```c
int sensor_factory_test(sensor_test_type type, sensor_test_result *des,
                        const void *p_data, int len)
{
    int ret = -1;
    int32_t args[3] = {0};
    int max_index = 3, index;

    sensor_test_result *p_test_result =
        (sensor_test_result *)malloc(sizeof(sensor_test_result));
    sensor_system_init_after_boot();

    if (NULL == p_test_result) { ALOGE(...); return -1; }
    if (NULL == des)           { ALOGE(...); free(p_test_result); return -1; }

    memset(p_test_result, 0, sizeof(sensor_test_result));

    if (max_index > len) max_index = len;
    for (index = 0; index < max_index; index++) {
        args[index] = (int32_t)(((int *)p_data)[index]);     // 参数解包
    }

    ret = SensorTest(p_test_result, (int32_t)type, args[0], args[1], args[2]);

    memcpy(des, p_test_result, sizeof(sensor_test_result));  // 结果回填
    free(p_test_result);
    return ret;
}
```

**这层的职责只有两个**：**参数解包**（`int[]` → 3 个 `int32_t`）和**结果回填**（`memcpy`）。
真正的活全在 `SensorTest` 里。

---

## 七、HIDL 客户端：`SensorTest`

```cpp
extern "C" int32_t SensorTest(sensor_test_result *result, int32_t ID,
                              int32_t arg1, int32_t arg2, int32_t arg3)
{
    EM_SENSOR_LOG_DEBUG("...start ID 0x%x ...");

    char product_name[PROPERTY_VALUE_MAX] = {0};
    property_get("ro.<oem>.product.model", product_name, "");
    if (!strcmp(product_name, "<model>"))        // ← 见"细节 3"
        return 0;

    int32_t ret = -1;
    service_mutex.lock();
    if (mDeathRecipient == nullptr) mDeathRecipient = new DeathRecipient(service);
    if (service == nullptr) {
        service = ISensorFactory::getService();
        if (service != nullptr) service->linkToDeath(mDeathRecipient, 111);
    }
    service_mutex.unlock();

    SensorInitResult(result);

    if (service != NULL) {
        auto retu = service->SensorTest(ID, arg1, arg2, arg3,
            [&](const sensor_test_result &src) {          // 回调拿结果
                result->success = src.success;
                for (i = 0; i < 3; i++) {
                    result->test_val[i]  = src.test_val[i];
                    result->def_base[i]  = src.def_base[i];
                    result->min_base[i]  = src.min_base[i];
                    result->max_base[i]  = src.max_base[i];
                }
                for (i = 0; i < SENSOR_RESULT_INFO_LEN; i++) {
                    result->info[i] = src.info[i];
                }
                if (src.success >= 0) ret = 0;            // ← 见"细节 4"
            });

        if (!retu.isOk()) {
            EM_SENSOR_LOG_DEBUG("SensorTest error !! return is not ok");
            return ret;
        }
    } else {
        EM_SENSOR_LOG_DEBUG("SensorTest error !! SERVICE IS NULL");   // ← 见"细节 5"
        ret = -1;
    }
    return ret;
}
```

---

## 八、HIDL 服务端：`SensorFactory::SensorTest`

```cpp
Return<void> SensorFactory::SensorTest(int32_t ID, int32_t arg1, int32_t arg2, int32_t arg3,
                                       SensorTest_cb _hidl_cb)
{
    sensor_test_result temp_event;

#if defined(NEW_SENSOR_FACTORY) || defined(MTK_SENSOR_FACTORY)
    ALOGE("SensorTest em_sensor_main0: ID 0x%x ...", ID, arg1, arg2, arg3);
    if (em_sensor_main0((void *)&temp_event, ID, arg1, arg2, arg3) < 0) {
        temp_event.success = 0;
    }
#else
    ALOGE("SensorTest not support");
    temp_event.success = 0;
#endif

    _hidl_cb(temp_event);      // 回调回传
    return Void();
}
```

**这层是纯粹的"薄包装"**：算参数、调 so、回调。**逻辑全在 `em_sensor_main0`。**

---

## 九、`em_sensor_main0`：类型 → 函数

```c
int em_sensor_main0(void *arg, em_sensor_test_config_t *config, em_sensor_test_cb_t cb)
{
    if (!config) { VSENLOG("config NULL"); return -1; }

    sensor_test_entry *entry = find_test_entry_by_type(config->cmd[0]);   // ① 查表
    if (!entry) { VSENLOG("unsupport test type 0x%x", config->cmd[0]); return -1; }

    if (sns_connect_init()) { VSENLOG("connect init failed"); return -1; }  // ② 连 QMI
    if (wait_cond_match(&entry->test_ret, TEST_IDLE, entry->timeout)) {     // ③ 防重入
        VSENLOG("test %d still running", config->cmd[0]);
    }
    if (entry->init(config)) { VSENLOG("test %d init failed", config->cmd[0]); return -1; }

    entry->result_cb = cb;
    entry->test_ret  = TEST_RUNNING;
    entry->arg       = arg;

    return entry->func(config);                                            // ④ 真正跑测试
}
```

**四个检查按顺序**：配置非空 → 类型支持 → 通道连上 → 上一次跑完。
任一失败都 `return -1`，最终变成 HIDL 侧的 `success = 0`。

### 9.1 映射表本身

```c
// test_config.h
typedef struct {
    sensor_test_type  type;      // 测试类型
    sensor_test_entry entry;     // 函数指针
} sensor_test_support;

typedef int (*sensor_test_entry)(sensor_test_info *p_test_info);

sensor_test_support test_support_info[] = {
    { ALS_CALI_TEST,        start_als_cali_test },
    { ALS_BRIGHT_SCREEN_CALI_TEST, start_bright_screen_als_cali_test },
    { ALS_RAWDATA_TEST,     start_als_get_data_test },
    { ALS_CLOSE_DEVICE,     start_set_als_close_test },
    { ALS_ENABLE_DEVICE,    start_set_als_enable_test },
    { PS_CALI_TEST,         start_ps_cali_test },          // ← 本例
    { ALS_CHECK_UNDERDISPLAY_CALIBRATION, start_check_underdisplay_als_cali_support_test },
    { ALS_SET_ENGINEER_DEMAND_MODE, start_als_set_engineer_demand_mode },
    ...
};
```

查表函数只有 6 行：

```c
sensor_test_entry find_test_entry_by_type(sensor_test_type tp) {
    uint32_t i;
    for (i = 0; i < SUPPORT_TEST_SIZE; i++) {
        if (test_support_info[i].type == tp) {
            return test_support_info[i].entry;
        }
    }
    return NULL;
}
```

### 9.2 具体测试

```c
int start_ps_cali_test(sensor_test_info *p_test_info) {
    int underdisplay_dual_prox = is_underdisplay_dual_prox();

    if (underdisplay_dual_prox)
        return start_ps_dual_cali_test(p_test_info);
    else
        return start_ps_single_cali_test(p_test_info);
}
```

再往下 `start_ps_dual_cali_test()` → `sensor_data_test_start()` → **QMI**。
到这里已经离开工模的范围了。

---

## 十、五个值得记住的细节

| # | 细节 | 为什么重要 |
|---|---|---|
| **1** | `malloc` 后**必须先判 NULL** | 工模跑在低内存的工厂环境，失败要回 `AT_ERROR` 而不是崩 |
| **2** | `is_support != 0` 时回的是 **"material mismatch"** | 它表示**平台不支持这套测试**（物料不匹配），不是"测试失败"——排查别搞混 |
| **3** | `property_get("ro.<oem>.product.model")` 里有一个**机型特例**直接 `return 0` | 某机型上这个测试是被**主动跳过**的，不是坏了 |
| **4** | 回调里 `if (src.success >= 0) ret = 0;` | **成功判据是 `>= 0`**，不是 `== 0`；`success` 为负才是失败 |
| **5** | `SERVICE IS NULL` 和 `return is not ok` 是**两种不同的失败** | 前者=服务没拿到（可能 SELinux/服务未起），后者=调用失败（见 02 篇） |

---

## 十一、这条链的排错优先级

| 现象 | 先看哪 | 再看 |
|---|---|---|
| AT 命令没反应 | 命令表里有没有这项（宏开没开） | `ps_test_handler` 入口有没有日志 |
| 返回 `material mismatch` | 平台能力表（`test_support_info`） | 机型配置 |
| 返回 `SERVICE IS NULL` | HIDL 服务起没起 | `avc: denied`（权限） |
| 返回 `return is not ok` | 服务端 `em_sensor_main0` 的四个检查 | QMI 连接 |
| 值一直不变 | 是不是命中了机型特例（细节 3） | 回调有没有回来 |

---

## 附：一句话记忆

> **三次查表（AT 表 → 测试类型表 → 函数指针），两次跨进程（HIDL 客户端/服务端），一次 QMI。**
>
> 排错时按"在哪一层断的"分流：**命令没到 → 宏/表；到了没支持 → 能力；支持了没结果 → 权限/服务**。
