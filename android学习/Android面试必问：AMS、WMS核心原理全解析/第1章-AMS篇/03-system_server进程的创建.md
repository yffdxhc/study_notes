# 03 system_server 进程的创建

> **逐字稿**：`..\..\..\..\稿子\android学习\Android面试必问：AMS、WMS核心原理全解析\Android面试必问_AMS、WMS核心原理全解析 - P3 3.system_server进程的创建.doc`
> **总结记录**：`..\..\..\..\稿子\android学习\Android面试必问：AMS、WMS核心原理全解析\【已总结】Android面试必问_AMS、WMS核心原理全解析 - P3 3.system_server进程的创建.md`
> 上一讲：[02 zygote 的启动流程](02-zygote的启动流程.md)｜下一讲：[04 ATM 和 AMS 的启动流程](04-ATM和AMS的启动流程.md)
> 导读：[00 导读与规范](../00-导读与规范.md)
> **值得回看**：老师**在纸上画图**演示 fork 前是"一个细胞"、fork 后变"两个一模一样的细胞"，以及 CPU 逐行执行到 fork 那一行的瞬间

---

## 这一讲讲什么

**`system_server` 是 `zygote` 在启动过程中 `fork` 出来的子进程**；它出生后执行 `SystemServer.main()`，把 AMS、WMS、PKMS 等近百个系统服务启动起来。

这一讲跟的就是这条线：**zygote 怎么 fork 出它 → fork 之后怎么区分父子 → 子进程怎么走到 `SystemServer.main()`**。

**一句话主线**：

```text
zygote（父进程）：ZygoteInit.main()
   └─ ZygoteInit.forkSystemServer()        ← 准备参数
        └─ Zygote.forkSystemServer() → nativeForkSystemServer() → fork()   ★ 创建发生在这里
             ├─ 父进程（zygote）：Zygote.forkSystemServer() 返回子进程 PID
             │      → ZygoteInit.forkSystemServer()：return null
             │      → 回到 ZygoteInit.main() → runSelectLoop()（等后续 fork 请求）
             └─ 子进程（system_server）：Zygote.forkSystemServer() 返回 0
                    → ZygoteInit.forkSystemServer()：return handleSystemServerProcess(parsedArgs)
                    → 得到 Runnable r；回到 ZygoteInit.main()：r != null → r.run()
                    → 反射 SystemServer.main()（启动系统服务）
```

按图从上往下读：

1. **创建**：zygote 在 [`ZygoteInit.main()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=832) 里调 [`forkSystemServer()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=717)；它准备参数后调 [`Zygote.forkSystemServer()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/Zygote.java;l=461) → [`nativeForkSystemServer()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/Zygote.java;l=476) → [`fork()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/jni/com_android_internal_os_Zygote.cpp;l=1115)。**system_server 就是这里 fork 出来的子进程**。
2. **分岔**：`Zygote.forkSystemServer()` 让父子看到不同的返回值——父进程拿到子进程 PID，子进程拿到 0；到了上层的 [`ZygoteInit.forkSystemServer()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=717)，它的返回类型变成 `Runnable`：父进程走 [`return null` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=802)，回 `ZygoteInit.main()` 走 [`runSelectLoop()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteServer.java;l=424)；子进程的 [`pid == 0` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=793) 成立，走 [`return handleSystemServerProcess(parsedArgs)` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=799)，这个返回值就是 `Runnable`。
3. **子进程启动**：子进程回到 `ZygoteInit.main()`，[`r != null` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=924) → [`r.run()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=925)，里面用反射调 [`SystemServer.main()` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/services/java/com/android/server/SystemServer.java;l=407)。

> 读图注意：**跨进程发生的事只有一次**——fork（`ZygoteInit.main()` 的 zygote → system_server）。fork 之后，父进程里的箭头都是 zygote 进程内的函数调用，子进程里的箭头都是 system_server 进程内的函数调用。

