# -*- coding: utf-8 -*-
"""
atcid 微实现 —— 本地能跑通的「工模 AT 指令链路」

对应笔记：在岗学习/工模/AT指令链路-atcid.md
    §三 收：uart_thread / uart_monitor（select + read）
    §四 分：dispatch_command（三道闸 + 那把锁）
    §五 查：get_cmd_head → 命令表 → handle_func
    §六 回：按 which_device 分流写回

没有真串口也能跑：用 socketpair 当"串口线"（一端给 atcid，一端给夹具），
另开一个本地 TCP 端口当"PC 工具"的 socket 通道 —— 两条通道同时活着，
才能看出 which_device 到底在干什么。

怎么跑（Windows，用 DSH 自带 python 也行）：
    python atcid_micro.py              # 跑完整演示
    python atcid_micro.py --no-lock    # 故意去掉锁，看响应串台

你会看到：
    1. 两条通道各发各的，响应各回各家
    2. AT+REC=1 记账成功 → ATOK；AT+REC=0 记账失败 → ATNG
    3. bypass 模式下，命令被拆成两半发 → 等齐帧尾才处理
    4. --no-lock 时，慢命令还没回完，which_device 被另一条通道改写 → 响应串台
    5. 夹具关掉"串口" → 空命令 = 断链事件，触发善后

注意：这里只保留"结构"，去掉了真实代码里的平台宏、SELinux、日志系统。
      打印用 [atcid]/[夹具] 前缀区分是谁在说话。
"""

import argparse
import io
import os
import select
import socket
import sys
import tempfile
import threading
import time

sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")

# ============================================================
# 0. 常量
# ============================================================
MAX_DATA_SIZE = 512

DEVICE_UART, DEVICE_VCOM, DEVICE_SOCKET = 1, 2, 3
DEVICE_NAME = {DEVICE_UART: "UART", DEVICE_VCOM: "VCOM", DEVICE_SOCKET: "SOCKET"}

# 响应类型：和真实代码的 AT_OK / AT_ERROR / AT_ATOK / AT_ATNG 一一对应
AT_OK, AT_ERROR, AT_ATOK, AT_ATNG, AT_NONE_OP = "OK", "ERROR", "ATOK", "ATNG", "NONE_OP"
FINAL_STRING = {AT_OK: "OK", AT_ERROR: "ERROR", AT_ATOK: "ATOK", AT_ATNG: "ATNG"}

T0 = time.time()


def log(who, msg):
    print("%6.2fs [%-6s] %s" % (time.time() - T0, who, msg), flush=True)


def show(data):
    """把字节流显示成一行：\\r\\n 之类转义出来，方便看帧边界。"""
    if isinstance(data, bytes):
        data = data.decode("utf-8", "replace")
    return data.replace("\r", "\\r").replace("\n", "\\n")


# ============================================================
# 1. 全局设备状态（对应真实代码里的 serial 结构体）
# ============================================================
class Serial:
    def __init__(self):
        self.fd_uart = None        # "串口"这一端
        self.fd_vcom = None        # USB VCOM（本演示不起）
        self.fd_socket = None      # 当前那条 socket 连接（真实代码也是单槽）
        self.which_device = 0      # ★ 这条命令从哪来 —— 回写时按它选通道
        self.bypass = False        # bypass 模式：不去空白、等帧尾
        self.fd_mutex = threading.Lock()   # ★ dispatch_command 里那把锁


serial = Serial()
USE_LOCK = True


# ============================================================
# 2. 命令处理函数（对应 qcom_cmd_table 里的 cmd_handle_func）
#    统一签名：func(line: bytes, op: str) -> (响应类型, 响应正文)
# ============================================================
def cmd_at(line, op):
    return AT_OK, ""


def cmd_info(line, op):
    return AT_OK, "+INFO: atcid-micro v0.1\r\n+INFO: 这是一条多行响应"


def cmd_loop(line, op):
    # AT+LOOP=1,0 → 把参数原样回显（工厂回环测试）
    arg = line.split(b"=", 1)[1] if b"=" in line else b""
    return AT_OK, "+LOOP:" + arg.decode("utf-8", "replace")


def cmd_bat(line, op):
    return AT_OK, "+BAT:87"


def cmd_rec(line, op):
    # 是否让"记账"失败：AT+REC=0 → 失败（用来演示 ATNG）
    arg = line.split(b"=", 1)[1] if b"=" in line else b"1"
    ok = arg.strip() != b"0"
    if not record_test_result(line, ok):
        return AT_NONE_OP, ""          # 交给调用方按"记账失败"处理
    return AT_ATOK, ""


