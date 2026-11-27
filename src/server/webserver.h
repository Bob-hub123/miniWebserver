#pragma once
#include <netinet/in.h>
#include <sys/epoll.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

#include "http/http_request.h"
#include "http/http_response.h"
#include "threadpool/threadpool.h"
#include "timer/timer.h"

constexpr int MAX_EVENTS = 1024;
// 空闲连接超时：连上不发数据、或 keep-alive 空闲超过此时长即回收（调成 10s 方便观察）
constexpr int64_t kIdleTimeoutMs = 10 * 1000;
// epoll_wait 最长等待：即使没有连接要到期，也定期醒来跑一遍回收逻辑
constexpr int64_t kMaxWaitMs = 5000;

// 每连接的状态
struct Conn {
    std::string in_buf;   // 累积的请求数据（解决 ET 分片、半包、pipeline 丢数据）
    std::string out_buf;  // 没写完的响应，等 EPOLLOUT 接着写
    size_t out_pos = 0;
    bool busy = false;    // 主线程 Submit 任务时置位：该 fd 正被某个 worker 处理
    bool closed = false;  // 定时器判定超时但 worker 正在处理：只标记，worker 收尾时关
};

// 主线程（Reactor）：accept + epoll_wait + 定时器回收 + 任务入队，不做任何 IO/解析
// 工作线程（线程池）：ET 循环读 -> HTTP 解析 -> 写响应 -> 收尾（挂回或关闭）
class WebServer {
public:
    WebServer(int port, int threads);
    ~WebServer();

    void Run();  // 主事件循环，阻塞运行

private:
    // —— epoll 辅助 ——
    void AddFd(int fd, uint32_t events);
    void ModFdLocked(int fd, uint32_t events);  // 需在 conn_mtx_ 锁内调用

    // —— 主线程执行 ——
    void HandleAccept();                // ET 模式下循环 accept 直到 EAGAIN
    void CloseIdle(int fd);             // 定时器回调：空闲直接关，busy 只标记

    // —— 工作线程执行 ——
    void OnProcess(int fd);             // 读 + 解析 + 写
    void OnWrite(int fd);               // 接着写未完成的响应
    bool CloseConn(int fd);             // 幂等关闭，返回是否真的关了
    void Finish(int fd, uint32_t next_ev, bool force_close);  // worker 收尾统一入口

    int listen_fd_ = -1;
    int epfd_ = -1;
    int port_;
    sockaddr_in addr_{};

    ThreadPool pool_;
    TimerHeap timers_;
    std::unordered_map<int, Conn> conns_;
    // 一把锁保护 conns_ 增删改 + busy/closed 状态 + fd 生命周期（epoll_ctl/close）
    // 把 fd 的"挂回"和"关闭"串行化，避免 fd 数字被新连接复用导致的误操作竞态
    std::mutex conn_mtx_;
};
