# 工模 AT 指令链路：从 atcid 启动到响应回写

> 整理：2026-12-01
> 类型：在岗学习 / 工模（工厂测试）· AT 指令通道
> 来源：一次源码走读的输出，按本模块约定**已脱敏**（去掉厂商前缀、人名、日期注释、内网链接）
> 定位：工模 AT 通道是**平台厂商侧**的工厂测试工具，**不在 AOSP 里**；本文只写链路机制，不写具体项目差异

---

## 0. 一句话结论

> **atcid = 一个进程、三条通道、一把锁、一张表。**
>
> `select` 收到一帧 → **加锁** → 取命令头**查表** → 调处理函数 → 按**来时的通道**把响应写回去。

**先把这句记住，下面全是它的展开。**

### 读法说明

| 给什么 | 用在哪 |
|---|---|
| 5 个阶段的链路表 | 建立整体方位（第一节） |
| 精简后的代码骨架 | 看清控制流，**不是逐字转录**（平台分支、日志、错误码有删减） |
| 易错点 + 自检 | 复盘时自测 |

> ⚠️ 代码块是**示意版**：保留了判断顺序和关键调用，去掉了与本链路无关的平台分支。
> 真实源码里还有一层层 `#if defined(MTxxxx)`，那些只影响"关哪个睡眠节点"，不影响链路。

---

## 一、总览：一条 AT 指令的完整旅程

| # | 阶段 | 谁 | 干什么 | 文件 |
|---|---|---|---|---|
| ① | **起** | `main()` | 判模式（simlock / META / factory / 正常）→ 载命令表 → 起串口通道 → 起 socket | `atcid.c` |
| ② | **收** | `uart_thread` → `uart_monitor` | 打开串口设备，`select` 死等，`read` 进缓冲区 | `atcid_monitor.c` |
| ③ | **分** | `dispatch_command` | 去空白 → **加锁** → 记"从哪来" → 判 bypass → 转处理 | `atcid_serial.c` |
| ④ | **查** | `process_cmd_line` → `qcom_command_hdir` | 取 `=` 前的命令头，和命令表逐项比，命中调 `cmd_handle_func` | `atcid_cmd_dispatch.c` |
| ⑤ | **回** | `writeDataToserialByResponseType` → `writeDataToSerial` | 按返回码选响应串，拼包，**按 `which_device` 选通道写回** | `atcid_monitor.c` |

```
                 ┌──────────── 同一个进程 atcid ────────────┐
  PC/夹具 ──串口──▶ uart_thread ─┐                          │
  USB  ──VCOM──▶ （其他入口）   ├─▶ dispatch_command ─加锁─▶ process_cmd_line
  Socket ──────▶ （其他入口）   ┘        ▲                       │
                                        │                    查表命中
                                   写回时按                    │
                                 which_device 分流         cmd_handle_func
                                        │                       │
                                        └──── writeDataToSerial ◀┘
```

**关键点**：三条通道**没有各自独立的处理逻辑**，都汇到同一个 `dispatch_command`；靠一个全局变量记住"这条命令从哪来"，回写时再按它分流。

---

## 二、起：`main()` 的六件事（顺序有讲究）

