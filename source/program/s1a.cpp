/* S1a —— 16 MiB CodeMemory 在游戏进程内「创建 + 长期持有」验证。
 *
 * 单 TU（exlaunch 侧，common.hpp）。S0 当初分两 TU 是因为线程创建放在
 * libnx 侧；这里 exlaunch 侧的 svc.h 已含 svcCreateThread/svcExitThread/
 * svcSleepThread，收进一个 TU 更少链接变量。
 *
 * 全部纪律继承 S0：独立 worker 线程、失败只记原始 rc、不 abort、
 * 不断言、不碰 fs、每一步先落步骤号（HUD + RAM ring 双通道）。
 *
 * 验证强度：写 4 个不同立即数的桩到 RW 视图，在 t=0/10/20/30s 分别从
 * Rx 视图执行，期望依次返回 0x4D/0x4E/0x4F/0x50。四个都对，才同时
 * 证明：16 MiB 能一次创建、双视图能长期持有、RW 全程可写、D-cache
 * clean 后 Rx 能看到新指令 —— 这正是 mono arena 的完整使用模式。 */

#include "common.hpp"

#include "program/s1a.hpp"
#include "program/ringlog.hpp"

#include <cstring>

S1aResult g_s1a {};
volatile unsigned g_s1a_step = 0u;

