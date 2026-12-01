# AT 指令通道：公开资料对照

> 整理：2026-12-01
> 类型：在岗学习 / 工模 · 资料索引与对照
> 配套：[AT指令链路-atcid.md](AT指令链路-atcid.md)
> 用途：**手上没有内部源码时，用公开资料把"机制"补厚**
> 说明：本文只引用**公开发布**的代码与文档，不含公司源码、日志、包名

---

## 0. 一句话结论

> 工模 `atcid` 的四件套——**读线程 / 一把锁 / 命令表 / 响应类型**——在 AOSP 里有一份**结构同构**的公开实现：
> `hardware/ril/reference-ril/atchannel.c`。
>
> **所以"机制层"不依赖公司源码就能精进**；公司源码只补两样东西：**表里有什么**、**项目开了哪些宏**。

### 为什么这很重要

笔记如果只写"我们怎么做的"，读到一定程度就停了。加上"**别人怎么做的**"，才能判断：

| 判断 | 依据 |
|---|---|
| 这是**必然设计**还是**历史包袱** | AOSP 里同样这么写 → 必然 |
| 这是**平台能力**还是**项目定制** | MTK 设备树里有 → 平台 |
| 这是**标准 AT** 还是**自造语义** | AOSP 的响应类型里没有 → 自造 |

---

## 一、按贴近度排的清单

