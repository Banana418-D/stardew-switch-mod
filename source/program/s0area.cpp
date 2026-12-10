/* S0 探针 · exlaunch 侧实现（v668）。
 *
 * 只用 exlaunch 的头（common.hpp 走 types.h + lib/nx/nx.h），不 include
 * <switch.h> —— 两边都定义 u8/u32/u64，同一个 TU 里会冲突。
 *
 * 三条候选路径，全部只记原始返回码：
 *
 *   A. svcCreateCodeMemory + svcControlCodeMemory(MapOwner R/W, MapSlave Rx)
 *      这是 libnx jitCreate 的 CodeMemory 分支，也是 Switch 上 JIT 的标准
 *      形态。注意 libnx 自己的注释：5.0.0+ 在"同一进程既持有 CodeMemory
 *      对象又去 map 它"时会拒绝，除非内核被补过。
 *
 *   B. svcMapProcessCodeMemory + svcSetProcessMemoryPermission(Perm_Rx)
 *      文档原话是「把某个进程的普通 heap 映射成可执行代码（加载 NRO 用的）」。
 *      这条对源内存的类型有要求，所以先 svcQueryMemory 把源内存的 state 位
 *      记下来，拒了也能量化"是权限不足还是类型不对"。
 *
 *   C. svcQueryMemory
 *      MemState_ProcessPermChangeAllowed(bit14) / MapAllowed(bit15) 直接
 *      反映内核对这块内存的态度。
 *
 * v668 的两条纪律（v667 用整机冻死换来的）：
 *
 *   1. 每一步之前先落一个"步骤号"到 RAM ring，步骤号同时被 HUD 读走。
 *      真挂住的时候，ring 的最后一行 / 屏幕上的数字就是答案 —— v667 什么
 *      都没留下，正是因为整份报告是"跑完才写"的。
 *   2. 执行桩之前先确认目标页真的有执行权限（svcQueryMemory 读 perm）。
 *      没有 X 位就跳过调用，记 perm-no-x：调用一个没有执行权限的页只会
 *      送出一条 abort，把"权限被拒"变成"游戏崩了"，白白浪费一次上机。
 *
 * 什么时候跳进代码页：只有 A/B 全链路 rc==0 且目标页 perm&X 时才调。
 * 调的是自己写的 `mov w0,#0x4D; ret`，不碰任何内存。 */

#include "common.hpp"

#include "program/s0probe.hpp"
#include "program/ringlog.hpp"
#include "lib/util/sys/cur_proc_handle.hpp"

#include <cstring>

S0Result g_s0_early {};
S0Result g_s0_late {};
volatile unsigned g_s0_step = 0u;

