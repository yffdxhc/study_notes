/*
 * atcid_micro.c —— 「工模 AT 指令链路」的 C 微实现（本地可编译、可运行、可改）
 *
 * 对应笔记：在岗学习/工模/AT指令链路-atcid.md
 *     §二 起：main 里的初始化顺序
 *     §三 收：uart_thread / uart_monitor（select + read）
 *     §四 分：dispatch_command（三道闸 + 那把锁）
 *     §五 查：get_cmd_head → 命令表 → cmd_handle_func
 *     §六 回：write_data_by_response_type → 按 which_device 分流
 *
 * 结构照抄真实代码，只换了两处平台相关的东西（都在下面「平台垫片」里）：
 *     1. 没有 /dev/ttyGS1 → 用一对 loopback socket 当"一根串口线"
 *     2. Windows 没有 pthread / termios → 垫片里换成 Win32 等价物
 *
 * 编译（三选一）：
 *     CLion：直接打开这个目录（CMakeLists.txt），选 MinGW 工具链，Run
 *     MinGW：gcc -O1 -std=c11 -o atcid_micro.exe atcid_micro.c -lws2_32
 *     MSVC ：cl /nologo /W3 /utf-8 atcid_micro.c /Fe:atcid_micro.exe ws2_32.lib
 *
 * 运行：
 *     atcid_micro.exe              # 完整演示（七步）
 *     atcid_micro.exe --no-lock    # 去掉那把锁，看响应串台
 */

#define _CRT_SECURE_NO_WARNINGS

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>

/* ============================================================
 * 平台垫片：为了能在 Windows 上跑，只在这里做替换
 * —— 真正跑在 Android 上时，这一整块都不存在（用 POSIX 原版）
 * ============================================================ */
#if defined(_WIN32)

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

/* --- 线程：pthread_* → Win32 --- */
typedef HANDLE pthread_t;
typedef void *(*pthread_fn_t)(void *);

typedef struct {
    pthread_fn_t fn;
    void *arg;
} win_thread_ctx;

static DWORD WINAPI win_thread_entry(LPVOID p)
{
    win_thread_ctx *ctx = (win_thread_ctx *)p;
    ctx->fn(ctx->arg);
    free(ctx);
    return 0;
}

/* 保留了 pthread_create 的调用形状，方便和真实代码对照 */
static int win_thread_create(pthread_t *t, pthread_fn_t fn, void *arg)
{
    win_thread_ctx *ctx = (win_thread_ctx *)malloc(sizeof(*ctx));
    if (!ctx) return -1;
    ctx->fn = fn;
    ctx->arg = arg;
    *t = CreateThread(NULL, 0, win_thread_entry, ctx, 0, NULL);
    return (*t == NULL) ? -1 : 0;
}

#define pthread_create(t, attr, fn, arg) win_thread_create((t), (fn), (arg))
#define pthread_detach(t)                CloseHandle(t)
#define pthread_join(t, ret)             (WaitForSingleObject((t), INFINITE), CloseHandle(t))
#define pthread_self()                   GetCurrentThreadId()

/* --- 互斥锁：pthread_mutex_t → CRITICAL_SECTION --- */
typedef CRITICAL_SECTION pthread_mutex_t;
#define pthread_mutex_init(m, a) InitializeCriticalSection(m)
#define pthread_mutex_lock(m)    EnterCriticalSection(m)
#define pthread_mutex_unlock(m)  LeaveCriticalSection(m)

/* --- 串口读写：read/write → recv/send --- */
#define SERIAL_READ(fd, buf, n)  ((int)recv((SOCKET)(intptr_t)(fd), (char *)(buf), (n), 0))
#define SERIAL_WRITE(fd, buf, n) ((int)send((SOCKET)(intptr_t)(fd), (const char *)(buf), (n), 0))
#define SERIAL_CLOSE(fd)         closesocket((SOCKET)(intptr_t)(fd))
#define FD_ADD(fd, set)          FD_SET((SOCKET)(intptr_t)(fd), (set))
#define INVALID_FD               (-1)

#else   /* ---------------- POSIX / Android 原版 ---------------- */

#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <pthread.h>
#include <sys/select.h>

#define SERIAL_READ(fd, buf, n)  ((int)read((fd), (buf), (n)))
#define SERIAL_WRITE(fd, buf, n) ((int)write((fd), (buf), (n)))
#define SERIAL_CLOSE(fd)         close(fd)
#define FD_ADD(fd, set)          FD_SET((fd), (set))
#define INVALID_FD               (-1)

