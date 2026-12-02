# 工模 AT 指令 → sensor 测试：八步调用链

> 整理：2026-12-03
> 类型：在岗学习 / 工模 · 调用链总览
> 素材：一次逐层追踪。**已脱敏**：厂商前缀、私有 so 名、机型名已替换成通用写法（映射见下），函数名/文件名其余部分保持原样
> 配套：[05-sensor测试链路-逐层代码.md](05-sensor测试链路-逐层代码.md)（同一链路的代码版）、[AT指令链路-atcid.md](AT指令链路-atcid.md)

---

## 0. 一句话结论

> 一条 `AT+BKHWKJ=1` 从 PC 进来，要穿过 **5 个进程/模块边界**：
> **atcid（C）→ 命令表 → 处理函数 → libemsensor.so（C）→ HIDL 服务（C++）→ HAL 实现（C）→ 驱动/QMI**。
>
> 记不住细节没关系，**记住"表 → 函数 → so → HIDL → 实现"这五跳**就够定位。

---

## 一、八步总览

| # | 在哪 | 干什么 | 关键符号 |
|---|---|---|---|
| 1 | `cust_cmd_process_qcom_samsung.h` | 指令**登记**在命令表里 | `qcom_samsung_cmd_table[]` |
| 2 | `atcid_cmd_dispatch.c` | 按命令头**查表分发** | `process_cmd_line()` → `qcom_samsung_command_hdlr()` |
| 3 | `cust_cmd_sensor.c` | 具体命令的**处理函数** | `ps_test_handler()` |
| 4 | `sensor_common.c/.cpp` | 进入**sensor 测试框架** | `sensor_factory_test()` |
| 5 | `sensor_hidl_interface.cpp` | 通过 **HIDL 客户端**调服务 | `ISensorFactory::getService()` → `SensorTest()` |
| 6 | `SensorFactory.cpp` | **HIDL 服务端**实现 | `em_sensor_main0()` |
| 7 | `libemsensor.so` | 把"测试类型"映射到"测试函数" | `find_test_entry_by_type()` |
| 8 | `als_ps.c` 等 | 具体测试实现 | `start_ps_cali_test()` |

---

## 二、逐层看

### 第 1 步：指令先在表里挂号

```c
static cmd_item_t qcom_samsung_cmd_table[] = {
#if defined(SENSOR_FACTORY_TEST)
    { "AT+BKZLJC",     AT_ACTION_OP | AT_SET_OP, gsensor_handler },
    { "AT+BK_SNS_GRA", AT_ACTION_OP | AT_SET_OP, gsensor_handler },
    ...
    { "AT+BKHWKJ",     AT_ACTION_OP | AT_SET_OP, ps_test_handler },   // ← 本例
    { "AT+BK_SNS_INF", AT_ACTION_OP | AT_SET_OP, ps_check_cover_handler },
    ...
#endif
};
```

**三个字段**：`命令头` / `操作类型（读/写/执行）` / `处理函数`。
注意 `#if defined(SENSOR_FACTORY_TEST)` —— **整张表受编译宏控制**，没开的机型这些命令根本不进镜像。

### 第 2 步：`process_cmd_line` 把命令送进分发器

位置一目了然（也说明了"分发"发生在哪一层）：

| 文件 | 行 | 内容 |
|---|---|---|
| `atcid_cmd_dispatch.h` | 20 | `int process_cmd_line(const char* line);`（声明） |
| `atcid_serial.c` | 60 | `dataType = process_cmd_line(cmd);`（**调用点**，在 `dispatch_command` 里） |
| `atcid_cmd_dispatch.c` | 448 | `int process_cmd_line(const char* line)`（实现） |

而 `process_cmd_line` 里会走到平台分支：

```c
#if defined(FACTORY_PRODUCT_SOLUTION_QCOM) || defined(FACTORY_PRODUCT_SOLUTION_SAMSUNG)
    if (qcom_samsung_command_hdlr(line)) {
        return ATCI_TYPE;
    }
#endif
```

> 这里和 [AT指令链路-atcid.md](AT指令链路-atcid.md) 里讲的"宏控分平台"是同一处设计：
> **用编译期宏决定"用哪张表"**。

### 第 3 步：命中后调 `ps_test_handler`

`qcom_samsung_command_hdlr()` 内部遍历表、`strcmp` 命命令头，命中就调处理函数：