namespace {

/* 步骤编号。改这里必须同时改两处：HUD 只显示数字，人在日志里对照这张表。 */
enum StepNo : unsigned {
    kStepWorkerStart   = 1,
    kStepCQueryIn      = 2,
    kStepCQueryOut     = 3,
    kStepProcIn        = 4,
    kStepProcOut       = 5,
    kStepACreateIn     = 6,
    kStepACreateOut    = 7,
    kStepAOwnerFindIn  = 8,
    kStepAOwnerFindOut = 9,
    kStepAOwnerMapIn   = 10,
    kStepAOwnerMapOut  = 11,
    kStepASlaveFindIn  = 12,
    kStepASlaveFindOut = 13,
    kStepASlaveMapIn   = 14,
    kStepASlaveMapOut  = 15,
    kStepAExecIn       = 16,
    kStepAExecOut      = 17,
    kStepACleanup      = 18,
    kStepBFindIn       = 30,
    kStepBFindOut      = 31,
    kStepBReserveIn    = 32,
    kStepBReserveOut   = 33,
    kStepBMapIn        = 34,
    kStepBMapOut       = 35,
    kStepBPermIn       = 36,
    kStepBPermOut      = 37,
    kStepBExecIn       = 38,
    kStepBExecOut      = 39,
    kStepBCleanup      = 40,
    kStepDone          = 50,
};

/* 源内存。放在 .bss（普通 RW 数据），故意不放 .text：要测的就是"普通内存
 * 能不能变成代码"，放 .text 里等于自欺欺人。 */
alignas(PAGE_SIZE)
u8 s_Src[S0_CODE_BYTES];

/* 写进源区的桩：mov w0, #0x4D ; ret  ->  调用返回 77。
 * 手写机器码而不是 C 函数，是因为这段字节要跨两种映射视图存在，编译器
 * 不该对它有意见。 */
constexpr u32 kStubMovW0_77 = 0x528009A0u;  /* mov  w0, #0x4D */
constexpr u32 kStubRet      = 0xD65F03C0u;  /* ret            */
constexpr unsigned kExpectRet = 0x4Du;

unsigned ToMb(u64 v) {
    return static_cast<unsigned>(v >> 20);
}

/* ---- ring 写前日志 ------------------------------------------------------
 * 不用 stdio：worker 线程是新起的裸线程，newlib 的 reent/锁在模块上下文里
 * 没有经过验证，而这几行是"挂了之后唯一的证词"，不能有任何不确定性。
 * 所以自己拼字符串，只调用 ringlog::AppendLine（纯内存搬运 + 原子序）。 */
char* AppendText(char* p, const char* s) {
    while (*s != '\0') {
        *p++ = *s++;
    }
    return p;
}

char* AppendUint(char* p, unsigned v) {
    char tmp[12];
    int t = 0;
    if (v == 0u) {
        tmp[t++] = '0';
    }
    while (v != 0u && t < static_cast<int>(sizeof(tmp))) {
        tmp[t++] = static_cast<char>('0' + (v % 10u));
        v /= 10u;
    }
    while (t > 0) {
        *p++ = tmp[--t];
    }
    return p;
}

char* AppendHexCode(char* p, unsigned v) {
    static const char* kHex = "0123456789ABCDEF";
    char tmp[12];
    int t = 0;
    if (v == 0u) {
        tmp[t++] = '0';
    }
    while (v != 0u && t < static_cast<int>(sizeof(tmp))) {
        tmp[t++] = kHex[v & 0xFu];
        v >>= 4;
    }
    *p++ = '0';
    *p++ = 'x';
    while (t > 0) {
        *p++ = tmp[--t];
    }
    return p;
}

/* 进入一步：先把步骤号发出去（HUD 立刻能读到），再往 ring 记一行。
 * 顺序不能反 —— 万一 AppendLine 自己出问题，HUD 上还是对的。 */
void Step(unsigned n, const char* what) {
    __atomic_store_n(&g_s0_step, n, __ATOMIC_RELEASE);
    char buf[96];
    char* p = buf;
    p = AppendText(p, "S0 st=");
    p = AppendUint(p, n);
    p = AppendText(p, " ");
    p = AppendText(p, what);
    *p = '\0';
    ringlog::AppendLine(buf);
}

/* 一步做完：把原始返回码记进 ring。rc 一律按 32 位原样打，不做解释。 */
void StepRc(unsigned n, const char* what, unsigned rc) {
    __atomic_store_n(&g_s0_step, n, __ATOMIC_RELEASE);
    char buf[112];
    char* p = buf;
    p = AppendText(p, "S0 st=");
    p = AppendUint(p, n);
    p = AppendText(p, " ");
    p = AppendText(p, what);
    p = AppendText(p, " rc=");
    p = AppendHexCode(p, rc);
    *p = '\0';
    ringlog::AppendLine(buf);
}

void StepAddr(unsigned n, const char* what, u64 addr) {
    __atomic_store_n(&g_s0_step, n, __ATOMIC_RELEASE);
    char buf[112];
    char* p = buf;
    p = AppendText(p, "S0 st=");
    p = AppendUint(p, n);
    p = AppendText(p, " ");
    p = AppendText(p, what);
    p = AppendText(p, " @");
    p = AppendHexCode(p, static_cast<unsigned>(addr & 0xFFFFFFFFull));
    *p = '\0';
    ringlog::AppendLine(buf);
}

void PutStub(volatile u32* p) {
    p[0] = kStubMovW0_77;
    p[1] = kStubRet;
}

/* 这个地址上的页到底有没有执行权限。有才准跳 —— 没有 X 位还跳，等于用
 * 一条 abort 换掉一条日志。 */
bool HasExecPerm(u64 addr) {
    MemoryInfo mi {};
    u32 page = 0;
    if (R_FAILED(svcQueryMemory(&mi, &page, addr))) {
        return false;
    }
    return (mi.perm & Perm_X) != 0u;
}

/* 跳进刚映射出来的代码页。前面必须已经 clean D-cache + invalidate I-cache，
 * 否则取到的可能还是旧的零页。 */
int ExecStub(u64 addr) {
    armICacheInvalidate(reinterpret_cast<void*>(addr), PAGE_SIZE);
    using Fn = int (*)();
    return reinterpret_cast<Fn>(addr)();
}

void QueryMemory(unsigned& used_mb, unsigned& total_mb) {
    u64 used = 0;
    u64 total = 0;
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    used_mb = ToMb(used);
    total_mb = ToMb(total);
}

/* ---- 路由 A ------------------------------------------------------------ */
void RunCodeMemoryRoute(S0Result& r, const Handle proc) {
    (void)proc;

    Step(kStepACreateIn, "A:create-code-memory");
    Handle h = INVALID_HANDLE;
    r.ccm_create_rc = static_cast<unsigned>(
        svcCreateCodeMemory(&h, s_Src, S0_CODE_BYTES));
    StepRc(kStepACreateOut, "A:create", r.ccm_create_rc);
    if (R_FAILED(static_cast<Result>(r.ccm_create_rc))) {
        return;
    }

    Step(kStepAOwnerFindIn, "A:find-owner");
    void* owner = virtmemFindCodeMemory(S0_CODE_BYTES, 0);
    StepAddr(kStepAOwnerFindOut, "A:find-owner",
             reinterpret_cast<u64>(owner));
    if (owner == nullptr) {
        svcCloseHandle(h);
        r.ccm_clean = 0u;
        return;
    }

    r.ccm_owner_addr = reinterpret_cast<unsigned long long>(owner);
    Step(kStepAOwnerMapIn, "A:map-owner-rw");
    r.ccm_owner_rc = static_cast<unsigned>(svcControlCodeMemory(
        h, CodeMapOperation_MapOwner, owner, S0_CODE_BYTES, Perm_Rw));
    StepRc(kStepAOwnerMapOut, "A:map-owner", r.ccm_owner_rc);

    void* slave = nullptr;
    if (R_SUCCEEDED(static_cast<Result>(r.ccm_owner_rc))) {
        Step(kStepASlaveFindIn, "A:find-slave");
        slave = virtmemFindCodeMemory(S0_CODE_BYTES, 0);
        StepAddr(kStepASlaveFindOut, "A:find-slave",
                 reinterpret_cast<u64>(slave));
        if (slave == nullptr) {
            r.ccm_slave_rc = 0xFFFFFFFFu;
        } else {
            r.ccm_slave_addr = reinterpret_cast<unsigned long long>(slave);
            Step(kStepASlaveMapIn, "A:map-slave-rx");
            r.ccm_slave_rc = static_cast<unsigned>(svcControlCodeMemory(
                h, CodeMapOperation_MapSlave, slave, S0_CODE_BYTES, Perm_Rx));
            StepRc(kStepASlaveMapOut, "A:map-slave", r.ccm_slave_rc);
        }
    }

    if (R_SUCCEEDED(static_cast<Result>(r.ccm_owner_rc)) &&
        R_SUCCEEDED(static_cast<Result>(r.ccm_slave_rc)) && slave != nullptr) {
        PutStub(reinterpret_cast<volatile u32*>(owner));
        armDCacheClean(owner, PAGE_SIZE);
        Step(kStepAExecIn, "A:exec");
        if (HasExecPerm(reinterpret_cast<u64>(slave))) {
            r.ccm_exec_ret = static_cast<unsigned>(ExecStub(
                reinterpret_cast<u64>(slave)));
            StepRc(kStepAExecOut, "A:exec-ret", r.ccm_exec_ret);
        } else {
            /* 页没有 X 位：记录下来，不要跳。exec_ret 填 0xFFFFFFFE 这个
             * 哨兵值 —— 留 0 的话屏幕上和"跳进去了、返回 0"长得一模一样，
             * 一张截图就会读错。 */
            r.ccm_exec_ret = 0xFFFFFFFEu;
            StepRc(kStepAExecOut, "A:exec-skip-no-x", 0xFFFFFFFFu);
        }
    }

    /* 收尾。顺序反过来：先拆 slave，再拆 owner，最后关对象。 */
    Step(kStepACleanup, "A:cleanup");
    unsigned clean = 1u;
    if (R_SUCCEEDED(static_cast<Result>(r.ccm_slave_rc)) && slave != nullptr) {
        if (R_FAILED(svcControlCodeMemory(h, CodeMapOperation_UnmapSlave,
                                         slave, S0_CODE_BYTES, 0))) {
            clean = 0u;
        }
    }
    if (R_SUCCEEDED(static_cast<Result>(r.ccm_owner_rc))) {
        if (R_FAILED(svcControlCodeMemory(h, CodeMapOperation_UnmapOwner,
                                         owner, S0_CODE_BYTES, 0))) {
            clean = 0u;
        }
    }
    svcCloseHandle(h);
    r.ccm_clean = clean;
}

/* ---- 路由 B ------------------------------------------------------------ */
void RunMapProcessCodeRoute(S0Result& r, const Handle proc) {
    if (proc == INVALID_HANDLE) {
        StepRc(kStepBFindIn, "B:no-proc-handle", 0xFFFFFFFFu);
        return;
    }

    Step(kStepBFindIn, "B:find-code-area");
    void* dst = virtmemFindCodeMemory(S0_CODE_BYTES, 0);
    r.mpm_find_ok = (dst != nullptr) ? 1u : 0u;
    StepAddr(kStepBFindOut, "B:find-code-area",
             reinterpret_cast<u64>(dst));
    if (dst == nullptr) {
        return;
    }
    r.mpm_addr = reinterpret_cast<unsigned long long>(dst);

    Step(kStepBReserveIn, "B:reserve");
    VirtmemReservation* rv = virtmemAddReservation(dst, S0_CODE_BYTES);
    if (rv == nullptr) {
        r.mpm_find_ok = 2u;   /* 落点有了但预留失败，和"没找到"分开记 */
        StepRc(kStepBReserveOut, "B:reserve", 0xFFFFFFFFu);
        return;
    }
    StepRc(kStepBReserveOut, "B:reserve", 0);

    const u64 src = reinterpret_cast<u64>(s_Src);
    Step(kStepBMapIn, "B:map-code");
    r.mpm_map_rc = static_cast<unsigned>(svcMapProcessCodeMemory(
        proc, reinterpret_cast<u64>(dst), src, S0_CODE_BYTES));
    StepRc(kStepBMapOut, "B:map-code", r.mpm_map_rc);

    if (R_SUCCEEDED(static_cast<Result>(r.mpm_map_rc))) {
        Step(kStepBPermIn, "B:set-rx");
        r.mpm_perm_rc = static_cast<unsigned>(svcSetProcessMemoryPermission(
            proc, reinterpret_cast<u64>(dst), S0_CODE_BYTES, Perm_Rx));
        StepRc(kStepBPermOut, "B:set-rx", r.mpm_perm_rc);

        if (R_SUCCEEDED(static_cast<Result>(r.mpm_perm_rc))) {
            PutStub(reinterpret_cast<volatile u32*>(s_Src));
            armDCacheClean(s_Src, PAGE_SIZE);
            Step(kStepBExecIn, "B:exec");
            if (HasExecPerm(reinterpret_cast<u64>(dst))) {
                r.mpm_exec_ret = static_cast<unsigned>(ExecStub(
                    reinterpret_cast<u64>(dst)));
                StepRc(kStepBExecOut, "B:exec-ret", r.mpm_exec_ret);
            } else {
                r.mpm_exec_ret = 0xFFFFFFFEu;
                StepRc(kStepBExecOut, "B:exec-skip-no-x", 0xFFFFFFFFu);
            }
        }

        /* 无论执行成功与否都要拆掉映射：留着会让游戏的地址空间少一块，
         * 而且这块内存的 state 已经变成 ModuleCode 了，不拆很脏。 */
        Step(kStepBCleanup, "B:cleanup");
        r.mpm_clean =
            R_SUCCEEDED(svcUnmapProcessCodeMemory(proc, reinterpret_cast<u64>(dst),
                                                  src, S0_CODE_BYTES)) ? 1u : 0u;
    }

    virtmemRemoveReservation(rv);
}

}  // namespace