**下面几节怎么串**：**一** 把创建链展开 → **二** 解释 fork 之后怎么区分父子 → **三** 子进程 `r.run()` 里的反射 → **四** 用图收束两条路 → **五** 名字。

---

## 一、创建链：`system_server` 是怎么 fork 出来的

### 1.1 谁创建谁

| 角色 | 是谁 | fork 之后做什么 |
|---|---|---|
| **父进程** | zygote | `runSelectLoop()`，等后续 fork 请求 |
| **子进程** | system_server | 执行 `SystemServer.main()`，启动系统服务 |

**创建动作是 `fork()`**：zygote 把自己复制一份，两份代码一模一样，从 `fork()` 之后接着往下执行。所以 system_server 不是"重新启动一个程序"，而是 zygote 的子进程副本；父子从 `fork()` 的返回值开始分开（见二）。

### 1.2 调用链

```text
ZygoteInit.main()                    （zygote 进程）
   ↓
ZygoteInit.forkSystemServer()        ← 准备 system_server 参数
   ↓
Zygote.forkSystemServer()            ← 调 nativeForkSystemServer() → fork()
   ↓
fork()
   ├─ 父进程：Zygote.forkSystemServer() 返回子进程 PID
   │         → ZygoteInit.forkSystemServer()：return null
   │         → 回到 ZygoteInit.main() → runSelectLoop()
   └─ 子进程：Zygote.forkSystemServer() 返回 0
             → ZygoteInit.forkSystemServer()：return handleSystemServerProcess(parsedArgs)
             → 得到 Runnable → 回到 ZygoteInit.main()：r != null → r.run() → SystemServer.main()
```

- `ZygoteInit.forkSystemServer()` 在 **`ZygoteInit`** 里，负责准备参数；真正做 fork 的是它调用的 `Zygote.forkSystemServer()`。
- 父进程（zygote）和子进程（system_server）对应的是 **`ZygoteInit.forkSystemServer()` 里两个不同的 `return`**：父走 `return null;`，子走 `return handleSystemServerProcess(parsedArgs);`；返回值都赋给 `ZygoteInit.main()` 里的 `Runnable r`。
- **两个同名方法别混**：`Zygote.forkSystemServer()` 返回 `int`（父：子进程 PID；子：0）；`ZygoteInit.forkSystemServer()` 返回 `Runnable`（父：`null`；子：非空）。
- 这个 `Runnable` 只在 `pid == 0` 的分支里创建——下面 2.3 会把它作为"第二种区分方式"。

---

## 二、fork 之后：父子代码一样，怎么区分

### 2.1 `fork()` 的返回值规则（**老师强调的核心**）

| 在哪 | `fork()` 返回什么 | 含义 |
|---|---|---|
| **父进程** | **子进程的 PID**（> 0） | "我生了一个 PID 是 xxx 的孩子" |
| **子进程** | **0** | "我是被生出来的那个"（0 是**无效值/占位**，没有实际含义） |

> 老师原话的意思：**这个返回值不是"有理由的设计"，而是 `fork` 这个函数本身的约定** —— 它的存在就是为了让两个进程**能区分自己是谁**。

### 2.2 为什么必须能区分

fork 之后是"**双胞胎**"：两块**完全一样**的代码，都要接着往下执行。但它们的**任务不同**：

| 进程 | 接下来干什么 |
|---|---|
| **父进程（zygote）** | 回到 `runSelectLoop`，**死循环等消息**（等有人来"要进程"） |
| **子进程（system_server）** | 去**启动 AMS / WMS / PKMS 等近百个系统服务** |

> 如果分不出来，"启动服务的那个进程"和"等消息的那个进程"就混在一起了。

### 2.3 第二种区分：`r != null`（`Runnable`）

`ZygoteInit.forkSystemServer()` 的返回类型是 **`Runnable`**（父进程拿到 `null`，子进程拿到 `handleSystemServerProcess()` 返回的对象）。