#endif

/* ============================================================
 * 常量
 * ============================================================ */
#define MAX_DATA_SIZE      512
#define MAX_AT_RESPONSE    256
#define MAX_AT_COMMAND_LEN 64
#define TTY_GS1            "/dev/ttyGS1"      /* 真实设备节点；Windows 下只是名字 */

typedef enum {
    DEVICE_NONE = 0,
    DEVICE_UART,
    DEVICE_VCOM,
    DEVICE_SOCKET
} device_type;

static const char *device_name(device_type d)
{
    switch (d) {
    case DEVICE_UART:   return "UART";
    case DEVICE_VCOM:   return "VCOM";
    case DEVICE_SOCKET: return "SOCKET";
    default:            return "?";
    }
}

/* 响应类型：和真实代码的 AT_OK / AT_ERROR / AT_ATOK / AT_ATNG 一一对应 */
typedef enum {
    AT_OK = 0,
    AT_ERROR,
    AT_ATOK,
    AT_ATNG,
    AT_NONE_OP      /* 不回包，交给调用方处理 */
} at_status;

static const char *status_string(at_status s)
{
    switch (s) {
    case AT_OK:    return "OK";
    case AT_ERROR: return "ERROR";
    case AT_ATOK:  return "ATOK";
    case AT_ATNG:  return "ATNG";
    default:       return "";
    }
}

/* ============================================================
 * 全局设备状态（对应真实代码里的 serial 结构体）
 * ============================================================ */
typedef struct {
    int             fd_uart;        /* 串口 fd */
    int             fd_vcom;        /* USB VCOM（本演示不起） */
    int             fd_socket;      /* 当前 socket 连接（真实代码也是单槽） */
    device_type     which_device;   /* ★ 这条命令从哪来 —— 回写时按它选通道 */
    int             bypass;         /* bypass 模式：不去空白、等帧尾 */
    pthread_mutex_t fd_mutex;       /* ★ dispatch_command 里那把锁 */
} serial_t;

static serial_t serial;

static int g_use_lock = 1;          /* --no-lock 时置 0 */
static int g_fixture_fd = INVALID_FD;   /* Windows：给"夹具"用的那端 */

/* ============================================================
 * 小工具：日志、时间、转义打印
 * ============================================================ */
static unsigned long long now_ms(void)
{
#if defined(_WIN32)
    return (unsigned long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + ts.tv_nsec / 1000000ull;
#endif
}

static unsigned long long g_t0;

static void log_line(const char *who, const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    printf("%6.2fs [%-6s] %s\n", (now_ms() - g_t0) / 1000.0, who, msg);
    fflush(stdout);
}

static void sleep_ms(int ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000);
#endif
}

/* 把 \r\n 之类转义出来，才看得清帧边界 */
static const char *esc(const char *s, char *out, size_t n)
{
    size_t j = 0;
    for (size_t i = 0; s[i] && j + 3 < n; i++) {
        if (s[i] == '\r')      { out[j++] = '\\'; out[j++] = 'r'; }
        else if (s[i] == '\n') { out[j++] = '\\'; out[j++] = 'n'; }
        else                   { out[j++] = s[i]; }
    }
    out[j] = 0;
    return out;
}

/* ============================================================
 * 记账（对应 record_test_result / saveCommand2File）
 * ============================================================ */
static char g_record_path[512];

static void pick_record_path(void)
{
#if defined(_WIN32)
    const char *tmp = getenv("TEMP");
    snprintf(g_record_path, sizeof(g_record_path), "%s\\atcid_micro_records.log",
             tmp ? tmp : ".");
#else
    snprintf(g_record_path, sizeof(g_record_path), "/tmp/atcid_micro_records.log");
#endif
}

static int record_test_result(const char *line, int ok)
{
    if (!ok) {
        log_line("atcid", "record_test_result 失败（模拟）");
        return 0;
    }
    FILE *f = fopen(g_record_path, "a");
    if (!f) {
        log_line("atcid", "记账写盘失败：%s", g_record_path);
        return 0;
    }
    fprintf(f, "%s\n", line);
    fclose(f);
    return 1;
}

