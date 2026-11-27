#pragma once
#include <string>

// 极简 HTTP 请求解析（骨架版）：只解析请求行，判断头部是否收完整
// 迭代方向：完整状态机解析、POST body、Content-Length、keep-alive、pipeline
class HttpRequest {
public:
    // 返回 false 表示数据不完整（半包），需要等下一次 EPOLLIN
    bool Parse(const std::string& in) {
        if (in.find("\r\n\r\n") == std::string::npos) return false;  // 头部未结束

        size_t line_end = in.find("\r\n");
        std::string line = in.substr(0, line_end);

        // 期望格式: GET /index.html HTTP/1.1
        size_t sp1 = line.find(' ');
        size_t sp2 = line.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) return false;

        method_ = line.substr(0, sp1);
        path_ = line.substr(sp1 + 1, sp2 - sp1 - 1);

        // 去掉 query string（骨架版不做参数解析）
        size_t q = path_.find('?');
        if (q != std::string::npos) path_ = path_.substr(0, q);
        if (path_ == "/") path_ = "/index.html";
        return true;
    }

    const std::string& method() const { return method_; }
    const std::string& path() const { return path_; }

private:
    std::string method_;
    std::string path_;
};
