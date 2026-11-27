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

// 需在 conn_mtx_ 锁内调用：让"挂回事件"与"关闭 fd"全局串行，杜绝 fd 复用竞态
void WebServer::ModFdLocked(int fd, uint32_t events) {
    epoll_event ev {};
    ev.events = events;
    ev.data.fd = fd;
    epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev);
}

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
            AddFd(conn, kReadEvent);
        }
        timers_.Add(conn, TimerHeap::NowMs(), kIdleTimeoutMs);  // 建立连接即开始计时
        printf("[accept] fd=%d\n", conn);
    }
}

// 幂等关闭：erase 返回 0 说明已被别人（定时器/另一个 worker）关过
// fd 的 epoll_ctl DEL 和 close 都必须在锁内，防止与"挂回事件"交错
bool WebServer::CloseConn(int fd) {
    {
        std::lock_guard<std::mutex> lk(conn_mtx_);
        if (conns_.erase(fd) == 0) return false;
        epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
        ::close(fd);
    }
    timers_.Remove(fd);
    printf("[close] fd=%d\n", fd);
    return true;
}

// 定时器到期回调（主线程）：空闲直接关；worker 正在处理则只标记
void WebServer::CloseIdle(int fd) {
    {
        std::lock_guard<std::mutex> lk(conn_mtx_);
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;  // 已被关闭（惰性残留节点）
        if (it->second.busy) {
            it->second.closed = true;    // 不强杀，worker 收尾时负责关闭
            return;
        }
    }
    if (CloseConn(fd)) printf("[timeout] fd=%d idle, closed by timer\n", fd);
}

// worker 处理收尾统一入口：清 busy；被定时器标记/强制关闭则关连接，否则挂回下一事件
void WebServer::Finish(int fd, uint32_t next_ev, bool force_close) {
    bool do_close = false;
    {
        std::lock_guard<std::mutex> lk(conn_mtx_);
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;  // 已被定时器关闭
        it->second.busy = false;
        if (force_close || it->second.closed) {
            do_close = true;
        } else {
            ModFdLocked(fd, next_ev);  // ONESHOT：必须重新挂回
        }
    }
    if (do_close) CloseConn(fd);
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

    printf("listening on 0.0.0.0:%d, thread pool = %zu workers, idle timeout = %llds\n",
           port_, pool_.Size(), (long long)(kIdleTimeoutMs / 1000));

    // 3. 主事件循环：等待 + 分发 + 定时回收，不做任何业务 IO
    epoll_event events[MAX_EVENTS];
    while (true) {
        // 等到"最近的定时器到期"为止（无到期则最多 kMaxWaitMs 也醒来一次）
        int timeout = timers_.NextTimeout(TimerHeap::NowMs(), (int)kMaxWaitMs);
        int n = epoll_wait(epfd_, events, MAX_EVENTS, timeout);

        // 无论醒因是什么，先回收到期连接（主线程做，只有 epoll_ctl + close，轻量）
        int64_t now = TimerHeap::NowMs();
        for (int fd : timers_.TakeExpired(now)) CloseIdle(fd);

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;

            if (fd == listen_fd_) {
                HandleAccept();
                continue;
            }

            // 连接可能刚被定时器回收：查不到就丢弃这个事件
            bool exists = false;
            {
                std::lock_guard<std::mutex> lk(conn_mtx_);
                exists = conns_.count(fd) > 0;
                if (exists) conns_[fd].busy = true;
            }
            if (!exists) continue;

            if (events[i].events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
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
    bool peer_closed = false, has_data = false;
    char tmp[4096];
    while (true) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            in.append(tmp, n);
            has_data = true;
        } else if (n == 0) {
            peer_closed = true;  // 对端关闭
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;  // 读空了
            if (errno == EINTR) continue;
            CloseConn(fd);
            return;
        }
    }
    if (peer_closed) {
        CloseConn(fd);
        return;
    }

    // 读到数据 = 连接还活跃：给定时器续命
    if (has_data) timers_.Add(fd, TimerHeap::NowMs(), kIdleTimeoutMs);

    // 数据并入每连接缓冲（分片/半包/下一请求提前到达都不会丢）
    HttpRequest req;
    std::string resp;
    bool has_resp = false;
    std::string in_buf_copy;
    {
        std::lock_guard<std::mutex> lk(conn_mtx_);
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;  // 处理期间被定时器关闭
        it->second.in_buf += in;
        in_buf_copy = it->second.in_buf;  // 锁内只做内存拷贝
    }
    // 解析 + 读磁盘文件放在锁外：持锁做磁盘 IO 会拖慢所有线程（并发瓶颈点）
    if (req.Parse(in_buf_copy)) {
        resp = HttpResponse::Build(req.path(), req.keep_alive());
        has_resp = true;
    }

    if (!has_resp) {  // 半包：等下一批数据再拼
        Finish(fd, kReadEvent, false);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(conn_mtx_);
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;
        it->second.in_buf.clear();  // 一个完整请求已消费
    }

    // 写响应
    size_t sent = 0;
    bool incomplete = false;
    while (sent < resp.size()) {
        ssize_t n = write(fd, resp.data() + sent, resp.size() - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            incomplete = true;  // 内核发送缓冲满
            break;
        }
        if (errno == EINTR) continue;
        CloseConn(fd);
        return;
    }

    if (incomplete) {
        bool gone = false;
        {
            std::lock_guard<std::mutex> lk(conn_mtx_);
            auto it = conns_.find(fd);
            if (it == conns_.end()) {
                gone = true;
            } else {
                it->second.out_buf = resp.substr(sent);
                it->second.out_pos = 0;
            }
        }
        if (gone) return;
        Finish(fd, kWriteEvent, false);  // 挂 EPOLLOUT，接着写
    } else {
        // 写完不关连接：keep-alive 生效，同一 fd 等下一个请求
        Finish(fd, kReadEvent, false);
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

    bool done = pos >= out.size();
    {
        std::lock_guard<std::mutex> lk(conn_mtx_);
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;
        if (done) {
            it->second.out_buf.clear();
            it->second.out_pos = 0;
        } else {
            it->second.out_pos = pos;
        }
    }
    Finish(fd, done ? kReadEvent : kWriteEvent, false);
}