> 关键在于：**它只在子进程里被创建**（因为在 `if (pid == 0)` 分支里），所以在父进程里是 `null`。
>
> 于是代码用 `r != null` 就能判断"我是不是子进程" —— **这是第二种区分方式，和 `pid == 0` 等价**。

| 进程 | `r` | 后续 |
|---|---|---|
| **子进程** | `Runnable` 对象（非空） | `r.run()` → 启动 system_server |
| **父进程** | **null** | 跳过，走 `runSelectLoop` |

### 2.4 类比（老师用的）

受精卵分裂成两个细胞 → 两个细胞**看起来一样**，但后续**分裂方向不同**。fork 也是：复制出两份，然后**各走各的路**。

---

## 三、`r.run()` 里做了什么：反射调 `SystemServer.main`

> 承接 1.2 的子进程分支：子进程拿到 `Runnable` 之后，回到 `ZygoteInit.main()` 执行 `r.run()`——这一步才真正进 `SystemServer.main()`。

### 3.1 关键手法：反射

```java
// 伪代码
Class<?> cl = Class.forName("com.android.server.SystemServer");
Method main = cl.getMethod("main", String[].class);
// ↓ 注意：这里只是"拿到方法"，还没执行
// 执行放在 run() 里
main.invoke(null, args);
```

**两个步骤要分清**（老师特意强调）：

| 步骤 | 在哪做 |
|---|---|
| **拿到** `Method` 对象 | 创建 `Runnable` 时 |
| **执行** `main` 方法 | `Runnable.run()` 里 |

### 3.2 为什么这里要用反射

> 因为此刻还没法直接 `new SystemServer().main()` —— 它是通过**类名字符串**来定位入口的，反射是"**按名字找方法再调用**"的标准手段。

---

## 四、两条路在这里分开

![fork 之后父子分岔](.img/03-fork父子分岔.svg)

---

## 五、`system_server` 这个名字（易混）

| 写法 | 是什么 |
|---|---|
| **`system_server`**（小写，下划线） | **进程名**（`ps` 里看到的） |
| **`SystemServer`**（大写，驼峰） | **类名**（`com.android.server.SystemServer`） |

> 老师原话：这两个**指的是同一个东西**，只是"进程名"和"类名"两种写法。

---

## 源码落点