/* ---- worker 线程入口（由 s0probe.cpp 的裸 svcCreateThread 调进来） ----- */
void s0_probe_thread_entry(void* arg) {
    (void)arg;
    Step(kStepWorkerStart, "worker-start");
    s0_probe_late_run();
}

void s0_probe_thread_failed(unsigned rc) {
    /* 线程都建不起来（线程配额满、优先级被拒）：把原因写清楚，HUD 上停
     * 在 0 —— 那个 0 本身就是结论，别让人以为探针"没跑"。 */
    StepRc(0u, "worker-create-failed", rc);
}

void s0_probe_early(void) {
    S0Result& r = g_s0_early;
    if (r.ran != 0u) {
        return;
    }
    std::memset(&r, 0, sizeof(r));
    r.ran = 1;

    /* 这个阶段只读不写：内存统计 + 地址空间能不能放下 16/64 MiB。
     * 不做任何映射 —— rtld 初始化期间出错就是"游戏启动报错"，代价太高。 */
    QueryMemory(r.used_mb, r.total_mb);

    void* a16 = virtmemFindAslr(16u << 20, 0);
    r.resv16_ok = (a16 != nullptr) ? 1u : 0u;
    if (a16 != nullptr) {
        VirtmemReservation* rv = virtmemAddReservation(a16, 16u << 20);
        if (rv != nullptr) {
            virtmemRemoveReservation(rv);
        }
    }

    void* a64 = virtmemFindAslr(64u << 20, 0);
    r.resv64_ok = (a64 != nullptr) ? 1u : 0u;
}