```c
int main(int argc, char **argv)
{
    LOGEM(EM_LOG_INFO, "atcid-daemon start!!!");
    atcmd_wait_started();                       // ① 等 AT 服务就绪
    atcmd_set_system_property(USER_MODE_PORT_PROP, "0");  // ② 打"工模已起"的标志
    parse_command();                            // ③ 读 /proc/cmdline，判断走串口还是别的

#if !defined(FACTORY_PARTITION)
    if (argc == 2 && !strcmp(argv[1], "-simlock")) {   // ④ 三种特殊启动模式
        simlock_restore();
        return 0;
    }
#endif
    if (argc == 2 && !strcmp(argv[1], "-meta")) {
        init_sepolicy();
        openLog("/cache/recovery");
        LOGEM(EM_LOG_DEBUG, "meta exit");
        return 0;
    }
#if defined(FACTORY_PARTITION)
    if (check_factory_version()) {              // 工厂分区版本不符就拒绝启动
        LOGEM(EM_LOG_DEBUG, "check_factory_version fail,reject boot factory");
        return 0;
    }
#endif

    init_sepolicy();                            // ⑤ 正常模式：初始化
    initSerialDevice(&sena);                    //    全局设备状态（fd、缓冲区、which_device）
    atcid_catch_signal();                       //    信号量与信号处理
    load_cmd_item_info();                       //    ★ 载入命令表
    LOGEM(EM_LOG_DEBUG, "is_uart_flag = %d", is_uart_flag);

    if (is_uart_flag) {                         // ⑥ 起通道
        wait_qmi_service_ready(g_atmode_eslp_value);
        uart_init();                            //    串口
        if (g_atmode_eslp_value == 0 && is_support_ntn()) {
            vcom_init();                        //    某些场景再起 VCOM
        }
    } else {
        if (is_mtk_meta_mode()) {
            uart_init();
        } else {
            vcom_init();
        }
    }
    socket_init();
    /* ……其它代码…… */
}
```

| 点 | 为什么 |
|---|---|
| `load_cmd_item_info()` 必须在 `uart_init()` **之前** | 源码注释原话：**"这必须在初始化串行之前完成，以便可以记录命令"**——先开串口，第一条 AT 进来时命令表还是空的，就只能回 "not support" |
| 三种特殊模式先 return | `-simlock` / `-meta` 是**不需要常驻**的一次性动作，不占 AT 通道 |
| `is_uart_flag` 决定走 UART 还是 VCOM | 同一个 daemon 服务两种物理链路；MTK META 模式仍然走串口 |

---

## 三、收：`uart_init()` 只干两件事

```c
void uart_init()
{
    LOGEM(EM_LOG_DEBUG, "entered");
    pthread_t log_thread_id;
    pthread_create(&log_thread_id, NULL, uart_thread, NULL);   // ① 起收包线程

#if defined(MT6765) || defined(MT6771) || defined(MT6769)
    // disable cpu sleep —— 串口要低延迟，CPU 睡下去会丢/延迟 AT
    write_policy_file(false, "<MTK 私有节点>", O_RDWR, "enable 0");
#endif
#if defined(MT6898) || defined(MT6991) || defined(MT6896)
    // disable idle
    write_policy_file(false, "<MTK 私有节点>", O_RDWR, "0");
#endif
}
```

**为什么关睡眠**：AT 是**交互式**的——夹具发一条、等几百毫秒回一条。CPU 进 idle 会让 `select` 醒得慢、响应超时，测试直接判失败。这是**工模专属需求**，正常用户态不需要这么干。

```c
void *uart_thread(void *arg)          // uart_init 里起的线程
{
    int trytime = 5;
    while (trytime > 0) {
        trytime--;
        serial.fd_uart = open_serial_device(TTY_GS1);
        if (serial.fd_uart < 0) {
            LOGEM(EM_LOG_INFO, "Fail to open %s, errno = %d", TTY_GS1, errno);
            sleep(2);                 // 等 2 秒再来，最多 5 次
            continue;
        }
        break;
    }
    if (serial.fd_uart >= 0) {
        uart_monitor();               // 进死循环
    }
    pthread_detach(pthread_self());
    return NULL;
}
```

> **注意**：打开失败 5 次后线程**直接退出**（不是重试到天荒地老）。设备节点没起来 = 这条通道放弃，进程还活着，socket 那条通道不受影响。

### 3.1 `uart_monitor()`：`select` + `read` 的循环