def cmd_slow(line, op):
    # 慢命令：故意睡 300ms，用来看锁有没有生效
    time.sleep(0.3)
    return AT_OK, "+SLOW:done"


def cb_loop(line):
    log("atcid", "callback_func 被调用（AT+LOOP 成功后的副作用）")


# 命令表：name=命令头，op=操作类型，func=处理函数，cb=成功回调
# 真实代码里表项是 {cmdName, opType, cmd_handle_func, callback_func}
CMD_TABLE = [
    {"name": b"AT",       "op": "TEST", "func": cmd_at,   "cb": None},
    {"name": b"AT+INFO",  "op": "READ", "func": cmd_info, "cb": None},
    {"name": b"AT+LOOP",  "op": "SET",  "func": cmd_loop, "cb": cb_loop},
    {"name": b"AT+BAT",   "op": "READ", "func": cmd_bat,  "cb": None},
    {"name": b"AT+REC",   "op": "SET",  "func": cmd_rec,  "cb": None},
    {"name": b"AT+SLOW",  "op": "SET",  "func": cmd_slow, "cb": None},
]


# ============================================================
# 3. 记账（对应 record_test_result / saveCommand2File）
# ============================================================
def pick_record_path():
    """优先写在脚本旁边；目录不可写就落到临时目录（沙箱里跑会走到这一步）。"""
    p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "records.log")
    try:
        open(p, "a", encoding="utf-8").close()
        return p
    except OSError:
        p = os.path.join(tempfile.gettempdir(), "atcid_micro_records.log")
        open(p, "a", encoding="utf-8").close()
        return p


RECORD_FILE = pick_record_path()


def record_test_result(line, ok=True):
    if not ok:
        log("atcid", "record_test_result 失败（模拟）")
        return False
    try:
        with open(RECORD_FILE, "a", encoding="utf-8") as f:
            f.write("%s\t%s\n" % (time.strftime("%H:%M:%S"), show(line)))
        return True
    except OSError as e:
        log("atcid", "记账写盘失败：%s" % e)
        return False


def save_command_2_file(packet):
    """真实代码里每个回包都会落盘留痕，这里只在调试时打印一行。"""
    pass


# ============================================================
# 4. 回：两条写回路径（§六）
# ============================================================
def write_data_to_serial(packet):
    """按 which_device 决定写到哪 —— 整条链路最容易出错的地方。"""
    dev = serial.which_device
    try:
        if dev == DEVICE_UART:
            serial.fd_uart.sendall(packet)
        elif dev == DEVICE_VCOM:
            serial.fd_vcom.sendall(packet)
        elif dev == DEVICE_SOCKET:
            if serial.fd_socket is None:
                raise OSError("socket 已关闭")
            serial.fd_socket.sendall(packet)
        else:
            log("atcid", "No idea which device from! %d" % dev)
            return
        log("atcid", "→ %s 回包: %s" % (DEVICE_NAME.get(dev, "?"), show(packet)))
    except OSError as e:
        log("atcid", "写回失败（%s）：%s" % (DEVICE_NAME.get(dev, "?"), e))
    save_command_2_file(packet)


def write_data_by_response_type(cmd, rsp, rtype):
    """按响应类型拼帧：命令回声 + 正文 + 结束符（对应 §6.1）"""
    if rtype == AT_NONE_OP:
        return
    final = FINAL_STRING.get(rtype, "")
    packet = cmd.rstrip(b"\r\n") + b"\r\n" + rsp.encode("utf-8") + b"\r\n" + final.encode() + b"\r\n"
    write_data_to_serial(packet)


# ============================================================
# 5. 查：取命令头 + 查表（§五）
# ============================================================
def get_cmd_head(line):
    """取 '=' 或 '?' 之前的部分：AT+INFO? → AT+INFO"""
    for sep in (b"=", b"?"):
        i = line.find(sep)
        if i > 0:
            return line[:i]
    return line.rstrip(b"\r\n")