namespace {

/* 步骤编号。HUD 只显示数字，ring 里对照这张表。 */
enum StepNo : unsigned {
    kWorkerStart  = 1,
    kCreateIn     = 2,
    kCreateOut    = 3,
    kOwnerFindIn  = 4,
    kOwnerMapIn   = 5,
    kOwnerMapOut  = 6,
    kSlaveFindIn  = 7,
    kSlaveMapIn   = 8,
    kSlaveMapOut  = 9,
    kExec0In      = 10,
    kExec0Out     = 11,
    kHold10       = 12,
    kExec1Out     = 13,
    kHold20       = 14,
    kExec2Out     = 15,
    kHold30       = 16,
    kExec3Out     = 17,
    kCleanup      = 18,
    kDone         = 50,
};

/* 16 MiB 源区。.bss（NOBITS），不增大 subsdk8 文件，只在加载时占进程
 * 地址空间；实际物理页由内核在创建 CodeMemory 时转成 code region。
 * 这与 l1b 的 16 MiB 段、S0 的 64 KiB 源是同一套机制。 */
alignas(PAGE_SIZE)
u8 s_Src[S1A_CODE_BYTES];

/* worker 栈。8 KiB：不递归、不格式化、不碰 stdio。 */
alignas(PAGE_SIZE)
u8 s_worker_stack[0x2000];

/* 四个桩：mov w0,#imm ; ret。不同立即数用来证明 RW 全程可写、Rx 全程
 * 能看到新写入的指令（否则四次都会返回同一个值）。 */
constexpr u32 kStubRet = 0xD65F03C0u;
constexpr u32 StubMov(u32 imm) { return 0x52800000u | (imm << 5); }
constexpr unsigned kExpect0 = 0x4Du;
constexpr unsigned kExpect1 = 0x4Eu;
constexpr unsigned kExpect2 = 0x4Fu;
constexpr unsigned kExpect3 = 0x50u;

unsigned ToMb(u64 v) { return static_cast<unsigned>(v >> 20); }

/* ---- ring 写前日志：不用 stdio（裸线程 reent 未验证）--------------- */
char* AppendText(char* p, const char* s) {
    while (*s != '\0') { *p++ = *s++; }
    return p;
}
char* AppendUint(char* p, unsigned v) {
    char tmp[12]; int t = 0;
    if (v == 0u) tmp[t++] = '0';
    while (v != 0u && t < static_cast<int>(sizeof(tmp))) {
        tmp[t++] = static_cast<char>('0' + (v % 10u)); v /= 10u;
    }
    while (t > 0) *p++ = tmp[--t];
    return p;
}
char* AppendHex(char* p, unsigned v) {
    static const char* kHex = "0123456789ABCDEF";
    char tmp[12]; int t = 0;
    if (v == 0u) tmp[t++] = '0';
    while (v != 0u && t < static_cast<int>(sizeof(tmp))) {
        tmp[t++] = kHex[v & 0xFu]; v >>= 4;
    }
    *p++ = '0'; *p++ = 'x';
    while (t > 0) *p++ = tmp[--t];
    return p;
}
void Step(unsigned n, const char* what) {
    __atomic_store_n(&g_s1a_step, n, __ATOMIC_RELEASE);
    char buf[96]; char* p = buf;
    p = AppendText(p, "S1 st="); p = AppendUint(p, n);
    p = AppendText(p, " "); p = AppendText(p, what);
    *p = '\0';
    ringlog::AppendLine(buf);
}
void StepRc(unsigned n, const char* what, unsigned rc) {
    __atomic_store_n(&g_s1a_step, n, __ATOMIC_RELEASE);
    char buf[112]; char* p = buf;
    p = AppendText(p, "S1 st="); p = AppendUint(p, n);
    p = AppendText(p, " "); p = AppendText(p, what);
    p = AppendText(p, " rc="); p = AppendHex(p, rc);
    *p = '\0';
    ringlog::AppendLine(buf);
}

/* 写桩到 RW 视图，clean D-cache，然后从 Rx 视图取指执行。
 * imm 不同 → 返回值不同 → 证明这次写入真的被 CPU 取到了。 */
unsigned WriteAndExec(u8* rw, u8* rx, u32 imm) {
    volatile u32* code = reinterpret_cast<volatile u32*>(rw);
    code[0] = StubMov(imm);
    code[1] = kStubRet;
    armDCacheClean(rw, PAGE_SIZE);
    armICacheInvalidate(rx, PAGE_SIZE);
    using Fn = unsigned (*)();
    return reinterpret_cast<Fn>(rx)();
}

void QueryMem(unsigned& used, unsigned& total) {
    u64 u = 0, t = 0;
    svcGetInfo(&u, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&t, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    used = ToMb(u); total = ToMb(t);
}

/* ---- worker 线程主体 -------------------------------------------------- */
void Run(S1aResult& r) {
    QueryMem(r.used_mb, r.total_mb);

    Step(kCreateIn, "create-16mib");
    Handle h = INVALID_HANDLE;
    r.create_rc = static_cast<unsigned>(
        svcCreateCodeMemory(&h, s_Src, S1A_CODE_BYTES));
    StepRc(kCreateOut, "create", r.create_rc);
    if (R_FAILED(static_cast<Result>(r.create_rc))) return;

    Step(kOwnerFindIn, "find-owner");
    void* owner = virtmemFindCodeMemory(S1A_CODE_BYTES, 0);
    if (owner == nullptr) {
        r.owner_rc = 0xFFFFFFFFu;
        StepRc(kOwnerMapOut, "find-owner", r.owner_rc);
        svcCloseHandle(h);
        return;
    }
    r.rw_addr = reinterpret_cast<unsigned long long>(owner);

    Step(kOwnerMapIn, "map-owner-rw");
    r.owner_rc = static_cast<unsigned>(svcControlCodeMemory(
        h, CodeMapOperation_MapOwner, owner, S1A_CODE_BYTES, Perm_Rw));
    StepRc(kOwnerMapOut, "map-owner", r.owner_rc);
    if (R_FAILED(static_cast<Result>(r.owner_rc))) {
        svcCloseHandle(h);
        return;
    }

    Step(kSlaveFindIn, "find-slave");
    void* slave = virtmemFindCodeMemory(S1A_CODE_BYTES, 0);
    if (slave == nullptr) {
        r.slave_rc = 0xFFFFFFFFu;
        StepRc(kSlaveMapOut, "find-slave", r.slave_rc);
        svcControlCodeMemory(h, CodeMapOperation_UnmapOwner,
                             owner, S1A_CODE_BYTES, 0);
        svcCloseHandle(h);
        return;
    }
    r.rx_addr = reinterpret_cast<unsigned long long>(slave);

    Step(kSlaveMapIn, "map-slave-rx");
    r.slave_rc = static_cast<unsigned>(svcControlCodeMemory(
        h, CodeMapOperation_MapSlave, slave, S1A_CODE_BYTES, Perm_Rx));
    StepRc(kSlaveMapOut, "map-slave", r.slave_rc);
    if (R_FAILED(static_cast<Result>(r.slave_rc))) {
        svcControlCodeMemory(h, CodeMapOperation_UnmapOwner,
                             owner, S1A_CODE_BYTES, 0);
        svcCloseHandle(h);
        return;
    }

    u8* rw = static_cast<u8*>(owner);
    u8* rx = static_cast<u8*>(slave);

    /* t=0: 写 0x4D 并执行。 */
    Step(kExec0In, "exec0-4d");
    r.exec_vals[0] = WriteAndExec(rw, rx, kExpect0);
    StepRc(kExec0Out, "exec0", r.exec_vals[0]);

    /* t=10/20/30s: 每次写不同立即数再执行。sleep 用 svcSleepThread，
     * 不碰 fs、不占 CPU；worker 优先级最低，不影响游戏渲染。 */
    svcSleepThread(10LL * 1000 * 1000 * 1000);
    Step(kHold10, "hold-10s");
    {
        r.exec_vals[1] = WriteAndExec(rw, rx, kExpect1);
        StepRc(kExec1Out, "exec1", r.exec_vals[1]);
    }

    svcSleepThread(10LL * 1000 * 1000 * 1000);
    Step(kHold20, "hold-20s");
    {
        r.exec_vals[2] = WriteAndExec(rw, rx, kExpect2);
        StepRc(kExec2Out, "exec2", r.exec_vals[2]);
        unsigned used = 0, total = 0;
        QueryMem(used, total);
        r.hold_mb = used;
    }

    svcSleepThread(10LL * 1000 * 1000 * 1000);
    Step(kHold30, "hold-30s");
    r.exec_vals[3] = WriteAndExec(rw, rx, kExpect3);
    StepRc(kExec3Out, "exec3", r.exec_vals[3]);

    /* 四次执行全部等于各自期望值才算持有成功。held 初值 1，任何一次
     * 不对就改成 2（"执行不对"），与"还没跑"的 0 区分开。 */
    if (r.exec_vals[0] != kExpect0 || r.exec_vals[1] != kExpect1 ||
        r.exec_vals[2] != kExpect2 || r.exec_vals[3] != kExpect3) {
        r.held = 2u;
    }

    /* 收尾：先拆 slave，再拆 owner，最后关对象。 */
    Step(kCleanup, "cleanup");
    unsigned clean = 1u;
    if (R_FAILED(svcControlCodeMemory(h, CodeMapOperation_UnmapSlave,
                                      slave, S1A_CODE_BYTES, 0))) clean = 0u;
    if (R_FAILED(svcControlCodeMemory(h, CodeMapOperation_UnmapOwner,
                                      owner, S1A_CODE_BYTES, 0))) clean = 0u;
    svcCloseHandle(h);
    r.clean = clean;
}

/* 裸线程入口包装：从入口返回不会自己结束，必须显式 svcExitThread。 */
void WorkerTrampoline(void* arg) {
    s1a_probe_thread_entry(arg);
    svcExitThread();
}

}  // namespace

void s1a_probe_thread_entry(void* arg) {
    (void)arg;
    Step(kWorkerStart, "worker-start");
    S1aResult& r = g_s1a;
    if (r.ran != 0u) return;
    std::memset(&r, 0, sizeof(r));
    r.ran = 1u;
    r.held = 1u;                 /* 假设全程正常，任何一次执行不对会清 0 */
    Run(r);
    Step(kDone, "done");
}

void s1a_probe_thread_failed(unsigned rc) {
    StepRc(0u, "worker-create-failed", rc);
}

void s1a_probe_start(int build_no) {
    (void)build_no;
    static bool s_started = false;
    if (s_started) return;
    s_started = true;

    Handle thread = INVALID_HANDLE;
    Result rc = svcCreateThread(&thread, reinterpret_cast<void*>(&WorkerTrampoline),
                                nullptr, s_worker_stack + sizeof(s_worker_stack),
                                0x3B, -2);
    if (R_FAILED(rc)) {
        rc = svcCreateThread(&thread, reinterpret_cast<void*>(&WorkerTrampoline),
                             nullptr, s_worker_stack + sizeof(s_worker_stack),
                             0x2C, -2);
    }
    if (R_FAILED(rc)) {
        s1a_probe_thread_failed(static_cast<unsigned>(rc));
        return;
    }
    Result src = svcStartThread(thread);
    if (R_FAILED(src)) {
        s1a_probe_thread_failed(static_cast<unsigned>(src));
        svcCloseHandle(thread);
        return;
    }
    svcCloseHandle(thread);   /* 不等它 —— 等就把主线程绑回探针了 */
}
