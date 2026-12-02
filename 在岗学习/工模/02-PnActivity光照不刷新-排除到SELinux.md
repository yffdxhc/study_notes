# 工模 PnActivity 光照不刷新：一路排除到 SELinux

> 整理：2026-12-03
> 类型：在岗学习 / 工模 · 案例复盘（显示不刷新类）
> 素材：一次定位记录。**已脱敏**：厂商前缀（`xxx_em_svr` / `xxx_sensor_factory_test`）、项目号、内网链接、真实日志行已去掉，日志只留形状
> 配套：[01-相机补光测试-节点不存在.md](01-相机补光测试-节点不存在.md)、[03-工模架构-分层与启动.md](03-工模架构-分层与启动.md)

---

## 0. 一句话结论

> 页面上 `Light:` 一直是灰色、`Proximity:` 不刷新，**看起来像 UI 逻辑问题**；
> 一路排除（颜色阈值 → 消息来源 → Handler 分支 → 传感器任务）之后，根因是
> **JNI 调用 `sensor_factory_test()` 返回 -1 —— 因为 SELinux 没给 App 访问那个 HIDL 服务的权限**。

**这类"UI 不动"的问题，最贵的不是改，是排除。**

---

## 一、现象

| 看到什么 | 期望 |
|---|---|
| `Light: 34.125` 显示**灰色**（#666666） | 光照低于阈值时应该是**绿色** |
| `Proximity:` 不随遮挡变化 | 遮挡时变色/变值 |
| 页面上还多了一块 `reboot time` 显示 | 该项目本不该有 |

三条线索里，**前两条是同一个根因，第三条是另一个问题**（见第五节）。

---

## 二、先怀疑颜色逻辑（排除）

`onSensorChanged` 里负责设置文本和颜色：

```java
if (event.sensor.getType() == Sensor.TYPE_LIGHT) {
    if (isUnderDisplayLight()) {                 // 屏下光感：取 values[1]
        mLightSensorValue = (int) event.values[1];
    } else {                                     // 普通光感：取 values[0]
        mLightSensorValue = (int) event.values[0];
    }
    mTextView2.setText("Light: " + mLightSensorValue);

    if (mLightSensorValue <= LIGHT_TRIGGER_VALUE) {
        mTextView2.setTextColor(Color.GREEN);
    } else {
        mTextView2.setTextColor(Color.parseColor("#666666"));
    }
}
```

阈值 `LIGHT_TRIGGER_VALUE` 是**静态量**，从属性读（默认 20）：

```java
String value = PropertiesUtil.get().readString("SHT_TIME_LIGHT", "20");
LIGHT_TRIGGER_VALUE = Integer.valueOf(value);
```

日志里 `TYPE_LIGHT.values[0]: 34.125` → **34 > 20 → 灰色是正确的**。

> ⚠️ 这里容易误判成 bug：**颜色逻辑本身没错**。真正的问题是"为什么值一直是 34.125 不动、为什么用户觉得该变绿"。

检查对 `mTextView2` 的所有操作，只有：定义、获取、设置可见、设置内容、设置颜色 —— **没有别处改它**。

**结论：不在 UI 层。**

---

## 三、再看"谁在改这两个 TextView"

两个 TextView 只在 `MESSAGE_SENSOE_TRIGGER` 分支里更新：

```java
else if (msg.what == MESSAGE_SENSOE_TRIGGER) {
    mTextView3.setText("Proximity: " + TestVal[0]);

    if (mProximityValue == 0) {
        mTextView3.setTextColor(Color.GREEN);
    } else {
        mTextView3.setTextColor(Color.parseColor("#666666"));
    }

    mTextView2.setText("Light: " + mLightSensorValue);

    // 折叠屏项目：后屏亮着的时候不跑传感器触发
    if (AppFeature.FOLD_SUPPORT && AppFeature.VERTICAL_FOLD_SUPPORT
        && !SystemUtil.isBackScreenShowing(mContext)) {
        sensorTrigger();          // ← 只在非折叠/正面时进
    } else {
        LogUtil.d(TAG, "fold project skip sensorTrigger");
    }
}
```

**关键推断**：页面能显示 `Light: 34.125`，说明这条消息**至少来过一次**；
但它没有继续刷新 → 要么消息不再来，要么来了但分支被跳过。

---

## 四、往上追：消息是谁发的