```c
void uart_monitor()
{
    fd_set rfds;
    int ret, readCount = 0, offset = 0;

    while (1) {
        FD_ZERO(&rfds);
        FD_SET(serial.fd_uart, &rfds);
        ret = select(serial.fd_uart + 1, &rfds, NULL, NULL, NULL);   // 阻塞等可读
        if (ret < 0) {                                               // select 出错
            LOGEM(EM_LOG_DEBUG, "select Fail ret:%d, errno:%d", ret, errno);
            continue;
        }
        if (FD_ISSET(serial.fd_uart, &rfds)) {
            readCount = read(serial.fd_uart, serial.ATBuffer + offset,
                             MAX_DATA_SIZE - offset);                // 读进缓冲区，留出已收部分
            if (readCount <= 0) {
                close(serial.fd_uart);
                serial.fd_uart = open_serial_device(TTY_GS1);        // 重开
                if (serial.fd_uart != INVALID_SOCKET_FD) {
                    dispatch_command(NULL, 0, DEVICE_UART);          // ★ 通知上层：链路断过
                    continue;
                }
                return;                                              // 重开失败 → 退出线程
            }
            offset += readCount;

            // bypass 模式下，一条命令可能被拆成多次 read：没收到完整帧就先攒着
            if (is_need_bypass &&
                strncmp(serial.ATBuffer, "AT+", 3) == 0 &&
                serial.ATBuffer[offset-1] != '\r' &&
                serial.ATBuffer[offset-1] != '\n') {
                continue;
            }

            dispatch_command(serial.ATBuffer, offset, DEVICE_UART);
            offset = 0;
            memset(serial.ATBuffer, 0, sizeof(serial.ATBuffer));
        }
    }
}
```

**两个最容易讲不清的地方**：

| 细节 | 为什么 |
|---|---|
| `readCount <= 0` 时还要 `dispatch_command(NULL, 0, DEVICE_UART)` | **不是为了处理命令，是为了触发"链路断开"的善后**——`dispatch_command` 一进来看到 `line == NULL`，就走断链分支（置属性、回一条固定 AT、关麦克风）。**用一条空命令当信号**，是这个设计里最"省事"也最"隐晦"的地方 |
| bypass 模式下要等 `\r`/`\n` 才处理 | 串口是按字节流来的，**一次 `read` 不代表一条命令**。bypass 是"原样透传"，不做 trim、不做重组，所以必须**等帧尾**，否则半条命令就去查表，必然匹配不上 |

---

## 四、分：`dispatch_command()` 的三道闸

```c
void dispatch_command(char *line, int len, device_type type)
{
    ATCI_DataType dataType = UNKNOWN_TYPE;
    static int is_bypass_mode_state = 0;

    /* 闸 1：空命令 = 链路断开 */
    if (line == NULL || len <= 0) {
        atcmd_set_system_property("sys.qrcode.view", "1");
        // close mic when usb disconnected
#if defined(FACTORY_AUDIO_TEST) || defined(FACTORY_PRODUCT_SOLUTION_MTK)
        echo_handler("AT+BKMT=1,0", AT_ACTION_OP | AT_SET_OP, response);
#endif
        return;
    }

    /* 闸 2：去空白（bypass 模式不去） */
    const char *cmd = is_bypass_mode_state ? line : trim_string(line, len);
    if (!is_bypass_mode_state && cmd[0] == 0) {
        LOGEM(EM_LOG_INFO, "error readline");
        return;
    }

    /* 闸 3：加锁 —— 从这里到函数结束都是临界区 */
    pthread_mutex_lock(&serial.fd_mutex);
    serial.which_device = type;             // ★ 记住"从哪来"，回写要用
    LOGEM(EM_LOG_INFO, "readline:%s, type:%d", line, type);

    if (test_mode_switch_command_or_bypass(cmd, len)) {   // 切 bypass 的专用命令
        int is_bypass = is_bypass_mode();
        if (is_bypass_mode_state != is_bypass) {
            is_bypass ? set_port_bypass() : set_port_atcid();
            is_bypass_mode_state = is_bypass;
        }
        pthread_mutex_unlock(&serial.fd_mutex);
        return;
    }

    dataType = process_cmd_line(cmd);       // 进屋查表
    if (dataType == UNKNOWN_TYPE) {
        snprintf(response, sizeof(response) - 1,
                 "%s\r\n" "AT not support!\r\nERROR\r\n", cmd);
        writeDataToSerial(response, strlen(response));
    }
    pthread_mutex_unlock(&serial.fd_mutex);
}
```