static void save_command_2_file(const char *payload)
{
    (void)payload;   /* 真实代码每条回包都落盘留痕；演示里省略 */
}

/* ============================================================
 * 命令处理函数（对应 qcom_cmd_table 里的 cmd_handle_func）
 * ============================================================ */
typedef at_status (*cmd_func_t)(const char *line, const char *op, char *resp, size_t n);
typedef void      (*cmd_cb_t)(const char *line);

static at_status cmd_at(const char *line, const char *op, char *resp, size_t n)
{
    (void)line; (void)op; (void)n;
    resp[0] = 0;
    return AT_OK;
}

static at_status cmd_info(const char *line, const char *op, char *resp, size_t n)
{
    (void)line; (void)op;
    snprintf(resp, n, "+INFO: atcid-micro v0.1\r\n+INFO: 这是一条多行响应");
    return AT_OK;
}

static at_status cmd_loop(const char *line, const char *op, char *resp, size_t n)
{
    const char *arg = strchr(line, '=');
    (void)op;
    snprintf(resp, n, "+LOOP:%s", arg ? arg + 1 : "");
    return AT_OK;
}

static at_status cmd_bat(const char *line, const char *op, char *resp, size_t n)
{
    (void)line; (void)op;
    snprintf(resp, n, "+BAT:87");
    return AT_OK;
}

static at_status cmd_rec(const char *line, const char *op, char *resp, size_t n)
{
    int ok;
    (void)op;
    resp[0] = 0;
    ok = (strstr(line, "=0") == NULL);        /* AT+REC=0 → 模拟记账失败 */
    return record_test_result(line, ok) ? AT_ATOK : AT_NONE_OP;
}

static at_status cmd_slow(const char *line, const char *op, char *resp, size_t n)
{
    (void)line; (void)op;
    sleep_ms(300);                            /* 慢命令：用来看锁有没有生效 */
    snprintf(resp, n, "+SLOW:done");
    return AT_OK;
}

static void cb_loop(const char *line)
{
    (void)line;
    log_line("atcid", "callback_func 被调用（AT+LOOP 成功后的副作用）");
}

/* 命令表：{命令头, 操作类型, 处理函数, 成功回调} */
static const struct {
    const char *cmdName;
    const char *opType;
    cmd_func_t  func;
    cmd_cb_t    callback;
} cmd_table[] = {
    { "AT",      "TEST", cmd_at,   NULL    },
    { "AT+INFO", "READ", cmd_info, NULL    },
    { "AT+LOOP", "SET",  cmd_loop, cb_loop },
    { "AT+BAT",  "READ", cmd_bat,  NULL    },
    { "AT+REC",  "SET",  cmd_rec,  NULL    },
    { "AT+SLOW", "SET",  cmd_slow, NULL    },
};

/* ============================================================
 * 回：两条写回路径（§六）
 * ============================================================ */
static void write_data_to_serial(const char *payload)
{
    char dbg[1024];
    device_type dev = serial.which_device;
    int n = -1;

    switch (dev) {
    case DEVICE_UART:
        n = SERIAL_WRITE(serial.fd_uart, payload, (int)strlen(payload));
        break;
    case DEVICE_VCOM:
        n = SERIAL_WRITE(serial.fd_vcom, payload, (int)strlen(payload));
        break;
    case DEVICE_SOCKET:
        if (serial.fd_socket < 0) {
            log_line("atcid", "socket 已关闭，丢弃回包");
            return;
        }
        n = SERIAL_WRITE(serial.fd_socket, payload, (int)strlen(payload));
        break;
    default:
        log_line("atcid", "No idea which device from! %d", (int)dev);
        return;
    }

    if (n < 0)
        log_line("atcid", "写回失败（%s）", device_name(dev));
    else
        log_line("atcid", "→ %s 回包: %s", device_name(dev), esc(payload, dbg, sizeof(dbg)));

    save_command_2_file(payload);
}

/* 按响应类型拼帧：命令回声 + 正文 + 结束符（§6.1） */
static void write_data_by_response_type(const char *cmd, const char *rsp, at_status type)
{
    char packet[MAX_AT_RESPONSE * 2];

    if (type == AT_NONE_OP)
        return;

    snprintf(packet, sizeof(packet), "%s\r\n%s\r\n%s\r\n",
             cmd, rsp, status_string(type));
    write_data_to_serial(packet);
}

