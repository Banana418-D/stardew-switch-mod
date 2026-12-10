#pragma once

/* S0：游戏进程内的「可执行代码页」可用性探针。
 *
 * 唯一要回答的问题：在《星露谷》这个进程里，能不能把一块数据页变成可执行的
 * 代码页 —— 也就是 mono 的 JIT arena 到底有没有落脚的地方。
 *
 * 为什么必须单独测：
 *   独立 NRO（p0g4b）在空进程里用 jitCreate 拿到过 16 MiB，但那走的是 hbl
 *   给 homebrew 开的口子（npdm 的 jit 标志 + syscall hint），《星露谷》的
 *   npdm 是零售配置，几乎肯定没有这两样。所以 p0g4b 的结果不能外推。
 *
 * v667：上一版测的是「数据页的 RW 别名」（svcMapProcessMemory），那是 hook
 * 早就在硬件上跑通的机制，测它等于没测。这一版换成三条真正的候选路径，
 * 每条都只记录原始返回码，不 abort、不断言：
 *
 *   A. svcCreateCodeMemory + svcControlCodeMemory(MapOwner/MapSlave)
 *        libnx jitCreate 的 CodeMemory 分支。4.0.0+ 引入，5.0.0+ 在"同一
 *        进程既是所有者又是使用者"时会拒绝（除非打了内核补丁）。
 *   B. svcMapProcessCodeMemory + svcSetProcessMemoryPermission(Perm_Rx)
 *        "把普通内存当代码映射"，NRO 加载器用的就是这条。要求源内存是被
 *        内核认作可重映射的类型。
 *   C. svcQueryMemory 读源内存的 state 位
 *        MemState_ProcessPermChangeAllowed / MapAllowed 这两个位直接反映
 *        内核对这块内存的态度 —— 就算 A/B 都被拒，这里也能说明"是权限不
 *        够"还是"内存类型不对"。
 *
 * 分两个翻译单元，故意隔开：
 *   s0area.cpp   —— exlaunch 侧（common.hpp），做真正的 svc 操作
 *   s0probe.cpp  —— libnx 侧（<switch.h>），只负责把结果写到 SD 卡
 * 两边都定义 u8/u32/u64，混在一个 TU 里会冲突（sdlog.cpp 顶上写过同样的话）。
 * 所以这个头文件不放任何 include，只用内置类型传结果。 */

/* 探针源区大小。64 KiB 足够证明机制（跨 16 页），又不会让 subsdk8 膨胀。
 * 真正需要的 16 MiB 是"机制通了之后怎么扩容"的问题，不是这一轮的问题。 */
constexpr unsigned S0_CODE_BYTES = 0x10000u;

/* 结果用纯 POD，两个 TU 都能安全传递。 */
struct S0Result {
    unsigned           ran;
    unsigned           used_mb;
    unsigned           total_mb;
    unsigned           resv16_ok;      /* 地址空间能放 16 MiB */
    unsigned           resv64_ok;      /* 地址空间能放 64 MiB */
    unsigned           proc_handle;    /* 取到自有进程句柄 = 1 */

    /* 源内存（.bss 里那块 64 KiB）的内核视图 */
    unsigned long long src_addr;
    unsigned           src_state;      /* MemoryInfo.state 原始位 */
    unsigned           src_perm;       /* MemoryInfo.perm */

    /* 路由 A：CodeMemory 对象 */
    unsigned           ccm_create_rc;  /* svcCreateCodeMemory */
    unsigned           ccm_owner_rc;   /* svcControlCodeMemory MapOwner RW */
    unsigned long long ccm_owner_addr;
    unsigned           ccm_slave_rc;   /* svcControlCodeMemory MapSlave Rx */
    unsigned long long ccm_slave_addr;
    unsigned           ccm_exec_ret;   /* 真的跳进去执行，期望 0x4D */
    unsigned           ccm_clean;      /* 收尾（unmap + close）是否全部成功 */

    /* 路由 B：普通内存当代码映射 */
    unsigned           mpm_find_ok;    /* 找到 code-memory 落点 */
    unsigned long long mpm_addr;
    unsigned           mpm_map_rc;     /* svcMapProcessCodeMemory */
    unsigned           mpm_perm_rc;    /* svcSetProcessMemoryPermission Rx */
    unsigned           mpm_exec_ret;   /* 期望 0x4D */
    unsigned           mpm_clean;      /* 收尾是否成功 */
};

extern S0Result g_s0_early;
extern S0Result g_s0_late;

/* v668：步骤计数器。
 *
 * 每一处"即将做出可能挂死的动作"之前把它 +1 并往 RAM ring 写一行。两件事
 * 同时成立才有用：游戏真冻住时，最后写进去的那一行就是答案。
 *
 *   HUD 上直接读它（main.cpp 的那行 "S0 st=..."），所以哪怕 overlay 打不
 *   开、SD 卡也读不出来，一张截图就够定位。
 *
 *   编号是固定的，见 s0area.cpp 里的 kStep*。0 = 还没开始。 */
extern volatile unsigned g_s0_step;

/* 早期探针：exl_main 里调用，此时还在 rtld 初始化阶段。
 * 只查内存统计和地址空间，不映射、不写、不碰 fs —— 这个阶段任何失误
 * 都会变成"游戏启动报错"，代价太高。 */
void s0_probe_early(void);

/* 完整探针：由 s0_probe_late_start 起的 worker 线程调用，跑 A/B/C 三条路径。 */
void s0_probe_late_run(void);

/* v668：主线程唯一入口。
 *
 * 签名与 v667 的 s0_probe_late_and_report 一样，语义完全不同：这里只起一个
 * worker 线程然后立刻返回，绝不在主线程上做任何 svc 或 fs 调用。
 *
 * 为什么必须这样：v667 把三条候选路径直接跑在主线程上，结果整局游戏冻死、
 * 连 hbmenu 都进不去，只能长按 12 秒断电。一个诊断探针没有资格把整台机器
 * 拖下水。改成 worker 线程之后，最坏情况是"探针线程挂住、游戏照常玩"，
 * 玩家可以正常退出，我们再从 ring / 截图里读它走到了哪一步。
 *
 * 报告也不再写 SD 卡：sdlog 的历史结论是"游戏进程里开 fs 会话会冻机"
 * （v645/v646），所以结论只进 RAM ring + HUD，由 overlay 负责导出。 */
void s0_probe_late_start(int build_no);

/* worker 线程的入口与建线程失败的回执，实现在 s0area.cpp（exlaunch 侧）。
 * 分开是为了让 s0probe.cpp 永远不需要 include ringlog —— 那个 TU 只碰 libnx。 */
void s0_probe_thread_entry(void* arg);
void s0_probe_thread_failed(unsigned rc);
