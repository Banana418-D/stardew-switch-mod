#pragma once

/* S1a —— 16 MiB CodeMemory 在游戏进程内「创建 + 长期持有」复验。
 *
 * S0（v669）已证明：零售《星露谷》进程里，64 KiB 的
 *   svcCreateCodeMemory → MapOwner(RW) → MapSlave(Rx) → 执行 0x4D
 * 整条链通。那是「机制存在」的证明，不是「mono 能用」的证明。
 *
 * mono 的 arena（p0r_alloc）有两个硬前提，S0 都没测：
 *   1. span 是编译期常量 16 MiB。喂更小的块不是「少用一点」，而是让
 *      p0r 的位图越界写。所以必须一次拿到 16 MiB，不是 256 个 64 KiB。
 *   2. arena 全程持有（整个游戏会话不拆），JIT 反复写 RW 视图、从 Rx
 *      视图取指。S0 是毫秒级建了就拆。
 *
 * S1a 只回答这两件事，不碰 mono、不碰 corlib、不改游戏内存：
 *   - 一次 CreateCodeMemory(16 MiB) + MapOwner/MapSlave 能否成功
 *   - 双视图持有 30 秒（每 10 秒写桩 + 执行一次验证）是否始终稳定
 *
 * 纪律全部继承 S0：独立 worker 线程、失败只记原始 rc、不 abort、
 * 不断言、不碰 fs、每一步先落步骤号（HUD + RAM ring 双通道）。 */

/* 16 MiB —— 与 p0r_alloc 的 span 常量严格一致，不要改成别的值。 */
constexpr unsigned S1A_CODE_BYTES = 0x1000000u;

struct S1aResult {
    unsigned ran;
    unsigned create_rc;      /* svcCreateCodeMemory */
    unsigned owner_rc;       /* ControlCodeMemory MapOwner RW */
    unsigned slave_rc;       /* ControlCodeMemory MapSlave Rx */
    unsigned exec_vals[4];   /* t=0/10/20/30s 四次执行返回值，期望 4D/4E/4F/50 */
    unsigned used_mb;        /* 创建前进程内存 used/total */
    unsigned total_mb;
    unsigned held;           /* 1 全程对 / 0 有一次不对 / 2 = 持有阶段执行不对 */
    unsigned hold_mb;        /* 持有期间最后一次采样的 used */
    unsigned clean;          /* 收尾拆映射 + 关句柄是否全成功 */
    unsigned long long rw_addr;
    unsigned long long rx_addr;
};

extern S1aResult g_s1a;
extern volatile unsigned g_s1a_step;

/* worker 线程入口（exlaunch 侧实现）。 */
void s1a_probe_thread_entry(void* arg);
void s1a_probe_thread_failed(unsigned rc);

/* 主线程唯一入口（libnx 侧实现）：只起线程立刻返回。 */
void s1a_probe_start(int build_no);
