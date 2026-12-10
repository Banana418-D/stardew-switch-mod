/* S0 探针 · libnx 侧实现（v668）。
 *
 * 这个 TU 只做一件事：把探针塞进一个独立的线程，让主线程立刻走人。
 *
 * v667 的教训：探针跑在游戏主线程上，任何一步挂住 = 整局游戏冻在最后一帧，
 * 连 hbmenu 都进不去，只能长按 12 秒断电。诊断代码没有资格把机器拖下水。
 *
 * v668 的分工：
 *   s0probe.cpp（这里，libnx）  建线程、启动、失败时留痕
 *   s0area.cpp （exlaunch）     真正的 svc 动作 + 每一步的写前日志
 *
 * 这里不再写 SD 卡。sdlog 的历史结论很明确：在游戏进程里开 fs 会话会冻机
 * （v645/v646），而探针的结论不该依赖一个已知会冻机的通道 —— 它只进 RAM
 * ring，由 Tesla overlay 那个独立进程导出。
 *
 * 线程用裸 svcCreateThread，不用 libnx 的 threadCreate：后者要往 Thread 结构
 * 里塞 tls/IPC 缓冲，在 Module 加载方式下这套初始化没有走过；探针线程只需
 * 要一条栈和入口，不该为了省几行代码去赌 libnx 的线程初始化。 */

#include "program/s0probe.hpp"

#include <switch.h>

namespace {

/* 线程栈。8 KiB 够用：探针线程不做递归、不做格式化、不碰 stdio。
 * 用字面量 0x1000 对齐（libnx 的头里没有 PAGE_SIZE 这个宏）。 */
alignas(0x1000)
u8 s_worker_stack[0x2000];

/* 入口包装。裸 svcCreateThread 起的线程从入口返回并不会结束自己（那是
 * libnx 的 ThreadEntry 帮它做的事），所以这里必须显式 svcExitThread。 */
void WorkerTrampoline(void* arg) {
    s0_probe_thread_entry(arg);
    svcExitThread();
    for (;;) {
    }
}

}  // namespace

void s0_probe_late_start(int build_no) {
    static bool s_started = false;
    if (s_started) {
        return;
    }
    s_started = true;
    (void)build_no;

    Handle thread = INVALID_HANDLE;

    /* 优先级 0x3B 是最低档：探针慢一点没关系，让游戏的渲染和音频线程永远
     * 排在前面。真挂住的时候，至少画面还在动、玩家还能存档退出。
     *
     * 0x3B 万一被进程的优先级上下限拒掉，退回 0x2C 再试一次 —— 探针跑得
     * 快慢不重要，不能因为一个优先级常量浪费一次上机。 */
    Result rc = svcCreateThread(
        &thread, reinterpret_cast<void*>(&WorkerTrampoline), nullptr,
        s_worker_stack + sizeof(s_worker_stack), 0x3B, -2);
    if (R_FAILED(rc)) {
        rc = svcCreateThread(
            &thread, reinterpret_cast<void*>(&WorkerTrampoline), nullptr,
            s_worker_stack + sizeof(s_worker_stack), 0x2C, -2);
    }

    if (R_FAILED(rc)) {
        s0_probe_thread_failed(static_cast<unsigned>(rc));
        return;
    }

    const Result src = svcStartThread(thread);
    if (R_FAILED(src)) {
        s0_probe_thread_failed(static_cast<unsigned>(src));
        svcCloseHandle(thread);
        return;
    }

    /* 句柄可以立刻关：线程对象由内核自己持有，关句柄只是放弃"我能等它"
     * 的权利。我们本来也不等 —— 等就等于把主线程重新绑回探针上。 */
    svcCloseHandle(thread);
}