**这把锁保护的是什么**（面试常问）：

> 不是"保护串口写"这么简单，而是保护 **`serial.which_device` 这个全局变量 + 紧随其后的整个处理与回写过程**。
>
> 三条通道（串口 / USB / socket）是**不同线程**，如果 A 通道刚把 `which_device` 设成 `DEVICE_UART`，B 通道抢进来改成 `DEVICE_SOCKET`，那 A 的响应就写错通道了。**锁把"记录来源 → 处理 → 回写"整段变成原子的。**

---

## 五、查：宏控 + 表驱动

### 5.1 平台差异用**编译期宏**切

```makefile
# Android.mk
LOCAL_CFLAGS += -DFACTORY_PRODUCT_SOLUTION_QCOM
LOCAL_CFLAGS += -DFACTORY_AUDIO_TEST
```

| 宏 | 切什么 |
|---|---|
| `FACTORY_PRODUCT_SOLUTION_QCOM` / `_MTK` | **平台**：命令表、命令头解析规则不同 |
| `FACTORY_PARTITION` | **分区形态**：有没有独立 factory 分区（影响启动校验、simlock 分支） |
| `FACTORY_AUDIO_TEST` | **功能裁剪**：音频相关的 AT 要不要编译进来 |

**为什么用宏而不是运行时判断**：工模是**出厂前**跑的，平台在编译期就定了；用宏可以让**别人的命令表根本不进镜像**（省体积、防误触）。

### 5.2 命令表分发：`qcom_command_hdir()`

```c
int qcom_command_hdir(const char *line)
{
    int ret = -1, table_size = 0;
    char cmd_head[MAX_AT_COMMAND_LEN + 1] = {0};

    ret = get_cmd_head(line, cmd_head, MAX_AT_COMMAND_LEN);  // 取 "=" 之前的部分
    if (ret != 0) {
        return 0;                                            // 不是 "=" 型命令，交给别人
    }

    table_size = sizeof(qcom_cmd_table) / sizeof(cmd_item_t);
    for (int i = 0; i < table_size; i++) {
        if (strcmp(cmd_head, qcom_cmd_table[i].cmdName) == 0) {   // 命中
            char response[MAX_AT_RESPONSE] = {0};
            char buffer[MAX_DATA_SIZE + 1] = {0};
            strncpy(buffer, line, MAX_AT_RESPONSE);

            ret = qcom_cmd_table[i].cmd_handle_func(buffer, qcom_cmd_table[i].opType, response);

            if (ret == AT_OK || ret == AT_OKOK) {                 // 测试项通过 → 记账
                if (record_test_result(line)) {
                    snprintf(response, MAX_AT_RESPONSE - 1, "%s", "+NGMSG:\"record failed\"");
                    writeDataToserialByResponseType(line, response, AT_ATNG);
                    return 1;
                }
            }
            if (ret != AT_NONE_OP) {
                writeDataToserialByResponseType(line, response, ret);   // 回包
                if (qcom_cmd_table[i].callback_func && ret == AT_OK) {
                    qcom_cmd_table[i].callback_func(buffer);            // 成功后的副作用
                }
                return 1;
            }
            return 0;
        }
    }
    return 0;
}
```

**命令表一行长什么样**：

| 字段 | 含义 |
|---|---|
| `cmdName` | 命令头（`=` 之前那截，如 `AT+XXX`） |
| `opType` | 操作类型（读 / 写 / 执行），处理函数靠它决定分支 |
| `cmd_handle_func` | 真正干活的函数 |
| `callback_func` | 成功后的收尾（可选，可能为 NULL） |