def qcom_command_hdir(line):
    """命中命令表 → 调处理函数 → 按返回码拼包"""
    head = get_cmd_head(line)
    for entry in CMD_TABLE:
        if head != entry["name"]:
            continue
        log("atcid", "命中命令表: %s (op=%s)" % (head.decode(), entry["op"]))

        rtype, rsp = entry["func"](line, entry["op"])

        # 记账失败 → 统一回 ATNG（对应 +NGMSG:"record failed"）
        if rtype == AT_NONE_OP:
            write_data_by_response_type(line, '+NGMSG:"record failed"', AT_ATNG)
            return 1

        write_data_by_response_type(line, rsp, rtype)

        if entry["cb"] and rtype == AT_OK:
            entry["cb"](line)
        return 1

    return 0        # 没命中


# ============================================================
# 6. 分：dispatch_command（§四）
# ============================================================
def test_mode_switch_command_or_bypass(line):
    """切 bypass 的专用命令：AT+BYPASS=1 / AT+BYPASS=0"""
    if get_cmd_head(line) != b"AT+BYPASS":
        return False
    arg = line.split(b"=", 1)[1].strip() if b"=" in line else b"0"
    serial.bypass = (arg != b"0")
    log("atcid", "切换 bypass 模式 → %s" % serial.bypass)
    write_data_by_response_type(line, "", AT_OK)
    return True


def dispatch_command(line, length, dev):
    """三道闸：空命令 → 去空白 → 加锁处理"""
    # 闸 1：空命令 = 链路断开（真实代码就靠这个传信号）
    if line is None or length <= 0:
        log("atcid", "收到空命令 → 当作断链事件，走善后")
        return

    # 闸 2：去空白（bypass 模式不去，原样透传）
    if serial.bypass:
        cmd = line
    else:
        cmd = line.strip()
    if not cmd:
        log("atcid", "去完空白是空串，丢掉")
        return

    log("atcid", "收到 [%s] 通道=%s 长度=%d" % (show(cmd), DEVICE_NAME.get(dev, "?"), len(cmd)))

    # 闸 3：加锁 —— 保护 which_device + 处理 + 回写整段
    ctx = serial.fd_mutex if USE_LOCK else _NullCtx()
    with ctx:
        serial.which_device = dev
        if not USE_LOCK:
            time.sleep(0.05)        # 没有锁时放大竞态窗口，让串台看得见

        if test_mode_switch_command_or_bypass(cmd):
            return

        if qcom_command_hdir(cmd) == 0:
            write_data_by_response_type(cmd, "AT not support!", AT_ERROR)


class _NullCtx:
    def __enter__(self):
        return self

    def __exit__(self, *a):
        return False


# ============================================================
# 7. 收 1：串口通道（§三 / 3.1）
# ============================================================
def uart_monitor():
    buf = b""
    while True:
        r, _, _ = select.select([serial.fd_uart], [], [], None)
        if not r:
            continue
        try:
            chunk = serial.fd_uart.recv(MAX_DATA_SIZE - len(buf))
        except OSError as e:
            log("atcid", "串口读失败：%s" % e)
            return

        if not chunk:
            log("atcid", "串口对端关闭（真实代码对应 readCount<=0）")
            dispatch_command(None, 0, DEVICE_UART)      # 空命令 = 断链事件
            return

        buf += chunk

        # bypass 模式：没收到帧尾就先攒着（真实代码就这四行判断）
        if serial.bypass and not (buf.endswith(b"\r") or buf.endswith(b"\n")):
            log("atcid", "bypass 模式未收到帧尾，继续等（已攒 %d 字节）" % len(buf))
            continue

        dispatch_command(buf, len(buf), DEVICE_UART)
        buf = b""


# ============================================================
# 8. 收 2：socket 通道（对应 DEVICE_SOCKET）
# ============================================================
def socket_server(srv):
    while True:
        try:
            conn, _ = srv.accept()
        except OSError:
            return
        log("atcid", "socket 通道接入")
        serial.fd_socket = conn
        threading.Thread(target=socket_reader, args=(conn,), daemon=True).start()


def socket_reader(conn):
    while True:
        try:
            chunk = conn.recv(MAX_DATA_SIZE)
        except OSError:
            return
        if not chunk:
            log("atcid", "socket 通道断开")
            serial.fd_socket = None
            return
        if not (chunk.endswith(b"\r") or chunk.endswith(b"\n")):
            chunk += b"\r\n"        # socket 通道这里简化：补帧尾
        dispatch_command(chunk, len(chunk), DEVICE_SOCKET)


# ============================================================
# 9. 夹具（模拟产线测试工具）
# ============================================================
def uart_send(sock, data):
    log("夹具UART", "← 发送: %s" % show(data))
    sock.sendall(data)