| 环节 | 位置（`android11-release`，行号 2026-12-16 核对） |
|---|---|
| **`ZygoteInit.main()`** —— 调 `forkSystemServer()`（920）、`r.run()`（925） | [ZygoteInit.java:832 ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=832) |
| **`ZygoteInit.forkSystemServer()`** —— 组装参数并调 `Zygote.forkSystemServer()`；`pid == 0` 时返回 `handleSystemServerProcess()` 的 `Runnable`，父进程返回 `null`（802） | [ZygoteInit.java:717 ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=717) |
| **`Zygote.forkSystemServer()`** —— Java 侧 fork 入口 | [Zygote.java:461 ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/Zygote.java;l=461) |
| **`nativeForkSystemServer()`** —— JNI 层；`ForkCommon()` 里调 `fork()`（1115） | [Zygote.java:476 ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/Zygote.java;l=476) ／ [com_android_internal_os_Zygote.cpp:2074 ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/jni/com_android_internal_os_Zygote.cpp;l=2074) |
| **`ZygoteInit.handleSystemServerProcess()`** —— 子进程分支 | [ZygoteInit.java:501 ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteInit.java;l=501) |
| **`ZygoteServer.runSelectLoop()`** —— 父进程回到这里等后续 fork 请求 | [ZygoteServer.java:424 ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/core/java/com/android/internal/os/ZygoteServer.java;l=424) |
| **`SystemServer.main()` → `run()`** —— 反射落到这里 | [SystemServer.java:407 ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/services/java/com/android/server/SystemServer.java;l=407) ／ [`:674` ↗](https://cs.android.com/android/platform/superproject/+/android11-release:frameworks/base/services/java/com/android/server/SystemServer.java;l=674) |

> 看 `forkSystemServer` 时重点找 **`pid == 0`** 那个分支——它就是"我是子进程"的判定。
>
> 上面的链接固定到课程版本 `android11-release`，行号于 2026-12-16 核对；`aosp-main` 的行号会漂移。
>
> **Android 17 对照（2026-12-16）**：本讲正文按 Android 11 讲解。对照 `android11-release` 与 `android-17.0.0_r1`，主链路不变（`ZygoteInit.main()` → `forkSystemServer()` → `Zygote.forkSystemServer()`；`pid == 0` → `handleSystemServerProcess()` 返回 `Runnable` → `r.run()` → 反射 `SystemServer.main()`），但内部实现有变化：`forkSystemServer()` 的参数改为走 `ZygoteCommandBuffer` 解析，能力集去掉 `CAP_SYS_MODULE`、加入 `CAP_MAC_ADMIN`，附加组加入 3005、3012，内存标记改用 `nativeSupportsMemoryTagging()` 相关逻辑；`handleSystemServerProcess()` 不再调 `performSystemServerDexOpt()`，classloader 改用 `getOrCreateSystemServerClassLoader()`，`zygoteInit()` 多传 `mEnabledCompatChanges`。`Zygote.forkSystemServer()` / `RuntimeInit.findStaticMain()` / `SystemServer.main()` 未变。

---

## 易错点

| 易错点 | 正确理解 |
|---|---|
| 以为子进程的 `fork` 返回值是"自己的 PID" | 子进程返回 **0**；父进程返回**子进程的 PID** |
| 以为返回 0 有特殊含义 | 0 就是个**无效值/占位**，只为区分 |
| 把两个 `forkSystemServer()` 当成同一个返回 | `Zygote.forkSystemServer()` 返回 `int`（父：子 PID；子：0）；`ZygoteInit.forkSystemServer()` 返回 `Runnable`（父：`null`；子：非空） |
| 以为 `r.run()` 只是"跑个线程" | 它是在**子进程**里执行 `SystemServer.main()` |
| 把反射"拿到 Method"当成"已经执行" | **拿到是拿到，执行在 `run()` 里** |
| 把 `system_server` 和 `SystemServer` 当两个东西 | 一个是进程名、一个是类名，**同一个** |
| 以为父子进程 fork 后代码不同 | **fork 出来的代码一模一样**，靠返回值分岔 |

---

## 自检清单

> 用法：不查资料能说出/做到就打勾。勾不上的，箭头指向该去读哪一节。

- [ ] 能说出 `system_server` 是谁、在哪一步被创建 → 一
- [ ] 能背出从 `forkSystemServer` 到 `r.run()` 的调用链 → 1.2
- [ ] 能说出 `fork()` 在父进程和子进程里**分别返回什么** → 2.1
- [ ] 能分清 `Zygote.forkSystemServer()`（返回 int pid）和 `ZygoteInit.forkSystemServer()`（返回 Runnable） → 1.2
- [ ] 能解释为什么必须区分父子进程（两者任务不同） → 2.2
- [ ] 能说出 `pid == 0` 和 `r != null` 是**同一件事的两种判断** → 2.3
- [ ] 能说清反射"拿 Method"和"执行 main"**分别在哪一步** → 三
- [ ] 能画出 fork 之后父子两条路的分岔图 → 四
- [ ] 能分清 `system_server`（进程名）和 `SystemServer`（类名） → 五

---

## 一句话记忆

> **`system_server` 是 zygote 在 `ZygoteInit.main()` 里 fork 出来的子进程；`Zygote.forkSystemServer()` 返回 int（父拿子进程 PID、子拿 0），`ZygoteInit.forkSystemServer()` 返回 Runnable（父 `null`、子非空）。**
>
> **父（zygote）`r == null` → 回 `runSelectLoop()`；子（system_server）`r.run()` 里反射调 `SystemServer.main()`，启动近百个系统服务。**

> 📌 **本篇文稿坑 3 处**：`system_server`、`Zygote`、`pid == 0` —— 见[口误表](../../../辅助稿/口误表.md#03-systemserver-进程的创建)
