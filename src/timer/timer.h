#pragma once
#include <chrono>
#include <cstdint>
#include <mutex>
#include <queue>
#include <unordered_map>
#include <vector>

// 最小堆定时器：管理连接空闲超时
// 设计要点：
//   1. latest_ 记录每个 fd 的"最新到期时间"，堆里同一 fd 可能残留多个旧节点，
//      弹出时与 latest_ 对账，对不上就丢弃 —— 即"惰性删除"，避免 O(n) 扫堆
//   2. Add/Refresh 是同一操作：每次都 push 新节点，旧节点靠对账清理
//   3. 迭代方向：时间轮、红黑树（TinyWebServer 升序链表的改进版）
class TimerHeap {
public:
    using Clock = std::chrono::steady_clock;

    static int64_t NowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::now().time_since_epoch())
            .count();
    }

    // 新增/刷新 fd 的到期时间（连接建立、收到数据时调用 = 续命）
    void Add(int fd, int64_t now_ms, int64_t ttl_ms) {
        std::lock_guard<std::mutex> lk(mtx_);
        int64_t expire = now_ms + ttl_ms;
        latest_[fd] = expire;
        heap_.push({fd, expire});
    }

    // 连接关闭时调用：惰性，只删对账表，堆里旧节点之后被顺手清理
    void Remove(int fd) {
        std::lock_guard<std::mutex> lk(mtx_);
        latest_.erase(fd);
    }

    // 取出所有已到期的 fd（主线程每轮 epoll_wait 后调用）
    std::vector<int> TakeExpired(int64_t now_ms) {
        std::lock_guard<std::mutex> lk(mtx_);
        std::vector<int> out;
        while (!heap_.empty() && heap_.top().expire <= now_ms) {
            Node n = heap_.top();
            heap_.pop();
            auto it = latest_.find(n.fd);
            if (it != latest_.end() && it->second == n.expire) {
                latest_.erase(it);  // 对账成功：这个 fd 真的超时了
                out.push_back(n.fd);
            }
            // 对账失败：该节点的旧副本或 fd 已关闭，直接丢弃
        }
        return out;
    }

    // 计算 epoll_wait 的超时时间：到最近的定时器到期为止，最长 max_ms
    int NextTimeout(int64_t now_ms, int max_ms) {
        std::lock_guard<std::mutex> lk(mtx_);
        while (!heap_.empty()) {  // 顺手清理堆顶的失效节点
            auto it = latest_.find(heap_.top().fd);
            if (it != latest_.end() && it->second == heap_.top().expire) break;
            heap_.pop();
        }
        if (heap_.empty()) return max_ms;
        int64_t dt = heap_.top().expire - now_ms;
        if (dt <= 0) return 0;
        return dt > max_ms ? max_ms : static_cast<int>(dt);
    }

private:
    struct Node {
        int fd;
        int64_t expire;
    };
    struct Greater {
        bool operator()(const Node& a, const Node& b) const {
            return a.expire > b.expire;  // 小顶堆
        }
    };

    std::priority_queue<Node, std::vector<Node>, Greater> heap_;
    std::unordered_map<int, int64_t> latest_;  // fd -> 最新到期时间（对账表）
    std::mutex mtx_;  // worker 收到数据会 Refresh，主线程会扫描，需互斥
};