`MESSAGE_SENSOE_TRIGGER` 只有一个来源 —— `ProximityTask` 这个线程：

```java
private class ProximityTask extends Thread {
    public void run() {
        while (mPsRunning) {
            try {
                TestVal[0] = 10;
                if (judge_infrared) {                       // ← 关键开关
                    mEngineerSensorTest.sensorTest(PS_RAWDATA_TEST, result, arg, %);
                    result.getAllTestResult(TestVal, DefBase, MinBase, MaxBase);
                }
                Message msg = mHandler.obtainMessage();
                msg.what = MESSAGE_SENSOE_TRIGGER;
                msg.arg1 = (int) TestVal[0];
                mHandler.sendMessage(msg);                  // 每轮发一次
                Thread.sleep(500);
            } catch (Exception ex) {
                ex.printStackTrace();
            }
        }
    }
}
```

线程只由 `registerSensor()` 启动、`unregisterSensor()` 停止（后者把 `mPsRunning = false`）：

```java
void registerSensor() {
    ...
    mSensorManager.registerListener(lightSensorListener, mLightSensor, SensorManager.SENSOR_DELAY_NORMAL);
    mSensorManager.registerListener(proximityListener, mProxSensor, SensorManager.SENSOR_DELAY_NORMAL);

    String value = PropertiesUtil.get().readString("SHT_TIME_LIGHT", "20");
    LIGHT_TRIGGER_VALUE = Integer.valueOf(value);
    new ProximityTask().start();        // ← 这里启动
}
```

日志里 `registerSensor()` **打印了** → 注册流程正常进入 → **问题只可能在 `ProximityTask` 里**。

---

## 五、`reboot time` 是另一条线（先放一边）

页面上多出来的 `reboot time` 来自另一条消息链，**和光照刷新无关**，但当时混在一起容易被带跑：

| 消息 | 干什么 |
|---|---|
| `MESSAGE_SHOW_REBOOT_TEST_TIME` | `rebootTime = (currentTime - mLastRebootTime) / 1000`，显示"重启计时" |
| `MESSAGE_REBOOT_SHOW_BITMAP` | 显示重启测试位图 |
| `MESSAGE_MOVE_BITMAP` | 移动位图位置 |

谁发的：`getRebootShowInfo()` 取到 WiFi/BT mac 之后，依次发这两条消息；
页面侧 `onNewIntent` 解析 `pn` / `point` / `reboot` 三种 extra。

而 native 侧的重启自检（`reboot_self_check()`）是这么拉起页面的：

```c
// em_svr：开机自检
if (need_check && strcmp(need_check, "yes") == 0) {
    set_system_property(USER_MODE_PORT_PROP, "1");
    delete_property_file_item(LAST_SELF_CHECK_FILE, REBOOT_SELF_CHECK);
    set_system_property("sys.wizard_setup_lock", "1");

    char package[128];
    get_user_enginemode_package_name(pkg_name);
    snprintf(package, sizeof(package), "%s/PnActivity", pkg_name);

    startActivityFromAtcid(package, NULL, "--es reboot enter");     // ← 带 reboot 参数
    waitSecondsForProgLoaded(PROP_PNACTIVITY_STARTED, "y", 10);
} else {
    set_system_property(ACCESS_MAC_PROPERTY, "no");
}
```

**当时的结论**：`startActivityFromAtcid` 打的 extra 形式和 `onNewIntent` 里判断的键**对不上**，
所以"到底谁带了 `reboot` 意图"一时判断不了 → **先挂起，不影响主问题**。

> 这一段的价值不是结论，而是提醒：**一个页面上两个异常，未必同一个根因。先分开。**

---

## 六、回到 `ProximityTask`：把异常抓出来

`judge_infrared` 是 boolean，正常应为 false；但日志证明它进了 `if` 分支，
于是问题落在分支里的两行：

```java
mEngineerSensorTest.sensorTest(PS_RAWDATA_TEST, result, arg, %);         // 第一行：JNI
result.getAllTestResult(TestVal, DefBase, MinBase, MaxBase);              // 第二行：纯拷贝
```

| 行 | 干了什么 | 判断 |
|---|---|---|
| 第一行 | `sensorTest()` → **JNI** 调 `sensor_factory_test()`，返回 -1 | **可疑** |
| 第二行 | `getAllTestResult()` 只是把成员数组拷进入参数组，10 行赋值 | 无逻辑，不可能错 |