/* ============================================================
 * 查：取命令头 + 查表（§五）
 * ============================================================ */
static int get_cmd_head(const char *line, char *head, size_t n)
{
    size_t i = 0, j = 0;

    while (line[i] && line[i] != '=' && line[i] != '?') {
        if (j + 1 < n) head[j++] = line[i];
        i++;
    }
    head[j] = 0;
    return (j == 0) ? -1 : 0;
}

static int qcom_command_hdir(const char *line)
{
    char head[MAX_AT_COMMAND_LEN + 1];
    size_t i, table_size = sizeof(cmd_table) / sizeof(cmd_table[0]);

    if (get_cmd_head(line, head, sizeof(head)) != 0)
        return 0;

    for (i = 0; i < table_size; i++) {
        char response[MAX_AT_RESPONSE] = { 0 };
        at_status st;

        if (strcmp(head, cmd_table[i].cmdName) != 0)
            continue;

        log_line("atcid", "命中命令表: %s (op=%s)", head, cmd_table[i].opType);

        st = cmd_table[i].func(line, cmd_table[i].opType, response, sizeof(response));

        /* 记账失败 → 统一回 ATNG（对应 +NGMSG:"record failed"） */
        if (st == AT_NONE_OP) {
            write_data_by_response_type(line, "+NGMSG:\"record failed\"", AT_ATNG);
            return 1;
        }

        write_data_by_response_type(line, response, st);

        if (cmd_table[i].callback && st == AT_OK)
            cmd_table[i].callback(line);

        return 1;
    }
    return 0;   /* 没命中 */
}

/* ============================================================
 * 分：dispatch_command（§四）
 * ============================================================ */
static void trim_copy(const char *src, char *dst, size_t n)
{
    size_t i = 0, j = 0, end;

    while (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\n')
        i++;
    while (src[i] && j + 1 < n)
        dst[j++] = src[i++];
    dst[j] = 0;

    end = strlen(dst);
    while (end > 0 && (dst[end - 1] == '\r' || dst[end - 1] == '\n' ||
                       dst[end - 1] == ' '  || dst[end - 1] == '\t')) {
        dst[--end] = 0;
    }
}

static int test_mode_switch_command_or_bypass(const char *line)
{
    char head[MAX_AT_COMMAND_LEN + 1];
    const char *arg;

    if (get_cmd_head(line, head, sizeof(head)) != 0)
        return 0;
    if (strcmp(head, "AT+BYPASS") != 0)
        return 0;

    arg = strchr(line, '=');
    serial.bypass = (arg && arg[1] != '0') ? 1 : 0;
    log_line("atcid", "切换 bypass 模式 → %s", serial.bypass ? "开" : "关");
    write_data_by_response_type(line, "", AT_OK);
    return 1;
}

static void dispatch_command(const char *line, int len, device_type dev)
{
    char cmd[MAX_DATA_SIZE];
    char dbg[1024];

    /* 闸 1：空命令 = 链路断开（真实代码就靠这个传信号） */
    if (line == NULL || len <= 0) {
        log_line("atcid", "收到空命令 → 当作断链事件，走善后");
        return;
    }

    /* 闸 2：去空白（bypass 模式不去，原样透传） */
    if (serial.bypass)
        snprintf(cmd, sizeof(cmd), "%s", line);
    else
        trim_copy(line, cmd, sizeof(cmd));

    if (!serial.bypass && cmd[0] == 0) {
        log_line("atcid", "去完空白是空串，丢掉");
        return;
    }

    log_line("atcid", "收到 [%s] 通道=%s 长度=%d",
             esc(cmd, dbg, sizeof(dbg)), device_name(dev), len);

    /* 闸 3：加锁 —— 保护 which_device + 处理 + 回写整段 */
    if (g_use_lock)
        pthread_mutex_lock(&serial.fd_mutex);

    serial.which_device = dev;

    if (!g_use_lock)
        sleep_ms(50);      /* 没有锁时放大竞态窗口，让串台看得见 */

    if (test_mode_switch_command_or_bypass(cmd)) {
        if (g_use_lock) pthread_mutex_unlock(&serial.fd_mutex);
        return;
    }

    if (qcom_command_hdir(cmd) == 0)
        write_data_by_response_type(cmd, "AT not support!", AT_ERROR);

    if (g_use_lock)
        pthread_mutex_unlock(&serial.fd_mutex);
}

/* ============================================================
 * 收：打开串口 + 读线程（§三 / 3.1）
 * ============================================================ */
static int socketpair_local(int sv[2]);

static int open_serial_device(const char *name)
{
#if defined(_WIN32)
    /* Windows 上没有 /dev/ttyGS1：
       用一对 loopback socket 当"一根串口线"，
       一端给 atcid，一端留给夹具（g_fixture_fd）。*/
    int sv[2];
    (void)name;
    if (socketpair_local(sv) != 0)
        return INVALID_FD;
    g_fixture_fd = sv[1];
    return sv[0];
#else
    /* 真实设备路径：打开 tty，配成"原始模式"（关掉行缓冲和回显） */
    struct termios tio;
    int fd = open(name, O_RDWR | O_NOCTTY);
    if (fd < 0)
        return INVALID_FD;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        cfsetispeed(&tio, B115200);
        cfsetospeed(&tio, B115200);
        tcsetattr(fd, TCSANOW, &tio);
    }
    return fd;
#endif
}