| 贴近度 | 资料 | 补什么 |
|---|---|---|
| ★★★★★ | AOSP [`reference-ril/atchannel.c`](https://cs.android.com/android/platform/superproject/main/+/main:hardware/ril/reference-ril/atchannel.c) + `atchannel.h` | **整个 AT 通道的实现范式**：开通道、读线程、命令表、响应类型、错误码 |
| ★★★★☆ | MTK `atcid.te` / `atci_service.te`（在 AOSP 公开设备树里） | atcid 在系统里的**位置**：init 服务、SELinux 域、能碰哪些 socket |
| ★★★★☆ | 公开 vendor 树的 `atcid.rc` | 它是**怎么被拉起来的**：service 定义、socket、property 触发 |
| ★★★☆☆ | MTK `atci/1.0` HIDL 接口（`IAtcid`） | 对上层暴露的**接口形态** |
| ★★★☆☆ | 高通 ATCOP / MTK META 资料 | **命令最终谁执行**（Modem 固件里的命令表） |
| ★★☆☆☆ | `termios(3)` man page、《Serial Programming Guide》 | 串口配置的真实语义 |
| ★★☆☆☆ | source.android.com 的 RIL 章节 | `rild` 的职责，对上 atcid 为什么碰 `gsmrild_socket` |

---

## 二、AOSP `atchannel`：逐项对照

### 2.1 四件套全对上了

| 工模 `atcid` | AOSP `atchannel` | 位置 |
|---|---|---|
| `uart_init()` 里 `pthread_create(..., uart_thread, ...)` | `at_open()` 里 `pthread_create(&s_tid_reader, ..., readerLoop, ...)` | [atchannel.c:572 / 589](https://cs.android.com/android/platform/superproject/main/+/main:hardware/ril/reference-ril/atchannel.c;l=572) |
| `uart_monitor()`：`select` + `read` 死循环 | `readerLoop()`：读 fd、拆行、分派 | [atchannel.c:430](https://cs.android.com/android/platform/superproject/main/+/main:hardware/ril/reference-ril/atchannel.c;l=430) |
| `serial.fd_mutex`（串行化三条通道） | `s_commandmutex`（注释原话：*prevent multiple writer threads from calling at_send_command_full_nolock*） | [atchannel.c:68](https://cs.android.com/android/platform/superproject/main/+/main:hardware/ril/reference-ril/atchannel.c;l=68) |
| `AT_OK` / `AT_ERROR` / `AT_ATOK` / `AT_ATNG` | `NO_RESULT` / `SINGLELINE` / `MULTILINE` | [atchannel.h:47–50](https://cs.android.com/android/platform/superproject/main/+/main:hardware/ril/reference-ril/atchannel.h;l=47) |
| 返回 `-1` + `errno` | `AT_ERROR_CHANNEL_CLOSED (-3)`、`AT_ERROR_INVALID_RESPONSE (-6)` | [atchannel.h:41](https://cs.android.com/android/platform/superproject/main/+/main:hardware/ril/reference-ril/atchannel.h;l=41) |

> **"一把大锁"这条尤其值得看**：AOSP 也是这么干的。说明在"多线程写同一个 AT 通道"这个约束下，**串行化是必然，不是偷懒**。

### 2.2 差异才是有信息量的

| 维度 | 工模 `atcid` | AOSP `atchannel` | 差异说明什么 |
|---|---|---|---|
| **交互模型** | **被动收 + 分发**：谁来处理谁，立刻回 | **请求-响应**：`at_send_command_*()` 后阻塞等 `sp_response->finalResponse` | atcid 面向"外部工具发命令"；atchannel 面向"上层要 Modem 办事" |
| **调用方** | 夹具 / PC 工具（串口、USB、socket） | `rild`（RIL 请求转发） | 一个对外，一个对内 |
| **通道数** | 3 条（UART / VCOM / socket），靠 `which_device` 分流 | 1 个 fd，一条通道一个实例 | atcid 多一层"回哪去"的判断 |
| **响应语义** | 业务化：`ATOK`/`ATNG` = 测试项通过/不通过 | 协议化：单行 / 多行中间响应 + 最终 `OK`/`ERROR` | 工模在标准 AT 上**又包了一层业务语义** |
| **超时** | 没有显式超时，靠 `select` 阻塞 + 链路断开事件 | `at_send_command_full_nolock` 里带 `timeout`，超时返回 | 一个"服务器式"，一个"客户端式" |

### 2.3 `atchannel` 里值得学的三个写法

| # | 写法 | 为什么好 | 对应到工模 |
|---|---|---|---|
| ① | **把"最终响应"和"中间响应"分开**：`ATResponse.finalResponse`（OK/ERROR）与 `p_intermediates`（中间行） | 上层不用自己判断"这行是数据还是结束符" | 工模把 `AT_OK` / `AT_ATOK` 混在一层 switch 里，回包逻辑和业务语义耦合 |
| ② | **把"通道状态"编码进错误码**：`AT_ERROR_CHANNEL_CLOSED` 而不是 `-1` | 调用方能区分"命令错"和"通道没了" | 工模的 `readCount <= 0` 复用成"断链事件"，靠"空命令"传信号，隐晦 |
| ③ | **开通道时把消费者一起传进来**：`at_open(fd, ATUnsolHandler h)` | 通道不关心谁来处理 URC，解耦 | 工模的处理函数写死在 `dispatch_command` 里 |

---

## 三、MTK 侧：证据在 AOSP 公开树里

### 3.1 `atcid.te`（已核实存在，79 行）

来源：[`device/mediatek/wembley-sepolicy/non_plat/atcid.te`](https://android.googlesource.com/device/mediatek/wembley-sepolicy/+/refs/heads/main/non_plat/atcid.te)

```te
# Policy File of /vendor/bin/atcid Executable File
type atcid, domain;
type atcid_exec, exec_type, file_type, vendor_file_type;

init_daemon_domain(atcid)
set_prop(atcid, vendor_mtk_persist_service_atci_prop)
allow atcid block_device:dir search;
allow atcid gsmrild_socket:sock_file write;     ← 关键
```

**最后一行说明了什么**：

> `atcid` 要写 **`gsmrild_socket`**。
> 也就是——**需要 Modem 处理的 AT 命令，是 atcid 转给 rild 的**。

这正好对上"AT 命令三类分流"：native 自己处理 / 转 rild 给 Modem / 转 frameworks 给 Java。

### 3.2 同族的其它证据

| 资料 | 看到什么 |
|---|---|
| [`atci_service.te`](https://android.googlesource.com/device/mediatek/wembley-sepolicy/+/refs/heads/main/non_plat/atci_service.te) | 另一个 daemon `/vendor/bin/atci_service`，`allow ... mediaserver:binder call`（触摸工具），跑在独立 SELinux 域 |
| [公开 vendor 树的 `atcid.rc`](https://git.rheydskey.org/Folie_Android/vendor-tree-blackview-bv6600/src/commit/e8277e20a2a336db3ba8ed50c6607a2cacd45b3e/proprietary/vendor/etc/init/atcid.rc) | `service atcid-daemon-u /vendor/bin/atcid`；`socket adb_atci_socket stream 660 radio system`；靠 property 触发（`persist.vendor.service.atci.autostart=1`、`...atm_mode=1`） |
| [android_vendor_mediatek_interfaces](https://github.com/AOSPA-2e/android_vendor_mediatek_interfaces) | `atci/1.0` 的 HIDL 接口 `IAtcid` |
| [某设备 sepolicy 树](https://github.com/dotOS-Devices/android_device_motorola_woods/tree/dot-n/sepolicy) | 同时有 `atcid.te` / `atci_service.te` / `atcp.te` → 这套东西在 MTK 设备树里是标配 |

> **意义**：`atcid` 不是某个项目的孤儿进程，它在 **init / SELinux / HIDL** 三层都有一等公民身份。
> 这一点在笔记里只写了"main 函数怎么跑"，是**缺环**——补上"它在系统里怎么被拉起、能碰什么"，才算完整。

---

## 四、命令最终去哪：Modem 侧

| 平台 | 资料 | 说明 |
|---|---|---|
| 高通 | [ATCoP（AT Command Processor）](https://www.shuzhiduo.com/A/l1dy99bgde/) | modem 固件里的 AT 实现；命令表在 `dsatctab.c` / `dsatetsictab.c` |
| MTK | [MauiMETA / META 模式](https://wenku.csdn.net/doc/6e7zu2aqwe) | 工厂模式走 `AT+EGMR`、`AT%IMEI` 这类命令，需要 VCOM 驱动 + Meta Mode |

> **一句话**：Android 侧的 atcid 只是**分拣 + 转发**，真正的命令实现在 Modem 固件里。
> 所以工模那张命令表，本质是"**哪些留给自己、哪些转走**"的分拣表。

---

## 五、底层：串口与多路复用

| 资料 | 补什么 |
|---|---|
| [`termios(3)` man page](https://manpages.ubuntu.com/manpages/resolute/man3/termios.3.html) | `tcgetattr` / `tcsetattr` 的完整语义：**改了 `termios` 不 `tcsetattr` 等于没改** |
| 《Serial Programming Guide for POSIX Operating Systems》（Michael Sweet） | 串口编程经典：`VMIN`/`VTIME`、`ICANON`、原始模式——解释"为什么工模要关回显和行缓冲" |
| [`select(2)`](https://man7.org/linux/man-pages/man2/select.2.html) / `poll` / `epoll` | `nfds = maxfd + 1`、返回 0/‑1/正数的语义、fd 多时该换 `poll` |
| [source.android.com · RIL](https://source.android.com/docs/core/connect/ril) | `rild` 的职责——对上"atcid 为什么碰 `gsmrild_socket`" |

`termios` 关键字段速查：

| 字段 | 管什么 | 工模为什么要动它 |
|---|---|---|
| `c_lflag` | 本地模式（`ICANON` 行缓冲、`ECHO` 回显） | 必须关——否则驱动替你攒行、替你回显，AT 就乱了 |
| `c_cflag` | 波特率、数据位、停止位、校验位 | 夹具按固定波特率发，配错就收乱码 |
| `c_cc[VMIN]/VTIME` | 读的阻塞行为 | 控制"读多少字节才返回"，影响拆包策略 |
| `c_iflag` / `c_oflag` | 输入/输出处理（如 `\n` 转换） | 关掉转换，保证字节级透传 |

---

## 六、公开资料补不上的三样（**只能回公司看**）

| 补不上 | 在哪 | 怎么补 |
|---|---|---|
| 命令表的**具体内容** | `qcom_cmd_table` 数组 | 对照笔记第五节的结构，逐项抄"命令头 + opType + 处理函数" |
| `record_test_result` 的**落盘格式** | 记测试结果那个函数 | 看它写哪个文件、什么格式（决定产线怎么读） |
| **项目宏组合** | `Android.mk` / `Android.bp` 的 `LOCAL_CFLAGS` | 看每个项目开了哪些 `-DFACTORY_*` |

> **注意**：这三样补的是**内容**，不是**结构**。结构——也就是"这张表长什么样、什么时候查、谁来回包"——公开资料已经够了。

---

## 七、怎么用这份清单（三个动作）

1. **读 `atchannel.c` 的 `readerLoop` + `at_send_command_full_nolock`**（约 300 行）
   → 对照工模的 `uart_monitor` + `dispatch_command`，看"读线程"和"命令-响应配对"还能怎么写。
2. **用 `atchannel.h` 的响应类型重写笔记里"响应类型"那节**
   → 把 `AT_OK/AT_ATOK` 和 `SINGLELINE/MULTILINE` 摆在一起，就看出"业务语义套在协议语义上"这件事。
3. **把 `atcid.te` 那几行抄进笔记的"启动"一节**
   → 补上"谁拉起它、它在哪个域、能碰哪些 socket"，这是原来缺的那一环。

---

## 附：链接总表

| # | 是什么 | 链接 |
|---|---|---|
| 1 | AOSP `atchannel.c` | https://cs.android.com/android/platform/superproject/main/+/main:hardware/ril/reference-ril/atchannel.c |
| 2 | AOSP `atchannel.h` | https://android.googlesource.com/platform/hardware/ril/+/refs/heads/main/reference-ril/atchannel.h |
| 3 | MTK `atcid.te` | https://android.googlesource.com/device/mediatek/wembley-sepolicy/+/refs/heads/main/non_plat/atcid.te |
| 4 | MTK `atci_service.te` | https://android.googlesource.com/device/mediatek/wembley-sepolicy/+/refs/heads/main/non_plat/atci_service.te |
| 5 | `atcid.rc`（公开 vendor 树） | https://git.rheydskey.org/Folie_Android/vendor-tree-blackview-bv6600/src/commit/e8277e20a2a336db3ba8ed50c6607a2cacd45b3e/proprietary/vendor/etc/init/atcid.rc |
| 6 | MTK `atci/1.0` 接口 | https://github.com/AOSPA-2e/android_vendor_mediatek_interfaces |
| 7 | 设备 sepolicy 树（含 atcp.te） | https://github.com/dotOS-Devices/android_device_motorola_woods/tree/dot-n/sepolicy |
| 8 | ATCoP 解析（高通 AT 实现） | https://www.shuzhiduo.com/A/l1dy99bgde/ |
| 9 | MauiMETA / META 模式 | https://wenku.csdn.net/doc/6e7zu2aqwe |
| 10 | `termios(3)` | https://manpages.ubuntu.com/manpages/resolute/man3/termios.3.html |
| 11 | `select(2)` | https://man7.org/linux/man-pages/man2/select.2.html |
| 12 | Android RIL 架构 | https://source.android.com/docs/core/connect/ril |

**两条待补的线索**（我没能完整读到）：

| 线索 | 状态 |
|---|---|
| CSDN《Android ATCID 客制化 AT 命令》 | 标题/摘要显示：ATCID 处理的命令分 **3 类**（Modem / native / Java）。正文被反爬挡住，**未逐字核实** |
| 知网《Android AT Command Introduction》（2017，以 MTK 为例） | 讲"AT 测试框架 + 客制化"，需机构账号，**未读** |

> 这两条如果以后能读到，可以补进第二节——尤其"三类分流"那张图，正好补上 atcid 与 rild 的分工。

---

## 附：一句话记忆

> **AOSP 给范式（`atchannel`），MTK 给位置（`atcid.te`），Modem 给实现（ATCoP / META），man page 给细节（`termios`）。**
>
> **内部源码只补"表里有什么"，公开资料补"为什么是这样"。**
