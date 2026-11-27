#pragma once
#include <string>

// 极简 HTTP 请求解析：请求行 + Connection 头（keep-alive 判定）
// 迭代方向：完整状态机、POST body、Content-Length、分块传输
class HttpRequest {
public:
    // 返回 false 表示数据不完整（半包），需要等下一次 EPOLLIN
    bool Parse(const std::string& in) {
        size_t hdr_end = in.find("\r\n\r\n");
        if (hdr_end == std::string::npos) return false;  // 头部未结束

        size_t line_end = in.find("\r\n");
        std::string line = in.substr(0, line_end);

        // 期望格式: GET /index.html HTTP/1.1
        size_t sp1 = line.find(' ');
        size_t sp2 = line.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) return false;

        method_ = line.substr(0, sp1);
        path_ = line.substr(sp1 + 1, sp2 - sp1 - 1);

        // HTTP/1.1 默认 keep-alive；逐行扫头部，遇 Connection: close 才关
        keep_alive_ = true;
        size_t p = line_end + 2;
        while (p < hdr_end) {
            size_t eol = in.find("\r\n", p);
            if (eol == std::string::npos || eol > hdr_end) break;
            std::string hline = in.substr(p, eol - p);
            size_t colon = hline.find(':');
            if (colon != std::string::npos) {
                std::string key = hline.substr(0, colon);
                std::string val = hline.substr(colon + 1);
                Trim(val);
                if (key == "Connection" || key == "connection")
                    keep_alive_ = (val != "close");
            }
            p = eol + 2;
        }

        // 去掉 query string（骨架版不做参数解析）
        size_t q = path_.find('?');
        if (q != std::string::npos) path_ = path_.substr(0, q);
        if (path_ == "/") path_ = "/index.html";
        return true;
    }

    const std::string& method() const { return method_; }
    const std::string& path() const { return path_; }
    bool keep_alive() const { return keep_alive_; }

private:
    static void Trim(std::string& s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    }

    std::string method_;
    std::string path_;
    bool keep_alive_ = true;
};