static void uart_monitor(void)
{
    char buf[MAX_DATA_SIZE];
    int offset = 0;

    for (;;) {
        fd_set rfds;
        struct timeval tv;
        int ret;

        FD_ZERO(&rfds);
        FD_ADD(serial.fd_uart, &rfds);
        tv.tv_sec = 1;                  /* 真实代码是 NULL 无限等，这里给超时便于退出 */
        tv.tv_usec = 0;

        ret = select(serial.fd_uart + 1, &rfds, NULL, NULL, &tv);
        if (ret < 0) {
            log_line("atcid", "select 失败，继续");
            continue;
        }
        if (ret == 0)
            continue;                   /* 超时 */

        {
            int readCount = SERIAL_READ(serial.fd_uart, buf + offset,
                                        MAX_DATA_SIZE - offset - 1);
            if (readCount <= 0) {
                log_line("atcid", "串口对端关闭（真实代码对应 readCount<=0）");
                dispatch_command(NULL, 0, DEVICE_UART);   /* 空命令 = 断链事件 */
                return;
            }
            offset += readCount;
        }

        /* bypass 模式：没收到帧尾就先攒着 */
        if (serial.bypass &&
            !(buf[offset - 1] == '\r' || buf[offset - 1] == '\n')) {
            log_line("atcid", "bypass 模式未收到帧尾，继续等（已攒 %d 字节）", offset);
            continue;
        }

        buf[offset] = 0;
        dispatch_command(buf, offset, DEVICE_UART);
        offset = 0;
    }
}

static void *uart_thread(void *arg)
{
    int trytime = 5;
    (void)arg;

    while (trytime > 0) {
        trytime--;
        serial.fd_uart = open_serial_device(TTY_GS1);
        if (serial.fd_uart == INVALID_FD) {
            log_line("atcid", "打开串口失败，2 秒后重试（还剩 %d 次）", trytime);
            sleep_ms(2000);
            continue;
        }
        break;
    }

    if (serial.fd_uart != INVALID_FD)
        uart_monitor();          /* 走这里 */

    return NULL;
}

/* ============================================================
 * 收 2：socket 通道（对应 DEVICE_SOCKET）
 * ============================================================ */
static int g_listen_fd = INVALID_FD;

static void *socket_client_thread(void *arg)
{
    int conn = (int)(intptr_t)arg;
    char buf[MAX_DATA_SIZE];

    for (;;) {
        int n = SERIAL_READ(conn, buf, sizeof(buf) - 2);
        if (n <= 0) {
            log_line("atcid", "socket 通道断开");
            serial.fd_socket = INVALID_FD;
            SERIAL_CLOSE(conn);
            return NULL;
        }
        buf[n] = 0;
        if (n < 2 || (buf[n - 1] != '\n' && buf[n - 1] != '\r')) {
            buf[n++] = '\r';        /* socket 通道这里简化：补帧尾 */
            buf[n++] = '\n';
            buf[n] = 0;
        }
        dispatch_command(buf, n, DEVICE_SOCKET);
    }
}

static void *socket_accept_thread(void *arg)
{
    (void)arg;
    for (;;) {
        int conn = (int)(intptr_t)accept((SOCKET)g_listen_fd, NULL, NULL);
        if (conn < 0)
            return NULL;
        log_line("atcid", "socket 通道接入");
        serial.fd_socket = conn;
        pthread_t tid;
        pthread_create(&tid, NULL, socket_client_thread, (void *)(intptr_t)conn);
        pthread_detach(tid);
    }
}