> **一句话**：`get_cmd_head` 拿到"命令头"→ 线性遍历表 → `strcmp` 命中 → 调函数 → 按返回码拼包。
> **没有哈希、没有二分**——表只有几十上百项，线性扫足够，而且**顺序就是优先级**。

---

## 六、回：两种"类型"决定写什么、写去哪

### 6.1 写什么：`writeDataToserialByResponseType()`

```c
void writeDataToserialByResponseType(const char *cmd, char *rsp, AT_RESPONSE_TYPE type)
{
    char response[64] = {0}, last_rsp[MAX_AT_RESPONSE + 1] = {0};
    int i = 0;

    switch (type) {
    case AT_OK:            i = sprintf(response, "%s", AT_OK_STRING);          break;
    case AT_ERROR:         i = sprintf(response, "%s", AT_ERROR_STRING);       break;
    case AT_NOT_IMPL:      i = sprintf(response, "%s", AT_NOT_IMPL_STRING);    break;
    case AT_NO_NEED_RETURN: return;                                            // 不回
    case AT_NO_STATUS:     break;                                              // 只回命令本身
    case AT_ATOK:          i = sprintf(response, "%s", AT_ATOK_STRING);        break;
    case AT_ATNG:          i = sprintf(response, "%s", AT_ATNG_STRING);        break;
    case AT_ATERROR:       memcpy(response + i, AT_ATERROR_STRING, strlen(AT_ATERROR_STRING)); break;
    default:               i = sprintf(response, "%s", AT_UNKNOWN_STRING);     break;
    }
    response[i++] = AT_CR;
    response[i++] = AT_LF;

    // 最终一帧：命令回声 + 处理函数给的 rsp + 类型串
    snprintf(last_rsp, MAX_AT_RESPONSE, "%s\r\n%s\r\n%s", cmd, rsp, response);
    writeDataToSerial(last_rsp, strlen(last_rsp));
}
```

**AT 协议的固定格式**：`<命令>\r\n<结果>\r\n<结束符>\r\n`。
`AT_OK` / `AT_ERROR` 是标准结束符；`AT_ATOK` / `AT_ATNG` 是工模自己加的（测试项通过/不通过），**两套语义并存**是这类工具的通病。

### 6.2 写去哪：`writeDataToSerial()` 按 `which_device` 分流

| `serial.which_device` | 走哪 | 特点 |
|---|---|---|
| `DEVICE_UART` | `write(serial.fd_uart, ...)` | 主通道 |
| `DEVICE_USB` | `write(serial.fd_vcom, ...)` | VCOM 虚拟串口 |
| `DEVICE_SOCKET` | `writeDataToSocket(...)` | PC 工具走网络 |
| `DEVICE_SOCKET_LOCAL` | `send(...)` 后**立即 close** | **一次性连接**，回完就断 |
| `DEVICE_SOCKET_LOCAL_NEW` | `send(fd_wifi_autotest_client, ...)` | Wi-Fi 自测专用 socket |
| 其它 | 只打日志 `No idea which device from!` | 防漏分支 |

> 所有分支最后都会 `saveCommand2File(input)`——**每条 AT 都落盘留痕**，出了争议能翻。

---

## 七、这套设计的三条取舍

| 取舍 | 好处 | 代价 |
|---|---|---|
| **一进程多通道** | 命令表、状态、锁只有一份，不会出现"串口认得的命令 socket 不认得" | 一把大锁串行化所有通道，吞吐上限就是单线程 |
| **一把全局锁** | `which_device` 简单可靠，不会写错通道 | 临界区内做文件 IO（记测试结果、落盘）会拖慢其它通道 |
| **宏 + 静态表** | 平台差异在编译期消失，镜像里不带别人的命令表 | 加一条命令要**改表 + 重编**，不能热插 |

---

## 八、附：这条链路用到的三个系统接口

