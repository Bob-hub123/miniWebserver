#pragma once
#include <netinet/in.h>
#include <sys/epoll.h>

#include <mutex>
#include <string>
#include <unordered_map>

#include "http/http_request.h"
#include "http/http_response.h"
#include "threadpool/threadpool.h"

constexpr int MAX_EVENTS = 1024;

// 每连接的状态（骨架版只存未写完的响应缓冲）
// 迭代方向：每连接输入缓冲、状态机、定时器节点
struct Conn {
    std::string out_buf;  // 没写完的响应，等 EPOLLOUT 接着写
    size_t out_pos = 0;
};

// 主线程（Reactor）：只做 accept + epoll_wait + 任务入队，绝不读写业务 fd
// 工作线程（线程池）：ET 循环读 -> HTTP 解析 -> 写响应 -> 重新挂回 epoll
class WebServer {
public:
    WebServer(int port, int threads);
    ~WebServer();

    void Run();  // 主事件循环，阻塞运行

private:
    // —— epoll 辅助 ——
    void AddFd(int fd, uint32_t events);
    void ModFd(int fd, uint32_t events);  // ONESHOT 处理完后必须重新挂回
    void DelFd(int fd);

    // —— 主线程执行 ——
    void HandleAccept();  // ET 模式下循环 accept 直到 EAGAIN

    // —— 工作线程执行 ——
    void OnProcess(int fd);  // 读 + 解析 + 写
    void OnWrite(int fd);    // 接着写未完成的响应
    void CloseConn(int fd);

    int listen_fd_ = -1;
    int epfd_ = -1;
    int port_;
    sockaddr_in addr_{};

    ThreadPool pool_;
    std::unordered_map<int, Conn> conns_;
    std::mutex conn_mtx_;  // 主线程 accept 插入 / 工作线程读写，需互斥
};
