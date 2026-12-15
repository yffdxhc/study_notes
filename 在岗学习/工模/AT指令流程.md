# AT 指令流程

> 整理自用户提供的整理稿（3 张截图，2026-12-15）。
> 脱敏：厂商名、包名、源码路径前缀、私有函数前缀已去掉；源码行号不保留，只保留函数/结构名与流程结构。
> **总结记录**：`..\..\..\稿子\在岗学习\工模\AT指令流程\【已总结】AT指令流程.md`

## 这一讲讲什么

从 atcid 守护进程的 `main()` 开始，跟到一条 AT 指令被读出来、被分发执行、响应写回为止。

**一句话总结**：

> atcid 在四条通道上分别启动线程接收 AT 指令：`DEVICE_UART`（串口 `TTY_GS1`）、`DEVICE_USB`（vcom 虚拟串口 `TTY_GS0`）、`DEVICE_SOCKET`（TCP `127.0.0.1:6988`）、`DEVICE_SOCKET_LOCAL`（abstract socket `atcid_cmd_socket`）；指令读全后统一进入 `dispatch_command()`，完成去空白、加锁、记录来源通道（`which_device`）及模式切换 / bypass 判断，再交由 `process_cmd_line()` 按平台指令表匹配并调用对应 handler 执行；handler 调 `writeDataToSerialByResponseType()` 组装响应，最终由 `writeDataToSerial()` 按 `serial.which_device` 写回原通道，若无人匹配则由 `dispatch_command()` 兜底返回 `AT not support` + ERROR。

**一句话主线**：

```text
atcid main()
   ├─ parse_command()            读 /proc/cmdline，判断启动模式（is_uart_flag 等）
   ├─ init_sepolicy()            读 NV 信息，按授权情况放宽 sepolicy
   ├─ initSerialDevice()         初始化全局 Serial（各通道 fd + 一把互斥锁）
   ├─ atcid_catch_signal()       注册信号处理
   ├─ uart_init() / vcom_init() / socket_init() / socket_local_init()
   │     各开一个线程：打开设备 → select 死循环 → read → dispatch_command()
   └─ while(1) sleep(30)         主线程只负责保活，真正干活的全在线程里

dispatch_command(buffer, len, device_type)
   ├─ trim_string()              去空格、换行
   ├─ pthread_mutex_lock()       防止多通道指令异步冲突
   ├─ process_cmd_line()
   │    ├─ get_cmd_head()        解析 "=" / "?" 之前的命令头
   │    ├─ 线性扫描指令表（cmd_item_t）→ cmd_handle_func()
   │    └─ 表里没有 → 转发给 modem
   └─ writeDataToSerialByResponseType() → writeDataToSerial()
        按 serial.which_device 写回对应通道 + saveCommand2File() 落盘
```

**按图从上往下读**：

1. **main() 只做初始化和保活**：先 `parse_command()` 读 `/proc/cmdline` 判断启动模式（`is_uart_flag` 等），再 `init_sepolicy()` 读 NV 决定是否放宽 sepolicy，`initSerialDevice()` 清零全局 `Serial`（各通道 fd + 一把 `fd_mutex`），`atcid_catch_signal()` 注册信号处理；然后按模式拉起各通道线程——`uart_init()` / `vcom_init()` / `socket_init()` / `socket_local_init()` 各开一个线程，线程自己打开设备、进 `select` 死循环、`read` 到指令就调 `dispatch_command()`；最后主线程 `while(1) sleep(30)`，不再碰任何指令。
2. **指令统一进 `dispatch_command(buffer, len, device_type)`**：四个通道的线程读全一条指令后都走到这里；第三个参数 `device_type` 记录“这条指令从哪个通道来”。进去先 `trim_string()` 去掉空格换行，再 `pthread_mutex_lock()` 拿锁，然后交给 `process_cmd_line()` 处理。
3. **`process_cmd_line()` 决定谁来处理**：用 `get_cmd_head()` 取 `=` / `?` 之前的指令头，再线性扫描平台指令表（`cmd_item_t`，比较 `cmdName`）；命中就调 `cmd_handle_func()`；表里没有就转发给 modem；再没有就落到 `UNKNOWN_TYPE`，由调用方回 `AT not support` + ERROR。
4. **响应原路写回**：`writeDataToSerialByResponseType()` 按响应类型拼好三段式响应，`writeDataToSerial()` 再按 `serial.which_device` 写回指令来的那个通道，最后 `saveCommand2File()` 落盘——到这里一条指令的流程结束。

> 读图注意：**进程边界只有一处**——App（Java）→ atcid（native）走 socket/串口。atcid 内部全是同一个进程里的线程和函数调用。

## 一、atcid 是什么

atcid 是工厂/工程模式下的 **AT 指令守护进程**，负责接收并执行产线、售后、工程模式发来的 AT 指令。

指令可以从四个通道进来（`device_type`）：