| 接口 | 干什么 | 坑 |
|---|---|---|
| `tcgetattr(fd, &termios)` | 取当前终端/串口属性 | 失败返回 `-1` 并设 `errno`；**只读不写，改完必须 `tcsetattr` 才生效** |
| `cfsetospeed` / `cfsetispeed` | 设输出 / 输入波特率 | 只改 `termios` 结构里的字段，**不是直接配置硬件**——真正生效在 `tcsetattr` 那一下 |
| `select(nfds, &rfds, ...)` | 等一组 fd 里任意一个可读 | `nfds` = **最大 fd + 1**（不是 fd 个数）；返回 `0` = 超时、`-1` = 出错、`>0` = 就绪个数；fd 数很大时换 `poll`/`epoll` |

`termios` 里常用的几个字段：

| 字段 | 管什么 |
|---|---|
| `c_iflag` / `c_oflag` | 输入 / 输出处理方式（如 `\n` 转换） |
| `c_cflag` | 控制模式（波特率、数据位、停止位、校验位） |
| `c_lflag` | 本地模式（`ICANON` 行缓冲、`ECHO` 回显） |
| `c_cc` | 控制字符（如 `VMIN` / `VTIME` 控制读阻塞行为） |

> **工模场景为什么要碰这些**：夹具要求"字节级原样透传"，所以通常要关掉 `ICANON` 和 `ECHO`，并设 `VMIN/VTIME`——否则终端驱动会**替你攒行、替你回显**，AT 就乱了。

---

## 易错点

| 易错点 | 正确理解 |
|---|---|
| 以为 atcid 只服务串口 | 串口 / USB(VCOM) / socket 三条通道都在同一个进程，靠 `which_device` 分 |
| 以为一次 `read` 就是一条 AT 命令 | 串口是字节流，**会拆包也会粘包**；靠 `offset` 累积（普通模式）或等帧尾（bypass 模式） |
| 以为那把锁只保护"写串口" | 保护的是 **`which_device` + 处理 + 回写**整段；否则响应会写错通道 |
| 以为响应只有 OK / ERROR | 有 `OK` / `ERROR` / `NOT IMPL` / `ATOK` / `ATNG` / 自定义 `+NGMSG`，按返回码映射 |
| 以为命令表是运行时注册的 | 编译期宏 + 静态数组，**改表要重编** |
| 以为 `readCount <= 0` 只是错误 | 它被**复用成"链路断开"的事件**，会触发善后逻辑 |

---

## 自检清单

> **用法**：不查资料能说出/做到就打勾。勾不上的，箭头指向该去读哪一节。

- [ ] 能说出 5 个阶段和各自落在哪个文件 → 一
- [ ] 能解释 `load_cmd_item_info()` 为什么必须在 `uart_init()` 之前 → 二
- [ ] 能说清 `uart_thread` 的重试次数和失败后的行为 → 三
- [ ] 能解释关 CPU 睡眠/ idle 是为解决什么问题 → 三
- [ ] 能回答"`readCount <= 0` 为什么要调一次 `dispatch_command(NULL,0,...)`" → 3.1
- [ ] 能解释 bypass 模式为什么必须等 `\r`/`\n` → 3.1
- [ ] 能说清 `dispatch_command` 里那把锁到底保护什么 → 四
- [ ] 能描述"命令头 → 查表 → handle_func → 返回码"的完整判定 → 五
- [ ] 能说出响应是怎么按 `which_device` 写回不同通道的 → 6.2
- [ ] 能解释 `cfsetospeed` 和 `tcsetattr` 的关系 → 八

---

## 附：一句话记忆

> **一条 AT 的一生：`select` 等 → `read` 攒 → 加锁 → 取命令头查表 → 调函数 → 按返回码拼串 → 按来路写回。**
>
> **四个数字**：3 条通道（UART / VCOM / socket）、1 把锁、1 张表、5 次重试。