```c
ret = qcom_samsung_cmd_table[i].cmd_handle_func(buffer, qcom_samsung_cmd_table[i].opType, response);
```

本例命中的是 **`AT+BKHWKJ` → `ps_test_handler`**（定义在 `cust_cmd_sensor.c`）。

`ps_test_handler` 里第一件事是**再区分一次具体指令**：

```c
if (!strcasecmp(cmdline, "AT+BKHWKJ=1")) {
    /* AT+BKHWKJ=1: 常规积分时间下校准 proximity，
       等价于工程模式 App 里的 "DoubleInfraredCaliHigh" */
```

**为什么还要再判断一次**：多个 AT 命令**共用一个 handler**（`ps_test_handler` 既管校准、也管查原始数据），
所以 handler 内部要按 `cmdline` 分叉。

### 第 4 步：进 sensor 测试框架

```c
sensor_test_result *p_test_res = (sensor_test_result *)malloc(sizeof(sensor_test_result));
is_support = sensor_factory_test(PS_CALI_TEST, p_test_res, NULL, 0);
```

- `PS_CALI_TEST` 是**测试类型**（`sensor_test_type` 枚举的一项）
- `p_test_res` 是**出参**：测试结果回填到这里
- 返回值 `is_support`：**这个平台支不支持这个测试**（不等于测试通过）

> **一个版本变化**：早期的 `sensor_common.c` 已经找不到，现在只有 `.cpp`；
> factory 仓库下那份 `sensor_common.c` 像"空壳"，只打 log；
> 真正走的是 **`qcom_proprietary_sensors_dsps`** 仓库里的实现，且是 C++。

### 第 5 步：C 代码里通过 HIDL 客户端调服务

`sensor_factory_test()` 往下，到 `sensor_hidl_interface.cpp`：

```cpp
service = ISensorFactory::getService();          // 拿 "vendor.<oem>.hardware.sensorfactory::V1_0::ISensorFactory"
auto retu = service->SensorTest(ID, arg1, arg2, arg3,
    [&](const sensor_test_result &src) {         // 回调：结果从这里回来
        ...
    });
```

**两个要点**：

| 要点 | 说明 |
|---|---|
| `getService()` | 拿到的是 **HIDL 代理**，本质是 Binder 调用，跨进程 |
| **回调** | `SensorTest` 是异步的，结果通过 lambda 回调回来；`src` 赋值给 `result` |

### 第 6 步：服务端实现

`vendor/<oem>/hardware/interfaces/sensorfactory/1.0/default/SensorFactory.cpp`：

```cpp
Return<void> SensorFactory::SensorTest(int32_t ID, int32_t arg1, int32_t arg2, int32_t arg3,
                                       SensorTest_cb _hidl_cb) {
    sensor_test_result temp_event;
    if (em_sensor_main0((void*)&temp_event, ID, arg1, arg2, arg3) < 0) {
        temp_event.success = 0;
    }
    _hidl_cb(temp_event);        // 通过 HIDL 回调把结果送回去
    return Void();
}
```

**这就是"跨进程"的那一跳**：客户端一个 lambda，服务端一个 `_hidl_cb`，中间是 Binder。

### 第 7 步：`em_sensor_main0` + 类型→函数映射

`em_sensor_main0()` 编译在 **`libemsensor.so`** 里，
源码在 `vendor/<oem>/hardware/emsensor/qcom/`，按版本分 1.0 / 2.0 / 3.0（本例看 4.0 的 `sensors_em_main.c`）。

它做三件事：

```c
sensor_test_entry *entry = find_test_entry_by_type(config->cmd[0]);   // ① 类型 → 表项
if (!entry) { return -1; }
if (sns_connect_init()) { return -1; }                                // ② 连传感器（QMI）
if (wait_cond_match(&entry->test_ret, TEST_IDLE, entry->timeout)) {   // ③ 等上一次跑完
    ...
}
entry->result_cb = cb;
entry->test_ret  = TEST_RUNNING;
entry->arg       = arg;
return entry->func(config);                                           // ④ 调具体测试
```

**第 ④ 行是整条链的"最后一跳"**：`entry->func` 就是真正的测试函数。

`find_test_entry_by_type()` 本身很简单——**线性查表**：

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

表长这样（`test_config.h`）：