def uart_recv(sock, timeout=1.2):
    r, _, _ = select.select([sock], [], [], timeout)
    if not r:
        return b""
    return sock.recv(4096)


def net_send(sock, data):
    log("夹具NET", "← 发送: %s" % show(data))
    sock.sendall(data)


def net_recv(sock, timeout=1.2):
    r, _, _ = select.select([sock], [], [], timeout)
    if not r:
        return b""
    return sock.recv(4096)


# ============================================================
# 10. 主流程
# ============================================================
def main():
    global USE_LOCK
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-lock", action="store_true", help="去掉 dispatch 里那把锁，观察响应串台")
    args = ap.parse_args()
    USE_LOCK = not args.no_lock

    print("=" * 72)
    print("atcid 微实现：一个进程、两条通道、一把锁、一张表")
    print("锁 = %s；记账文件 = %s" % ("开" if USE_LOCK else "关", RECORD_FILE))
    print("=" * 72)

    # ---- 起"串口"：socketpair 的一端给 atcid，一端给夹具 ----
    atcid_end, fixture_end = socket.socketpair()
    serial.fd_uart = atcid_end

    # ---- 起 socket 通道：本地 TCP，模拟 PC 工具 ----
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(4)
    port = srv.getsockname()[1]

    threading.Thread(target=uart_monitor, daemon=True).start()
    threading.Thread(target=socket_server, args=(srv,), daemon=True).start()
    log("atcid", "启动完成：串口通道就绪，socket 通道监听 127.0.0.1:%d" % port)

    # ================= 1. 两条通道各发各的 =================
    print("\n---- 1. 两条通道：响应各回各家 ----")
    net = socket.create_connection(("127.0.0.1", port))
    time.sleep(0.1)

    uart_send(fixture_end, b"AT\r\n")
    print("     串口收到:", show(uart_recv(fixture_end)))

    net_send(net, b"AT+INFO?\r\n")
    print("     网络收到:", show(net_recv(net)))

    # ================= 2. 记账 =================
    print("\n---- 2. 记账成功 / 失败 ----")
    uart_send(fixture_end, b"AT+REC=1\r\n")
    print("     串口收到:", show(uart_recv(fixture_end)))

    uart_send(fixture_end, b"AT+REC=0\r\n")
    print("     串口收到:", show(uart_recv(fixture_end)))

    # ================= 3. callback =================
    print("\n---- 3. 成功后的回调（callback_func） ----")
    uart_send(fixture_end, b"AT+LOOP=1,0\r\n")
    print("     串口收到:", show(uart_recv(fixture_end)))

    # ================= 4. 未知命令 =================
    print("\n---- 4. 未知命令 ----")
    uart_send(fixture_end, b"AT+NOPE=1\r\n")
    print("     串口收到:", show(uart_recv(fixture_end)))

    # ================= 5. 锁：慢命令 + 另一条通道 =================
    print("\n---- 5. 锁：UART 慢命令还没回完，SOCKET 又进来一条 ----")
    t = threading.Thread(target=lambda: (uart_send(fixture_end, b"AT+SLOW=1\r\n"),
                                         print("     串口收到:", show(uart_recv(fixture_end, 2.0)))),
                         daemon=True)
    t.start()
    time.sleep(0.05)
    net_send(net, b"AT+BAT?\r\n")
    print("     网络收到:", show(net_recv(net, 2.0)))
    t.join(timeout=3)

    # ================= 6. bypass：拆包 =================
    print("\n---- 6. bypass 模式：一条命令拆成两次发 ----")
    uart_send(fixture_end, b"AT+BYPASS=1\r\n")
    print("     串口收到:", show(uart_recv(fixture_end)))

    uart_send(fixture_end, b"AT+IN")        # 只发一半
    time.sleep(0.2)
    uart_send(fixture_end, b"FO?\r\n")      # 补上后半 + 帧尾
    print("     串口收到:", show(uart_recv(fixture_end, 2.0)))

    uart_send(fixture_end, b"AT+BYPASS=0\r\n")
    print("     串口收到:", show(uart_recv(fixture_end)))

    # ================= 7. 断链 =================
    print("\n---- 7. 夹具关掉串口 → 空命令 = 断链事件 ----")
    fixture_end.close()
    time.sleep(0.3)

    print("\n" + "=" * 72)
    print("演示结束。想看不加锁的后果：python %s --no-lock" % os.path.basename(__file__))
    print("=" * 72)


if __name__ == "__main__":
    main()