void s0_probe_late_run(void) {
    S0Result& r = g_s0_late;
    if (r.ran != 0u) {
        return;
    }
    std::memset(&r, 0, sizeof(r));
    r.ran = 1;
    r.src_addr = reinterpret_cast<unsigned long long>(s_Src);

    QueryMemory(r.used_mb, r.total_mb);

    /* 路由 C：先问内核怎么看这块源内存。这一步不改任何状态。 */
    Step(kStepCQueryIn, "C:query-src");
    MemoryInfo mi {};
    u32 page = 0;
    const Result qrc =
        svcQueryMemory(&mi, &page, reinterpret_cast<u64>(s_Src));
    if (R_SUCCEEDED(qrc)) {
        r.src_state = mi.type;
        r.src_perm = mi.perm;
    }
    StepRc(kStepCQueryOut, "C:query-src", static_cast<unsigned>(qrc));

    /* 自有进程句柄。svcMapProcessCodeMemory 不接受 CUR_PROCESS_HANDLE，
     * 必须拿到真正的句柄：新固件走 mesosphere 的 InfoType，老固件退回
     * 一次自发 IPC。这条路径 hook 已经在硬件上跑通了。 */
    Step(kStepProcIn, "proc:handle");
    const Handle proc = exl::util::proc_handle::Get();
    r.proc_handle = (proc != INVALID_HANDLE) ? 1u : 0u;
    StepRc(kStepProcOut, "proc:handle", r.proc_handle);

    /* 顺序是有意的：A 是标准形态，先试它；B 只在 A 连对象都建不起来时
     * 才跑 —— 少一次调用就少一次挂死的机会。 */
    RunCodeMemoryRoute(r, proc);
    if (R_FAILED(static_cast<Result>(r.ccm_create_rc))) {
        RunMapProcessCodeRoute(r, proc);
    }

    Step(kStepDone, "done");
}