```c
typedef struct {
    sensor_test_type  type;      // 测试类型（就是 sensor_factory_test 的第一个参数）
    sensor_test_entry entry;     // 函数指针
} sensor_test_support;

sensor_test_support test_support_info[] = {
    { ALS_CALI_TEST,       start_als_cali_test },
    { PS_CALI_TEST,        start_ps_cali_test },        // ← 本例
    { ALS_CHECK_UNDERDISPLAY_CALIBRATION, start_check_underdisplay_als_cali_support_test },
    ...
};
```

### 第 8 步：真正干活的函数

```c
int start_ps_cali_test(sensor_test_info *p_test_info) {
    int underdisplay_dual_prox = is_underdisplay_dual_prox();

    if (underdisplay_dual_prox)
        return start_ps_dual_cali_test(p_test_info);      // 屏下双距离
    else
        return start_ps_single_cali_test(p_test_info);    // 单距离
}
```

再往下 `start_ps_dual_cali_test()` 里调 `sensor_data_test_start()`，**从这里开始就是 QMI 的领域了**——
那是 Modem/SEE 那边的事，不属于工模 App 的排查范围。

---

## 三、整条链的形状（背这一张）

```
PC/夹具
  │  AT+BKHWKJ=1
  ▼
atcid                     ← C，进程 1
  ├─ qcom_samsung_cmd_table[]        登记
  ├─ process_cmd_line()              分发
  └─ ps_test_handler()               处理（按 cmdline 再分叉）
        │
        ▼
sensor_factory_test()      ← C/C++ 边界
        │
        ▼
sensor_hidl_interface.cpp  ← HIDL 客户端（getService + 回调）
        │  Binder
        ▼
SensorFactory.cpp          ← HIDL 服务端（进程 2）
        │
        ▼
libemsensor.so             ← C，同进程
  ├─ find_test_entry_by_type()       类型 → 函数指针
  └─ entry->func()                   真正测试
        │
        ▼
start_ps_cali_test() → start_ps_dual_cali_test() → sensor_data_test_start() → QMI
```

---

## 四、这条链上四个"可以下断点/打日志"的位置

排查时从**上往下**或**从下往上**都行，但必须挑一个**有返回值**的位置：

| 位置 | 能看出什么 |
|---|---|
| `ps_test_handler` 入口 | AT 命令**有没有到**、参数对不对 |
| `sensor_factory_test` 返回 `is_support` | **平台支不支持**这个测试（0 = 支持，非 0 = 不支持/参数不匹配） |
| `SensorTest` 的 `retu.isOk()` | **HIDL 调用成没成**（服务在不在、权限够不够） |
| `entry->func` 的返回值 | 测试本身**过没过** |

> 很多"工模测试项一直失败"的问题，卡在第 2 个位置：
> `is_support != 0` 说明**这个平台根本没这个能力**，不是测试没过。

---

## 五、易错点

| 易错点 | 正确理解 |
|---|---|
| 以为 AT 命令直接在 App 里处理 | 在 **atcid（native）** 里；App 只是另一个入口 |
| 以为命令表是运行时注册的 | **编译期宏 + 静态数组**，没开的机型命令不存在 |
| 以为 `sensor_factory_test` 的返回值是"测试结果" | 是**"支不支持"**；结果在 `p_test_res` 里 |
| 以为 `em_sensor_main0` 是 HIDL 方法 | 它是 **so 里的普通 C 函数**，HIDL 方法只是包装它 |
| 以为链到 QMI 就该继续追 | QMI 之后是 Modem 的事，工模排查到此为止 |

---

## 六、自检清单

- [ ] 能背出八步的顺序（表→分发→handler→框架→HIDL→服务→so→实现） → 一
- [ ] 能说出 `process_cmd_line` 在哪被调用、在哪实现 → 第 2 步表
- [ ] 能解释为什么 `ps_test_handler` 里还要判断一次 `cmdline` → 第 3 步
- [ ] 能说出 `sensor_factory_test` 的返回值含义 → 四
- [ ] 能指出 HIDL 客户端和服务端各是哪个文件 → 第 5、6 步
- [ ] 能说出"类型 → 函数"的映射在哪张表里 → 第 7 步

---

## 附：一句话记忆

> **表里挂号 → 按头分发 → handler 再分叉 → 进测试框架 → 过 HIDL 到服务 → so 里查表找函数 → 真测试 → QMI。**
>
> 卡住时先看**第四个位置**（`is_support`）：它不为 0，说明**平台压根不支持**，不是测试失败。