第二行代码长这样（纯赋值）：

```java
public int getAllTestResult(float[] TestVal, float[] DefBase, float[] MinBase, float[] MaxBase) {
    TestVal[0] = this.mTestVal[0];
    ...
    return this.mSuccess;
}
```

**排除第二行，锁定第一行。**

---

## 七、破局：JNI 返回 -1，去看 native 和权限

```java
public int sensorTest(int type, SensorTestResult result, int[] p_data, int len) {
    int ret = -1;
    try {
        loadNativeClass();
        ret = jniSensorTest(type, result, p_data, len);     // 进 native
    } catch (Exception e) {
        LogUtil.d(TAG, "Exception:" + e);
    } finally {
        return ret;                                          // ← 一直返回 -1
    }
}
```

日志显示 JNI 打点了、初始化也正常 → **说明是 native 里那一步失败**。

接下来两步：

```console
# 1) 先看 sensor 相关进程在不在
$ ps -A | grep sensor

# 2) 再看有没有权限拒绝
$ dmesg | grep avc        # 或 logcat 里搜 avc: denied
```

命中的是：

```
avc: denied { find } for service=…sensorfactory… scontext=u:r:platform_app:s0 …
```

**SELinux 没给 `platform_app` 访问 sensorfactory 服务的权限。**

修法就是在对应 sepolicy 里补一条：

```te
allow platform_app hal_sensorfactory_service:service_manager { find };
# 视实现还需要 read/open/getattr/write
```

加完编译刷机，`Light` 立刻开始刷新。

---

## 八、这条链的完整形状（可复用）

```
UI 不刷新
   │
   ├─ ① 颜色/文本逻辑对吗？        → 对（阈值 34 > 20 = 灰，符合预期）
   ├─ ② 谁在改这个控件？           → 只有 MESSAGE_SENSOE_TRIGGER 一个分支
   ├─ ③ 消息谁发的？               → ProximityTask，每 500ms 一条
   ├─ ④ 任务启动了吗？             → registerSensor() 有日志，启动了
   ├─ ⑤ 任务里哪一步出错？         → JNI sensorTest() 返回 -1
   └─ ⑥ native 为什么失败？        → SELinux 拒绝（avc: denied）
```

| 层 | 判据 | 本次结论 |
|---|---|---|
| UI | 值/颜色是否符合阈值公式 | ✅ 正常 |
| 消息 | 消息是否周期性到达 | ❓ 到了一次就不动 |
| 线程 | 线程是否在跑 | ✅ 在跑 |
| JNI | native 返回什么 | ❌ -1 |
| 内核 | 有没有 avc denied | ❌ 有 |

---

## 九、易错点

| 易错点 | 正确理解 |
|---|---|
| 看到值是 34 而颜色是灰，就以为颜色逻辑错了 | 先算阈值：34 > 20，灰是**对的** |
| 一个页面两个异常就一起查 | `reboot time` 和 `Light` 是两条独立的链，分开查快得多 |
| JNI 返回 -1 就去读 C 代码 | **先看 avc denied**——十次里有几次是权限，不是逻辑 |
| `registerListener` 成功 = 有数据 | 监听注册成功只说明**通道建立了**，不代表数据拿到了 |
| 把 `judge_infrared` 当常量 | 它是运行时判断，日志证明它进了 true 分支 |

---

## 十、自检清单

- [ ] 能说出"颜色是灰的为什么不是 bug"（阈值换算） → 二
- [ ] 能指出 `Light` 只在哪个消息分支里更新 → 三
- [ ] 能说出这条消息的**唯一来源**和发送周期 → 四
- [ ] 能解释为什么排除 `getAllTestResult()` → 六
- [ ] 能说出遇到 JNI 返回 -1 的**第一反应**（查 avc） → 七
- [ ] 能画出"UI→消息→线程→JNI→内核"这条排除链 → 八

---

## 附：一句话记忆

> **UI 不动，先证明"数据到没到"；数据不到，先查"发数据的线程还活着吗"；线程活着，就查"它调的 native 返回了什么"；native 返回 -1，先查 `avc: denied`。**
>
> 本次真凶：**SELinux 少了 `allow platform_app hal_sensorfactory_service:service_manager { find }`。**