| 通道 | 设备/端点 | 典型来源 |
|---|---|---|
| `DEVICE_UART` | `TTY_GS1`（QCOM：`/dev/ttyMSM0`；MTK：`/dev/ttyS0`） | 产线串口（SSCOM 等） |
| `DEVICE_USB` | `TTY_GS0`（vcom 虚拟串口） | USB 连接 PC |
| `DEVICE_SOCKET` | TCP `127.0.0.1:6988` | 工程模式 App（`SendCommandActivity`） |
| `DEVICE_SOCKET_LOCAL` / `_NEW` | abstract socket `atcid_cmd_socket` 等 | App 本地调用 |

全局状态都挂在 `Serial` 结构体上：各通道的 fd、`which_device`（当前指令来源）、`ATBuffer`（读指令缓冲区）、`fd_mutex`（互斥锁）。

## 二、main()：启动序列

| # | 做什么 | 说明 |
|---|---|---|
| ① | `setpriority(-19)` + `atcmd_wait_started()` | 提优先级；等 AT 指令服务就绪 |
| ② | `parse_command()` | 读 `/proc/cmdline`：含 `console=at=sendAT` / `sendNormal` → `is_uart_flag = 1`（串口模式）；`sendAT_assembly` → 组装线模式；并解析厂商私有属性，记录 `g_atmode_eslp_value` |
| ③ | `init_sepolicy()` | 读 NV 项，按 adb 开关 / 串口 / 授权结果决定是否放宽 sepolicy（`em_force_sepolicy`） |
| ④ | `initSerialDevice()` | 清零全局 `Serial`，所有 fd 置 `INVALID_SOCKET_FD`，初始化 `fd_mutex` |
| ⑤ | `atcid_catch_signal()` | 注册 SIGTERM / SIGSEGV 等信号 → 打 backtrace、关所有 fd、退出 |
| ⑥ | `load_cmd_item_info()` | 必须在初始化串口之前（以便记录命令） |
| ⑦ | 按模式拉通道线程 | `is_uart_flag` → 等 QMI 服务就绪 + `uart_init()`（ESLPO 且支持 NTN 时再 `vcom_init()`）；否则 MTK meta 模式走 `uart_init()`，其余走 `vcom_init()`；最后 `socket_init()` + `socket_local_init()` |
| ⑧ | `while(1) sleep(30)` | 主线程保活，指令处理全在第 ⑦ 步开的线程里 |

## 三、通道线程：以 UART 为例（vcom / socket 同构）

### 3.1 打开设备

`uart_thread` 最多重试 5 次打开 `TTY_GS1`，成功后进入 `uart_monitor()`。打开动作在 `open_serial_device()`：

- `open(O_RDWR | O_NOCTTY | O_NONBLOCK)` 后立刻 `fcntl` 改回阻塞 IO；
- `tcgetattr` 取参数 → 串口模式设 B115200（`cfsetispeed` / `cfsetospeed`）→ 关回显、关输出后处理（`OPOST` 等）→ `tcsetattr` 生效。

### 3.2 select 死循环

`uart_monitor()` 的核心结构：

```c
while (1) {
    FD_ZERO(&rfds);
    FD_SET(serial.fd_uart, &rfds);
    ret = select(serial.fd_uart + 1, &rfds, NULL, NULL, NULL);   // 阻塞等可读
    readCount = read(serial.fd_uart, serial.ATBuffer + offset, MAX_DATA_SIZE - offset);
    // readCount <= 0：关 fd、重开串口；重开成功则 dispatch_command(NULL, 0, ...) 通知断开
    offset += readCount;
    // bypass 模式下：以 "AT+" 开头但还没收到 \r\n，说明指令没读完，continue 接着读
    dispatch_command(serial.ATBuffer, offset, DEVICE_UART);
    offset = 0;
    memset(serial.ATBuffer, 0, sizeof(serial.ATBuffer));
}
```

**为什么这样写**：`select` 阻塞期间新到的数据由内核缓冲区暂存；线程处理当前数据后回到 `select`，缓冲区里积累的数据会继续让它立即返回，所以不会丢数据。`offset` 累加是为了处理一次 `read` 读不全一条指令的情况（bypass 模式按 `\r\n` 判断指令结束）。

- **vcom 通道**（`vcom_monitor()`）结构相同，只是 fd 换成 `fd_vcom`、类型是 `DEVICE_USB`，且断开重连时会顺带 `restart wifi_socket()`。
- **socket 通道**（`socket_monitor()`）用 `read_service_socket()`（内部也是 `select` + `recv`），并用 `check_is_atcmd_complete()` 处理 TCP 分包（引号不成对说明指令没传完，继续读）。

## 四、dispatch_command：加锁 + 分发

