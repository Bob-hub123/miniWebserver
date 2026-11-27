#include "server/webserver.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

// EPOLLIN | ET | ONESHOT | RDHUP：连接 fd 的标准事件组合
// ONESHOT 保证同一 fd 同一时刻只有一个工作线程在处理，避免竞争
static constexpr uint32_t kReadEvent =
    EPOLLIN | EPOLLET | EPOLLRDHUP | EPOLLONESHOT;
static constexpr uint32_t kWriteEvent =
    EPOLLOUT | EPOLLET | EPOLLRDHUP | EPOLLONESHOT;

WebServer::WebServer(int port, int threads) : port_(port), pool_(threads) {}

WebServer::~WebServer() {
    close(listen_fd_);
    close(epfd_);
}

void WebServer::AddFd(int fd, uint32_t events) {
    epoll_event ev {};
    ev.events = events;
    ev.data.fd = fd;
    epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev);
}

void WebServer::ModFd(int fd, uint32_t events) {
    epoll_event ev {};
    ev.events = events;
    ev.data.fd = fd;
    epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev);
}

void WebServer::DelFd(int fd) { epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr); }

void WebServer::HandleAccept() {
    // listen fd 也是 ET：必须循环 accept 到 EAGAIN，否则漏接
    while (true) {
        int conn = accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK);
        if (conn < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // 接完了
            if (errno == EINTR) continue;
            break;
        }
        {
            std::lock_guard<std::mutex> lk(conn_mtx_);
            conns_[conn] = Conn{};
        }
        AddFd(conn, kReadEvent);
        printf("[accept] fd=%d\n", conn);
    }
}

void WebServer::CloseConn(int fd) {
    DelFd(fd);
    close(fd);
    {
        std::lock_guard<std::mutex> lk(conn_mtx_);
        conns_.erase(fd);
    }
    printf("[close] fd=%d\n", fd);
}

void WebServer::Run() {
    // 1. 创建监听 socket（非阻塞）
    listen_fd_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int reuse = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    addr_.sin_family = AF_INET;
    addr_.sin_addr.s_addr = INADDR_ANY;
    addr_.sin_port = htons(port_);
    bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr_), sizeof(addr_));
    listen(listen_fd_, 128);

    // 2. 创建 epoll 实例，注册 listen fd（ET，不加 ONESHOT）
    epfd_ = epoll_create1(0);
    AddFd(listen_fd_, EPOLLIN | EPOLLET);

    printf("listening on 0.0.0.0:%d, thread pool = %zu workers\n", port_,
           pool_.Size());

    // 3. 主事件循环：只做等待 + 分发，不做任何 IO 和解析
    epoll_event events[MAX_EVENTS];
    while (true) {
        int n = epoll_wait(epfd_, events, MAX_EVENTS, -1);
        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;

            if (fd == listen_fd_) {
                HandleAccept();  // 新连接（主线程做，非阻塞，很快）
            } else if (events[i].events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
                pool_.Submit([this, fd] { CloseConn(fd); });
            } else if (events[i].events & EPOLLOUT) {
                pool_.Submit([this, fd] { OnWrite(fd); });
            } else if (events[i].events & EPOLLIN) {
                pool_.Submit([this, fd] { OnProcess(fd); });
            }
        }
    }
}

// 工作线程：ET 模式必须循环读直到 EAGAIN
void WebServer::OnProcess(int fd) {
    std::string in;
    char tmp[4096];
    while (true) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            in.append(tmp, n);
        } else if (n == 0) {
            CloseConn(fd);  // 对端关闭
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // 读空了
            if (errno == EINTR) continue;
            CloseConn(fd);
            return;
        }
    }

    if (in.empty()) {  // 假唤醒：重新挂回等下一次
        ModFd(fd, kReadEvent);
        return;
    }

    // 解析请求（半包则等下一批数据）
    HttpRequest req;
    if (!req.Parse(in)) {
        ModFd(fd, kReadEvent);
        return;
    }

    // 组装并发送响应
    std::string resp = HttpResponse::Build(req.path());
    size_t sent = 0;
    while (sent < resp.size()) {
        ssize_t n = write(fd, resp.data() + sent, resp.size() - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // 内核缓冲满了
        if (errno == EINTR) continue;
        CloseConn(fd);
        return;
    }

    if (sent < resp.size()) {
        // 没写完：暂存剩余数据，挂 EPOLLOUT，等可写事件接着写
        {
            std::lock_guard<std::mutex> lk(conn_mtx_);
            auto it = conns_.find(fd);
            if (it == conns_.end()) return;
            it->second.out_buf = resp.substr(sent);
            it->second.out_pos = 0;
        }
        ModFd(fd, kWriteEvent);
    } else {
        ModFd(fd, kReadEvent);  // ONESHOT：必须重新挂回，否则再也收不到事件
    }
}

// 工作线程：继续写上一次没写完的响应
void WebServer::OnWrite(int fd) {
    std::string out;
    size_t pos = 0;
    {
        std::lock_guard<std::mutex> lk(conn_mtx_);
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;
        out = it->second.out_buf;
        pos = it->second.out_pos;
    }

    while (pos < out.size()) {
        ssize_t n = write(fd, out.data() + pos, out.size() - pos);
        if (n > 0) {
            pos += (size_t)n;
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) continue;
        CloseConn(fd);
        return;
    }

    if (pos >= out.size()) {
        {
            std::lock_guard<std::mutex> lk(conn_mtx_);
            auto it = conns_.find(fd);
            if (it == conns_.end()) return;
            it->second.out_buf.clear();
            it->second.out_pos = 0;
        }
        ModFd(fd, kReadEvent);  // 写完了，切回读事件
    } else {
        {
            std::lock_guard<std::mutex> lk(conn_mtx_);
            auto it = conns_.find(fd);
            if (it == conns_.end()) return;
            it->second.out_pos = pos;
        }
        ModFd(fd, kWriteEvent);  // 还没写完，继续等 EPOLLOUT
    }
}