/* ============================================================
 * 夹具（模拟产线测试工具）
 * ============================================================ */
static int recv_timeout(int fd, char *buf, int n, int timeout_ms)
{
    fd_set rfds;
    struct timeval tv;
    int ret;

    FD_ZERO(&rfds);
    FD_ADD(fd, &rfds);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    ret = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ret <= 0)
        return 0;

    return SERIAL_READ(fd, buf, n);
}

static void fixture_send(const char *who, int fd, const char *data)
{
    char dbg[512];
    log_line(who, "← 发送: %s", esc(data, dbg, sizeof(dbg)));
    SERIAL_WRITE(fd, data, (int)strlen(data));
}

static void fixture_recv(const char *who, int fd, const char *label)
{
    char buf[1024];
    char dbg[2048];
    int n = recv_timeout(fd, buf, sizeof(buf) - 1, 2000);
    if (n <= 0) {
        printf("     %s收到: （超时/空）\n", label);
        return;
    }
    buf[n] = 0;
    printf("     %s收到: %s\n", label, esc(buf, dbg, sizeof(dbg)));
    fflush(stdout);
}

/* "慢命令 + 另一条通道"并发：用一个线程重放 slow 命令 */
static int g_fixture_fd_for_slow;

static void *slow_sender(void *arg)
{
    (void)arg;
    fixture_send("夹具UART", g_fixture_fd_for_slow, "AT+SLOW=1\r\n");
    fixture_recv("夹具UART", g_fixture_fd_for_slow, "串口");
    return NULL;
}

/* ============================================================
 * Windows：socketpair 的等价物
 * ============================================================ */
static int socketpair_local(int sv[2])
{
#if defined(_WIN32)
    SOCKET ls = INVALID_SOCKET, a = INVALID_SOCKET, b = INVALID_SOCKET;
    struct sockaddr_in addr;
    int len;

    ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == INVALID_SOCKET) return -1;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0) goto fail;
    if (listen(ls, 1) != 0) goto fail;

    len = sizeof(addr);
    if (getsockname(ls, (struct sockaddr *)&addr, &len) != 0) goto fail;

    a = socket(AF_INET, SOCK_STREAM, 0);
    if (a == INVALID_SOCKET) goto fail;
    if (connect(a, (struct sockaddr *)&addr, sizeof(addr)) != 0) goto fail;

    b = accept(ls, NULL, NULL);
    if (b == INVALID_SOCKET) goto fail;

    closesocket(ls);
    sv[0] = (int)a;
    sv[1] = (int)b;
    return 0;

fail:
    if (ls != INVALID_SOCKET) closesocket(ls);
    if (a != INVALID_SOCKET) closesocket(a);
    if (b != INVALID_SOCKET) closesocket(b);
    return -1;
#else
    return socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
#endif
}

/* ============================================================
 * 主流程
 * ============================================================ */
static int start_listen_socket(int *out_port)
{
    struct sockaddr_in addr;
    int len;
#if defined(_WIN32)
    SOCKET ls;
#else
    int ls;
#endif

    ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == INVALID_FD) return -1;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0) return -1;
    if (listen(ls, 4) != 0) return -1;

    len = sizeof(addr);
    if (getsockname(ls, (struct sockaddr *)&addr, &len) != 0) return -1;
    *out_port = ntohs(addr.sin_port);
    return (int)ls;
}