```c
void dispatch_command(char *line, int len, device_type type) {
    cmd = trim_string(line, len);                       // ① 去空格、换行
    pthread_mutex_lock(&serial.fd_mutex);               // ② 加锁
    serial.which_device = type;                         // ③ 记录指令来源通道
    if (test_mode_switch_command_or_bypass(cmd, len)) { … } // ④ 模式切换 / bypass 指令
    dataType = process_cmd_line(cmd);                   // ⑤ 真正执行
    if (dataType == UNKNOWN_TYPE)
        writeDataToSerial(...);                         // ⑥ 谁都没接 → 回 "AT not support" + ERROR
    pthread_mutex_unlock(&serial.fd_mutex);             // ⑦ 释放锁
}
```

- **为什么必须加锁**：四个通道是四个线程，可能同时收到指令。不加锁的话，`which_device` 会被别的线程改掉，响应就写错通道；指令执行本身也可能互相踩。锁保证一条指令从进来到回包是原子的。
- **bypass 模式**（`test_mode_switch_command_or_bypass()`）：`AT+BK_MODE_SWITCH` 可把串口切到 bypass（指令直通外设、atcid 不解析）；切换时 `set_port_bypass()` / `set_port_atcid()` 重设 termios 参数。

## 五、process_cmd_line：宏控平台 + 指令表

### 5.1 平台宏控

各平台一份 `.mk` 文件（如 `Android_qcom.mk`、`Android_mtk.mk`、`Android_samsung.mk`、`Android_unisoc.mk`）：

```make
LOCAL_CFLAGS += -DFACTORY_PRODUCT_SOLUTION_QCOM
```

`-D` 在编译期定义宏，`#ifdef FACTORY_PRODUCT_SOLUTION_QCOM` 的代码块才会被编进来。同一份源码，不同平台编出不同的指令集。

### 5.2 分发顺序

`process_cmd_line()` 按顺序尝试各 handler，谁返回 1 谁处理：

1. `tool_test_app_command` → `mtk_command_hdlr` → `qcom_command_hdlr` → `samsung_command_hdlr`
2. → `unisoc_command_hdlr` → `qcom_samsung_command_hdlr` → 平台自有 `command_hdlr`
3. → 平台自有 `aftersale_command_hdlr` → `user_command_hdlr` → `special_command`
4. → 都不匹配：转发 modem（`samsung_write_to_modem` / `send_command_to_modem_mtk` / `unisoc`）
5. → 再不行：返回 `UNKNOWN_TYPE`

### 5.3 每个 handler 都是同一个套路（以 `qcom_command_hdlr()` 为例）

```c
get_cmd_head(line, cmd_head, ...);                    // ① 解析 "=" / "?" 之前的命令头
for (i = 0; i < table_size; ++i)                      // ② 线性扫描指令表
    if (strcmp(cmd_head, qcom_cmd_table[i].cmdName) == 0) {   // ③ 执行
        ret = qcom_cmd_table[i].cmd_handle_func(buffer, optype, response);
        record_test_result(line);                     // ④ 记录测试结果（自检用）
        writeDataToSerialByResponseType(line, response, ret);
        if (callback_func && ret == AT_OK) callback_func(buffer);   // ⑤ 回调
    }
```

**指令表元素** `cmd_item_t`：

| 字段 | 含义 |
|---|---|
| `cmdName` | 指令头，如 `"AT+BKMT"` |
| `opType` | 操作类型（`AT_ACTION_OP` / `AT_READ_OP` / `AT_SET_OP` …） |
| `cmd_handle_func` | 执行函数，返回 `ATRESPONSE_t`（`AT_OK` / `AT_ATOK` / `AT_ERROR` …） |
| `callback_func` | 执行成功后的回调（可选） |

加一条新 AT 指令 = 写一个 `cmd_handle_func` + 在对应平台的指令表里加一行。

> 注意：**指令名里的语义（写）不等于代码里实际执行的动作（先读）**——`cmd_handle_func` 内部是「取 → 验 → 写」三段，前面任何一段失败，后面的“写”根本不会执行。

## 六、响应写回

`writeDataToSerialByResponseType()` 按 `ATRESPONSE_t` 拼出状态串（OK / ERROR / ATOK / ATNG …），组装成三段式：

```
\r\n + 正文 + \r\n + 状态串 + \r\n
```

再交给 `writeDataToSerial()`：按 `serial.which_device` 写回指令来的那个通道——UART → `write(fd_uart)`，USB → `write(fd_vcom)`，SOCKET → `send(fd_socket_client)`，SOCKET_LOCAL → `send(fd_local_client)` 后关闭。

最后 `saveCommand2File()` 把指令带时间戳追加到 `/cache/recovery/last_atcmd0`（满 500K 轮转到 `last_atcmd1`；敏感指令走黑名单脱敏）。

> 排查时 `last_atcmd0/1` 是第一手资料：它记录了指令原文和时间戳。注意响应本身可能被截断（长字符串会截），所以回给测试台的完整响应要看测试台的 `port->read` 日志。