static int connect_localhost(int port)
{
    struct sockaddr_in addr;
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_FD) return -1;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((unsigned short)port);

    if (connect((SOCKET)fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
        return -1;
    return fd;
}

int main(int argc, char **argv)
{
    pthread_t tid;
    int port = 0;
    int net_fd;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-lock") == 0)
            g_use_lock = 0;
    }

#if defined(_WIN32)
    SetConsoleOutputCP(65001);          /* 让控制台按 UTF-8 显示中文 */
    {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
    }
#endif

    g_t0 = now_ms();
    pick_record_path();
    serial.fd_uart = INVALID_FD;
    serial.fd_vcom = INVALID_FD;
    serial.fd_socket = INVALID_FD;
    pthread_mutex_init(&serial.fd_mutex, NULL);

    printf("========================================================================\n");
    printf("atcid 微实现：一个进程、两条通道、一把锁、一张表\n");
    printf("锁 = %s；记账文件 = %s\n", g_use_lock ? "开" : "关", g_record_path);
    printf("========================================================================\n");

    g_listen_fd = start_listen_socket(&port);
    if (g_listen_fd < 0) {
        printf("监听失败\n");
        return 1;
    }

    pthread_create(&tid, NULL, uart_thread, NULL);
    pthread_detach(tid);
    pthread_create(&tid, NULL, socket_accept_thread, NULL);
    pthread_detach(tid);

    /* 等 uart_thread 把"串口"打开 */
    for (i = 0; i < 200 && g_fixture_fd == INVALID_FD; i++)
        sleep_ms(10);

    log_line("atcid", "启动完成：串口通道就绪，socket 通道监听 127.0.0.1:%d", port);

    /* ---------- 夹具连上 socket 通道 ---------- */
    net_fd = connect_localhost(port);
    if (net_fd < 0) {
        printf("连接 socket 通道失败\n");
        return 1;
    }
    sleep_ms(100);

    /* ---------- 1. 两条通道各发各的 ---------- */
    printf("\n---- 1. 两条通道：响应各回各家 ----\n");
    fixture_send("夹具UART", g_fixture_fd, "AT\r\n");
    fixture_recv("夹具UART", g_fixture_fd, "串口");
    fixture_send("夹具NET", net_fd, "AT+INFO?\r\n");
    fixture_recv("夹具NET", net_fd, "网络");

    /* ---------- 2. 记账 ---------- */
    printf("\n---- 2. 记账成功 / 失败 ----\n");
    fixture_send("夹具UART", g_fixture_fd, "AT+REC=1\r\n");
    fixture_recv("夹具UART", g_fixture_fd, "串口");
    fixture_send("夹具UART", g_fixture_fd, "AT+REC=0\r\n");
    fixture_recv("夹具UART", g_fixture_fd, "串口");

    /* ---------- 3. callback ---------- */
    printf("\n---- 3. 成功后的回调（callback_func） ----\n");
    fixture_send("夹具UART", g_fixture_fd, "AT+LOOP=1,0\r\n");
    fixture_recv("夹具UART", g_fixture_fd, "串口");

    /* ---------- 4. 未知命令 ---------- */
    printf("\n---- 4. 未知命令 ----\n");
    fixture_send("夹具UART", g_fixture_fd, "AT+NOPE=1\r\n");
    fixture_recv("夹具UART", g_fixture_fd, "串口");

    /* ---------- 5. 锁 ---------- */
    printf("\n---- 5. 锁：UART 慢命令还没回完，SOCKET 又进来一条 ----\n");
    {
        pthread_t slow_tid;
        g_fixture_fd_for_slow = g_fixture_fd;
        pthread_create(&slow_tid, NULL, slow_sender, NULL);
        sleep_ms(50);
        fixture_send("夹具NET", net_fd, "AT+BAT?\r\n");
        fixture_recv("夹具NET", net_fd, "网络");
        pthread_join(slow_tid, NULL);
    }

    /* ---------- 6. bypass：拆包 ---------- */
    printf("\n---- 6. bypass 模式：一条命令拆成两次发 ----\n");
    fixture_send("夹具UART", g_fixture_fd, "AT+BYPASS=1\r\n");
    fixture_recv("夹具UART", g_fixture_fd, "串口");
    fixture_send("夹具UART", g_fixture_fd, "AT+IN");
    sleep_ms(200);
    fixture_send("夹具UART", g_fixture_fd, "FO?\r\n");
    fixture_recv("夹具UART", g_fixture_fd, "串口");
    fixture_send("夹具UART", g_fixture_fd, "AT+BYPASS=0\r\n");
    fixture_recv("夹具UART", g_fixture_fd, "串口");

    /* ---------- 7. 断链 ---------- */
    printf("\n---- 7. 夹具关掉串口 → 空命令 = 断链事件 ----\n");
    SERIAL_CLOSE(g_fixture_fd);
    g_fixture_fd = INVALID_FD;
    sleep_ms(300);

    printf("\n========================================================================\n");
    printf("演示结束。想看不加锁的后果：atcid_micro.exe --no-lock\n");
    printf("========================================================================\n");

    sleep_ms(300);
    return 0;
}
